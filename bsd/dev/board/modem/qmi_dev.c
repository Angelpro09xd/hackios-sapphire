/*
 * /dev/darwin-qmi0 .. /dev/darwin-qmi63: QMI to the modem for userland (IMEI, SIM, network,
 * SMS), the way Linux's AF_QIPCRTR sockets give it to libqmi / rild. The kernel only carries
 * messages: each node is one QRTR client port on the apps node (a fresh one from 0x3000..0x3fff at
 * every open, 0222), opened by one process at a time.
 *   write(): struct sweet_qmi_hdr {node, port} + one QMI message (type, txn, msg id, length,
 *            TLVs), queued and sent by TopazModem's modem thread (it owns the GLINK FIFO).
 *   read():  the next message for this port, with the sender's {node, port} in front; blocks
 *            unless O_NONBLOCK; select() works.
 *   ioctl SWEET_QMI_LOOKUP: the index-th server of a QMI service (inst ~0 = any instance), as
 *            the modem announced it with QRTR NEW_SERVER.
 * close() tells the modem the client is gone (QRTR DEL_CLIENT), so services drop its state.
 */
#include <stdbool.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/kalloc.h>

#define SQ_SLOTS        64                      /* 0222: CommCenter opens one per QMI service and channel */
#define SQ_PORT0        0x3000u
#define SQ_MAX_MSG      0x4000u                 /* the modem's own intent size is 0x4400 */
#define SQ_RXQ          64                      /* messages waiting per port */
#define SQ_TXQ          64

struct sweet_qmi_hdr { uint32_t node, port; };
struct sweet_qmi_lookup { uint32_t svc, inst, index, node, port, found_inst; };
#define SWEET_QMI_LOOKUP        _IOWR('q', 1, struct sweet_qmi_lookup)
#define SWEET_QMI_PORT          _IOR('q', 2, uint32_t)

struct sq_msg { uint32_t src, node, port, len, ctrl; uint8_t *data; };
struct sq_slot {
	bool open;
	uint32_t port;                  /* 0222: a fresh QRTR port at every open, as Linux's sockets */
	uint32_t head, tail;                    /* rx ring, wrapping counters */
	struct sq_msg rx[SQ_RXQ];
	struct selinfo sel;
	uint64_t dropped;
};

static LCK_GRP_DECLARE(sq_grp, "sweet_qmi");
static LCK_MTX_DECLARE(sq_mtx, &sq_grp);
static struct sq_slot sq_slots[SQ_SLOTS];
static struct sq_msg sq_tx[SQ_TXQ];
static uint32_t sq_tx_head, sq_tx_tail;
static uint32_t sq_next_port = SQ_PORT0;

int sweet_qmi_deliver(uint32_t dst_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t len);
void sweet_qmi_pump(void (*send)(uint32_t src_port, uint32_t node, uint32_t port, const void *data, uint32_t len, int ctrl));
void sweet_qmi_dev_init(void);
extern int topaz_qmi_lookup(uint32_t svc, uint32_t inst, uint32_t index, uint32_t *node, uint32_t *port, uint32_t *found_inst);

static void
sq_free(struct sq_msg *m)
{
	if (m->data != NULL) {
		kfree_data(m->data, m->len);
		m->data = NULL;
	}
}

/* modem thread: a QRTR data message arrived for dst_port; true if it is one of ours */
int
sweet_qmi_deliver(uint32_t dst_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t len)
{
	if (dst_port < SQ_PORT0 || dst_port >= SQ_PORT0 + 0x1000) {
		return 0;
	}
	if (len == 0 || len > SQ_MAX_MSG) {
		return 1;
	}
	uint8_t *copy = kalloc_data(len, Z_WAITOK);
	if (copy == NULL) {
		return 1;
	}
	memcpy(copy, data, len);
	lck_mtx_lock(&sq_mtx);
	struct sq_slot *s = NULL;
	for (int i = 0; i < SQ_SLOTS; i++) {
		if (sq_slots[i].open && sq_slots[i].port == dst_port) {
			s = &sq_slots[i];
		}
	}
	if (s == NULL) {
		lck_mtx_unlock(&sq_mtx);
		kfree_data(copy, len);
		return 1;               /* a closed client's port: dropped */
	}
	if (s->head - s->tail >= SQ_RXQ) {
		s->dropped++;
		lck_mtx_unlock(&sq_mtx);
		kfree_data(copy, len);
		return 1;
	}
	struct sq_msg *m = &s->rx[s->head % SQ_RXQ];
	m->node = node;
	m->port = port;
	m->len = len;
	m->data = copy;
	s->head++;
	wakeup(s);
	selwakeup(&s->sel);
	lck_mtx_unlock(&sq_mtx);
	return 1;
}

/* modem thread, every loop: send what userland queued */
void
sweet_qmi_pump(void (*send)(uint32_t src_port, uint32_t node, uint32_t port, const void *data, uint32_t len, int ctrl))
{
	for (;;) {
		struct sq_msg m;
		lck_mtx_lock(&sq_mtx);
		if (sq_tx_tail == sq_tx_head) {
			lck_mtx_unlock(&sq_mtx);
			return;
		}
		m = sq_tx[sq_tx_tail % SQ_TXQ];
		sq_tx[sq_tx_tail % SQ_TXQ].data = NULL;
		sq_tx_tail++;
		lck_mtx_unlock(&sq_mtx);
		send(m.src, m.node, m.port, m.data, m.len, (int)m.ctrl);
		sq_free(&m);
	}
}

static int
sq_queue_tx(uint32_t src_port, uint32_t node, uint32_t port, uint8_t *data, uint32_t len, int ctrl)
{
	lck_mtx_lock(&sq_mtx);
	if (sq_tx_head - sq_tx_tail >= SQ_TXQ) {
		lck_mtx_unlock(&sq_mtx);
		return EAGAIN;
	}
	struct sq_msg *m = &sq_tx[sq_tx_head % SQ_TXQ];
	m->src = src_port;
	m->node = node;
	m->port = port;
	m->len = len;
	m->ctrl = (uint32_t)ctrl;
	m->data = data;
	sq_tx_head++;
	lck_mtx_unlock(&sq_mtx);
	return 0;
}

static int
sq_open(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int unit = minor(dev);
	if (unit < 0 || unit >= SQ_SLOTS) {
		return ENXIO;
	}
	lck_mtx_lock(&sq_mtx);
	struct sq_slot *s = &sq_slots[unit];
	if (s->open) {
		lck_mtx_unlock(&sq_mtx);
		return EBUSY;
	}
	s->open = true;
	s->head = s->tail = 0;
	/*
	 * 0222: never the port the last owner had. The modem got QRTR DEL_CLIENT for it at close and
	 * stopped answering a reused port (CommCenter restarted often: no answer at all after a while).
	 */
	s->port = sq_next_port;
	sq_next_port = sq_next_port + 1 >= SQ_PORT0 + 0x1000 ? SQ_PORT0 : sq_next_port + 1;
	lck_mtx_unlock(&sq_mtx);
	return 0;
}

static int
sq_close(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int unit = minor(dev);
	struct sq_slot *s = &sq_slots[unit];
	lck_mtx_lock(&sq_mtx);
	s->open = false;
	wakeup(s);
	while (s->tail != s->head) {
		sq_free(&s->rx[s->tail % SQ_RXQ]);
		s->tail++;
	}
	lck_mtx_unlock(&sq_mtx);
	(void)sq_queue_tx(s->port, 0, 0, NULL, 0, 1);
	return 0;
}

static int
sq_read(dev_t dev, struct uio *uio, int ioflag)
{
	struct sq_slot *s = &sq_slots[minor(dev)];
	lck_mtx_lock(&sq_mtx);
	while (s->tail == s->head) {
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&sq_mtx);
			return EWOULDBLOCK;
		}
		int err = msleep(s, &sq_mtx, PCATCH | PZERO, "sweetqmi", NULL);
		if (err != 0) {
			lck_mtx_unlock(&sq_mtx);
			return err;
		}
		if (!s->open) {
			lck_mtx_unlock(&sq_mtx);
			return ENXIO;
		}
	}
	struct sq_msg m = s->rx[s->tail % SQ_RXQ];
	s->rx[s->tail % SQ_RXQ].data = NULL;
	s->tail++;
	lck_mtx_unlock(&sq_mtx);
	struct sweet_qmi_hdr h = { m.node, m.port };
	int err = uiomove((char *)&h, sizeof(h), uio);
	if (err == 0) {
		user_ssize_t n = uio_resid(uio);
		err = uiomove((char *)m.data, (int)(n < (user_ssize_t)m.len ? n : m.len), uio);
	}
	sq_free(&m);
	return err;
}

static int
sq_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct sweet_qmi_hdr h;
	user_ssize_t n = uio_resid(uio);
	if (n < (user_ssize_t)sizeof(h) + 7 || n > (user_ssize_t)(sizeof(h) + SQ_MAX_MSG)) {
		return EINVAL;
	}
	int err = uiomove((char *)&h, sizeof(h), uio);
	if (err != 0) {
		return err;
	}
	uint32_t len = (uint32_t)(n - (user_ssize_t)sizeof(h));
	uint8_t *d = kalloc_data(len, Z_WAITOK);
	if (d == NULL) {
		return ENOMEM;
	}
	err = uiomove((char *)d, (int)len, uio);
	if (err == 0) {
		err = sq_queue_tx(sq_slots[minor(dev)].port, h.node, h.port, d, len, 0);
	}
	if (err != 0) {
		kfree_data(d, len);
	}
	return err;
}

static int
sq_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	if (cmd == SWEET_QMI_PORT) {
		*(uint32_t *)data = sq_slots[minor(dev)].port;
		return 0;
	}
	if (cmd != SWEET_QMI_LOOKUP) {
		return ENOTTY;
	}
	struct sweet_qmi_lookup *l = (struct sweet_qmi_lookup *)data;
	return topaz_qmi_lookup(l->svc, l->inst, l->index, &l->node, &l->port, &l->found_inst) ? 0 : ENOENT;
}

static int
sq_select(dev_t dev, int which, void *wql, struct proc *p)
{
	struct sq_slot *s = &sq_slots[minor(dev)];
	if (which == FWRITE) {
		return 1;
	}
	if (which != FREAD) {
		return 0;
	}
	lck_mtx_lock(&sq_mtx);
	int ready = s->tail != s->head;
	if (!ready) {
		selrecord(p, &s->sel, wql);
	}
	lck_mtx_unlock(&sq_mtx);
	return ready;
}

static const struct cdevsw sq_cdevsw = {
	.d_open = sq_open, .d_close = sq_close, .d_read = sq_read, .d_write = sq_write, .d_ioctl = sq_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL, .d_select = sq_select, .d_mmap = eno_mmap,
	.d_strategy = eno_strat, .d_type = 0,
};

/* 0222: the modem link's counters, to see a stall instead of guessing */
extern int topaz_modem_stats(char *buf, size_t len);
static int
sysctl_sweet_modem_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = topaz_modem_stats(buf, sizeof(buf));
	if (n < 0) {
		n = 0;
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_modem_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_modem_stats, "A", "modem GLINK/QRTR counters");

/* TopazModem, once the modem's IPCRTR channel is up */
void
sweet_qmi_dev_init(void)
{
	static int major = -1;
	if (major >= 0) {
		return;
	}
	major = cdevsw_add(-1, &sq_cdevsw);
	if (major < 0) {
		printf("sweet qmi: no major\n");
		return;
	}
	int made = 0;
	for (int i = 0; i < SQ_SLOTS; i++) {
		if (devfs_make_node(makedev(major, i), DEVFS_CHAR, UID_ROOT, 25 /* _wireless: CommCenter */, 0660, "darwin-qmi%d", i) != NULL) {
			made++;
		}
	}
	printf("sweet qmi: /dev/darwin-qmi0..%d ready (QRTR ports 0x%x..)\n", made - 1, SQ_PORT0);
}
