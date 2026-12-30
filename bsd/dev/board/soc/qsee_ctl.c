/*
 * kern.sweet_qsee: the QSEE / Goodix fingerprint probe (iokit/Kernel/arm/SweetQsee.cpp), only
 * with boot-arg qsee=1 (otherwise every request answers ENODEV and nothing runs).
 * Write an op, it runs in the writer's thread; reading gives the last result (0 ok, else an
 * errno, -1 nothing run yet):
 *   1 milestone 1 (QSEE version, whitelist, lookups, sensor power, goodixfp restarted,
 *     WAKEUP(reset) + WAKEUP + PRE_DETECT + DETECT_SENSOR), 2 the sensor's GPIOs off,
 *   3 APP_SHUTDOWN goodixfp, 4 goodixfp shutdown + start only, 5 op 1 reusing a loaded goodixfp,
 *   6 op 1 with slow power timings, 7 L9's PMIC registers (read only), 8 register the QSEE log
 *   buffer, 9 copy it for kern.sweet_qsee_log (read only, opaque: the raw 32 KB), 10 init with
 *   the file listener, 11 one capture, 12 cancel and sensor off, 13 one capture at exposure 5,
 *   14 enroll begin, 15 one enroll touch (then reads: samples remaining, or -gf error),
 *   16 enroll finish, 17 untrusted auth (then reads: the matched finger id, or -gf error),
 *   18 untrusted auth with retries (reads as 17), 19 enumerate + authenticator id, 20 = 18 with
 *   kern.sweet_qsee_arg (bits 0-3 auth type, 4 no UNTRUSTED_CFG(auth), 5 UNTRUSTED_CFG(enroll)
 *   first, 6 exposure 5, 7 no AUTHENTICATE, 8 the spot lit by the panel's local HBM; bit 8 also for
 *   op 15), 22/23 local HBM on/off, 24/25 global HBM on/off, 26 lit auth while the finger is on the
 *   spot (reads: finger id bits, -1008 no match, -4 lifted, -error; EPERM after 5 failures until a
 *   passcode), 27 unlock by a match under 3 s old (0, EPERM, EAGAIN)
 * kern.sweet_qsee_filesel (write a name) + kern.sweet_qsee_fileout (read: that store file's bytes)
 * kern.sweet_qsee_file (write only): "name\0bytes" puts a file the TA may read into the kernel's
 * RAM store (empty bytes drop it); kern.sweet_qsee_files lists the store.
 */
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <kern/kalloc.h>
#include <sys/proc.h>
#include <sys/systm.h>

int sweet_qsee_op(int op);

static int
sysctl_sweet_qsee SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = sweet_qsee_op(-1);
	int err = sysctl_io_number(req, v, sizeof(v), &v, NULL);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	return v < 0 ? EINVAL : sweet_qsee_op(v);
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee, "I", "QSEE / goodixfp probe: 1 run, 2 off, 3 unload, 4 TA restart, 5 reuse TA, 6 slow, 7 L9 (qsee=1)");

/* 0251: the QSEE log buffer as op 9 copied it (empty until then) */
uint32_t sweet_qsee_log_get(void *dst, uint32_t max);

static int
sysctl_sweet_qsee_log SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const uint32_t max = 0x8000;
	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	uint8_t *buf = kalloc_data(max, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	uint32_t n = sweet_qsee_log_get(buf, max);
	int err = n == 0 ? ENOENT : SYSCTL_OUT(req, buf, n);
	kfree_data(buf, max);
	return err;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee_log, "S", "the QSEE log buffer copied by kern.sweet_qsee=9 (raw)");

/* 0253: the TA's files, RAM only (iokit/Kernel/arm/SweetQsee.cpp) */
int sweet_qsee_file_put(const uint8_t *buf, uint32_t len);
uint32_t sweet_qsee_files_list(char *out, uint32_t max);

static int
sysctl_sweet_qsee_file SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	size_t len = req->newlen;
	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	if (len < 2 || len > (5u << 20) + 64) {
		return len < 2 ? EINVAL : EFBIG;
	}
	uint8_t *buf = kalloc_data(len, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	int err = SYSCTL_IN(req, buf, len);
	if (err == 0) {
		err = sweet_qsee_file_put(buf, (uint32_t)len);
	}
	kfree_data(buf, len);
	return err;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_file, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee_file, "S", "a file for the goodix TA: write name\\0bytes (RAM only)");

static int
sysctl_sweet_qsee_files SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const uint32_t max = 2048;
	char *buf = kalloc_data(max, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	uint32_t n = sweet_qsee_files_list(buf, max);
	int err = SYSCTL_OUT(req, buf, n + 1);
	kfree_data(buf, max);
	return err;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_files, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee_files, "A", "the goodix TA's RAM file store: name size dirty source");

extern bool sweet_qsee_last_match(uint64_t *age_ms, uint32_t *fid, bool consume);
extern int darwin_credential_biometric(const uint8_t name[16]);

/*
 * kern.sweet_qsee_acm: root writes the 16 bytes of the credential context a finger was asked for; the finger's
 * match is said in it only if the sensor made one in the last 3 s, and that match is used up by it.
 */
static int
sysctl_sweet_qsee_acm SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint8_t name[16];
	uint64_t age = 0;
	uint32_t fid = 0;

	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	if (req->newlen != sizeof(name)) {
		return EINVAL;
	}
	int err = SYSCTL_IN(req, name, sizeof(name));
	if (err != 0) {
		return err;
	}
	return sweet_qsee_last_match(&age, &fid, true) ? darwin_credential_biometric(name) : EAGAIN;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_acm, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee_acm, "S", "a finger's match, said in the credential context written here");

/* 0259: kern.sweet_qsee_arg, an argument for the ops that take one (op 20) */
int sweet_qsee_arg;
SYSCTL_INT(_kern, OID_AUTO, sweet_qsee_arg, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_qsee_arg, 0,
    "argument for kern.sweet_qsee ops (op 20: auth flags)");

/* 0258: a store file back to user space (its templates, kept by user space across boots) */
int sweet_qsee_file_select(const char *name);
int64_t sweet_qsee_file_out(void *dst, uint32_t max);

static int
sysctl_sweet_qsee_filesel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char name[64];
	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	if (req->newlen == 0 || req->newlen >= sizeof(name)) {
		return EINVAL;
	}
	bzero(name, sizeof(name));
	int err = SYSCTL_IN(req, name, req->newlen);
	return err != 0 ? err : sweet_qsee_file_select(name);
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_filesel, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee_filesel, "A", "select a goodix TA store file for kern.sweet_qsee_fileout");

static int
sysctl_sweet_qsee_fileout SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	/* (templates: root's alone) */
	if (req->newptr != USER_ADDR_NULL || proc_suser(req->p) != 0) {
		return EPERM;
	}
	int64_t len = sweet_qsee_file_out(NULL, 0);
	if (len < 0) {
		return ENOENT;
	}
	if (len == 0) {
		return 0;
	}
	uint8_t *buf = kalloc_data((vm_size_t)len, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	int64_t n = sweet_qsee_file_out(buf, (uint32_t)len);
	int err = n < 0 ? ENOENT : SYSCTL_OUT(req, buf, (size_t)n);
	kfree_data(buf, (vm_size_t)len);
	return err;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_qsee_fileout, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_qsee_fileout, "S", "the store file chosen by kern.sweet_qsee_filesel (raw bytes)");

/*
 * This phone's factory calibration of the reader lies in Android's `persist' (ext4), which nothing here writes: kern.sweet_persist
 * reads one megabyte of it, the one kern.sweet_persist_at says (both root's alone), for userland to take goodix/gf_*.so out of.
 */
extern int sweet_ufs_read_part(const char *name, uint64_t offset, void *to, uint64_t length);
static int persist_at;
SYSCTL_INT(_kern, OID_AUTO, sweet_persist_at, CTLFLAG_RW | CTLFLAG_LOCKED, &persist_at, 0, "the megabyte kern.sweet_persist reads");

static int
sysctl_sweet_persist SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const uint32_t size = 1u << 20;
	uint8_t *buf;
	int err;

	if (req->newptr != USER_ADDR_NULL || proc_suser(req->p) != 0 || persist_at < 0) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		req->oldidx = size;
		return 0;
	}
	if ((buf = kalloc_data(size, Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	err = sweet_ufs_read_part("persist", (uint64_t)persist_at << 20, buf, size);
	if (err == 0) {
		err = SYSCTL_OUT(req, buf, size);
	}
	kfree_data(buf, size);
	return err;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_persist, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_persist, "S", "one megabyte of the partition with the reader's factory calibration (read only)");
