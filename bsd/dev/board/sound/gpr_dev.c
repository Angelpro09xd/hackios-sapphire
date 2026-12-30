/*
 * /dev/darwin-gpr: AudioReach packets to the audio DSP from user space, carried by TopazModem's
 * ADSP thread (which owns the GLINK edge). What Android's GSL sends for a voice call (graph opens,
 * calibration, VCPM's voice session) is too much and too varied to write out here; a tool replays
 * it instead (llamadas). With it comes 192 KB of memory the DSP reads (mapped to it
 * once, by SWEET_GPR_SETUP): out-of-band payloads and calibration tables the DSP keeps using while
 * a graph is open are written there (SWEET_GPR_WRITE) and named by their offset.
 *
 *   SWEET_GPR_CALL op 1 setup: the memory mapped to the DSP (info in got[]: handle, size)
 *                  op 2 one packet: payload[len] in band; with flags & 1 its first 16 bytes are an
 *                       apm_cmd_header the kernel fills in (address of oob_offset, the map's
 *                       handle, oob_len). Waits up to wait_ms for GPR_IBASIC_RSP_RESULT naming the
 *                       opcode (status: its result) or for rsp_opcode (status 0, its words in got[]);
 *                       status -1: no answer, -3: the DSP crashed
 *                  op 3 iOS's playback graph: arg 0 closed (it shares the codec DMA interface), 1 open again
 *                  op 4 the RX macro's digital gains while iOS does not play: arg = EAR dB | AUX dB << 8 (signed)
 *                  op 5 the record graph (open and prepared) that /dev/darwin-mic starts: dst_port its
 *                       RD_SHARED_MEM_EP, src_port its client port, payload[len] the in-band
 *                       GRAPH_START / STOP payload (its subgraph list), arg the buffers' offset
 *                       (4 of 3840 bytes: 20 ms of 48 kHz 16-bit stereo); 0 bytes: none (stopped first)
 *                  op 6 the codec's capture path (the handset microphones): arg 1 on, 0 off
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>

extern void IOSleep(unsigned int milliseconds);

struct sweet_gpr_cmd {
	uint32_t op, arg;
	uint32_t src_port, dst_port, opcode, token, rsp_opcode, wait_ms;
	uint32_t flags, oob_offset, oob_len, len;
	int32_t status;
	uint32_t got_opcode, got_n, got[8];
	uint8_t payload[512];
};
struct sweet_gpr_mem { uint32_t offset, len; uint64_t ptr; };

#define SWEET_GPR_CALL  _IOWR('g', 1, struct sweet_gpr_cmd)
#define SWEET_GPR_WRITE _IOW('g', 2, struct sweet_gpr_mem)
#define SWEET_GPR_READ  _IOW('g', 3, struct sweet_gpr_mem)

/* the request on its way to the ADSP thread (TopazModem.cpp gpr_request()) and the memory it mapped */
struct sweet_gpr_cmd sweet_gpr_req;
volatile uint32_t sweet_gpr_seq, sweet_gpr_done;
uint8_t *volatile sweet_gpr_va;
volatile uint32_t sweet_gpr_size;

void sweet_gpr_dev_init(void);

static LCK_GRP_DECLARE(sg_grp, "sweet_gpr");
static LCK_MTX_DECLARE(sg_lock, &sg_grp);

static int
sg_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
sg_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
sg_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	int err = 0;

	if (cmd == SWEET_GPR_WRITE || cmd == SWEET_GPR_READ) {
		const struct sweet_gpr_mem *m = (const struct sweet_gpr_mem *)data;
		uint8_t *va = sweet_gpr_va;
		if (va == NULL) {
			return ENXIO;
		}
		if (m->offset > sweet_gpr_size || m->len > sweet_gpr_size - m->offset) {
			return EINVAL;
		}
		if (cmd == SWEET_GPR_WRITE) {
			err = copyin((user_addr_t)m->ptr, va + m->offset, m->len);
			__asm__ volatile("dsb sy" ::: "memory");
		} else {
			err = copyout(va + m->offset, (user_addr_t)m->ptr, m->len);
		}
		return err;
	}
	if (cmd != SWEET_GPR_CALL) {
		return ENOTTY;
	}
	struct sweet_gpr_cmd *c = (struct sweet_gpr_cmd *)data;
	if (c->len > sizeof(c->payload)) {
		return EINVAL;
	}
	lck_mtx_lock(&sg_lock);
	uint32_t seq = sweet_gpr_seq + 1;
	sweet_gpr_req = *c;
	__asm__ volatile("dmb ish" ::: "memory");
	sweet_gpr_seq = seq;
	for (int i = 0; i < 10000 && sweet_gpr_done != seq; i++) {
		IOSleep(1);
	}
	if (sweet_gpr_done == seq) {
		__asm__ volatile("dmb ish" ::: "memory");
		*c = sweet_gpr_req;
	} else {
		err = ETIMEDOUT;
	}
	lck_mtx_unlock(&sg_lock);
	return err;
}

static const struct cdevsw sg_cdevsw = {
	.d_open = sg_open, .d_close = sg_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt, .d_ioctl = sg_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select, .d_mmap = eno_mmap,
	.d_strategy = eno_strat, .d_type = 0,
};

/* with /dev/redwood-audio, once the DSP's playback graph is up (TopazModem audio_test()) */
void
sweet_gpr_dev_init(void)
{
	static int major = -1;
	if (major >= 0) {
		return;
	}
	major = cdevsw_add(-1, &sg_cdevsw);
	if (major < 0) {
		printf("sweet gpr: no major\n");
		return;
	}
	void *n = devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "darwin-gpr");
	printf("gpr: /dev/darwin-gpr %s\n", n ? "ready" : "failed");
}
