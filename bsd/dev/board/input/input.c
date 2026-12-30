/*
 * /dev/darwin-touch: a queue of touch samples (see sys/board/input.h).
 *
 * The node is open to every user, as the window server reading it (inject26.c, in backboardd) is
 * not root; but what goes through it is every touch on the screen, a passcode's among them, and
 * what is written to it is taken for touches. So:
 *   - only root writes (rwtouch, from the run's jobs or a shell): any other program's samples
 *     would be taps on whatever the screen shows -- an "Allow", a purchase -- refused with EPERM;
 *   - one program reads, the first to open the node for reading (the window server, at its
 *     start): a second gets EBUSY while the first is alive. Two readers would share the queue,
 *     each taking samples from the other -- touches lost to the screen -- and a second could be
 *     any application, watching the passcode typed. Root is let through (a look with rwtouch
 *     read, knowing that it takes them).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/board/cpu.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/msgbuf.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

#include "kernel.h"
#include "mmio.h"
#include "spmi.h"
#include "cache.h"
#include <vm/vm_kern_xnu.h>
#include <mach/vm_param.h>

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (BENCH_FOLLOW) then misses nothing.
 *
 * Boot-arg tl_console=1: into the kernel's console as well. In QEMU the loader's log is read only when the kernel
 * returns to it, and the shell's runs do not: the profiler's lines (darwin_prof=, "dprof:") are then on the serial port
 * as they come. Not for a phone, whose console is slow.
 */

static uint32_t tl_console = 2;         /* 2: not yet looked up */

void
darwin_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	if (tl_console == 2) {
		uint32_t on = 0;

		tl_console = PE_parse_boot_argn("tl_console", &on, sizeof(on)) && on != 0;
	}
	if (tl_console) {
		printf("%s", line);
	}
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "darwin-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);

static struct darwin_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	darwin_drivers_stop();
	loader_return();
}

/*
 * And when there is no loader to go back to -- its USB gone while the kernel runs on, which a modem run on
 * seven cores once did --: sysctl kern.darwin.restart_phone=1 (root) restarts the whole phone through
 * PSCI SYSTEM_RESET, into Android, where `reboot` would hand control to a loader that no longer answers.
 * The GPU and the other processors are shut down first, as at the end of a run.
 * On the SM6225: 2 is into the bootloader (fastboot), 3 into recovery, by the reason the boot loader reads in the
 * PM6125's PON block (PON_SOFT_RB_SPARE, 0x88f, bits 7:1; the device tree's mode-bootloader 2, mode-recovery 1).
 */
static bool
restart_reason(uint8_t reason)
{
	const struct darwin_board *board = darwin_board();
	struct darwin_spmi arb;
	uint8_t was = 0, now = 0;
	const char *problem;
	bool ours = false;
	vm_offset_t out;
	int channel;

	if (board == NULL || strcmp(board->soc, "sm6225") != 0 || !darwin_spmi_map(&arb)) {
		return false;
	}
	channel = darwin_spmi_find(&arb, 0x008, &ours);
	if (channel < 0 || !ours || (out = darwin_spmi_map_write(&arb, (uint32_t)channel)) == 0) {
		printf("restart: the PON block's channel is not ours\n");
		return false;
	}
	darwin_spmi_lock();
	problem = darwin_spmi_read(darwin_spmi_observer(&arb, (uint32_t)channel), 0x8f, &was, 1);
	if (problem == NULL) {
		problem = darwin_spmi_write(out, 0x8f, (uint8_t)((was & 1) | reason << 1));
	}
	if (problem == NULL) {
		problem = darwin_spmi_read(darwin_spmi_observer(&arb, (uint32_t)channel), 0x8f, &now, 1);
	}
	darwin_spmi_unlock();
	printf("restart: the reason %#x -> %#x%s%s\n", was, now, problem ? ": " : "", problem ? problem : "");
	return problem == NULL && now >> 1 == reason;
}

/*
 * Boot-arg failsafe=1, for a kernel being tried with nobody at the phone: the reason is written at once, so that a panic, a
 * hang's watchdog or anything else that resets the phone leads to fastboot and not to Android; and should no frame have come
 * over USB within failsafe_s= seconds (150), the phone restarts by itself, there too.
 */
extern uint64_t darwin_usb_ecm_frames(void);

static void
failsafe_thread(__unused void *a, __unused wait_result_t w)
{
	uint32_t seconds = 150;
	static char chan;

	(void)PE_parse_boot_argn("failsafe_s", &seconds, sizeof(seconds));
	for (uint32_t s = 0; s < seconds; s++) {
		assert_wait_timeout((event_t)&chan, THREAD_UNINT, 1, NSEC_PER_SEC);
		thread_block(THREAD_CONTINUE_NULL);
		if (darwin_usb_ecm_frames() > 40) {
			printf("failsafe: USB works after %u s\n", s);
			thread_terminate(current_thread());
		}
	}
	printf("failsafe: nothing over USB in %u s: into fastboot\n", seconds);
	assert_wait_timeout((event_t)&chan, THREAD_UNINT, 3, NSEC_PER_SEC);     /* (the log written) */
	thread_block(THREAD_CONTINUE_NULL);
	psci_system_reset();
}

/*
 * What the kernel before this one said last: its message buffer's end and the panic's own text, put by whatever restarts the
 * phone (psci_system_reset) into the memory Android keeps for its ramoops, which a restart leaves alone. Boot-arg lastlog=PA
 * (0: not; 0x5d000000, 2 MB, on sapphire). At the next start a panic's text is printed, and kern.last_log gives everything.
 */
#define LASTLOG_MAGIC   0x474f4c5453414c44ULL           /* "DLASTLOG" */
#define LASTLOG_TEXT    (64u << 10)
#define LASTLOG_MSG     (512u << 10)
struct lastlog {
	uint64_t magic, seen;
	uint32_t panic_len, msg_len;
	char     panic[LASTLOG_TEXT];
	char     msg[LASTLOG_MSG];
};
static struct lastlog *volatile lastlog;
static char *lastlog_was;
static uint32_t lastlog_was_len;
extern char *debug_buf_base, *debug_buf_ptr;

void darwin_lastlog_keep(void);
void
darwin_lastlog_keep(void)       /* (in a panic: no lock, no memory asked for, bytes only) */
{
	struct lastlog *l = lastlog;
	uint32_t n = 0;

	if (l == NULL) {
		return;
	}
	lastlog = NULL;
	l->magic = 0;
	if (debug_buf_base != NULL && debug_buf_ptr > debug_buf_base) {
		const uint32_t len = (uint32_t)MIN((uint64_t)(debug_buf_ptr - debug_buf_base), (uint64_t)LASTLOG_TEXT);
		for (; n < len; n++) {
			((volatile char *)l->panic)[n] = debug_buf_base[n];
		}
	}
	l->panic_len = n;
	n = 0;
	if (msgbufp != NULL && msgbufp->msg_bufc != NULL && msgbufp->msg_size > 0) {
		const uint32_t size = (uint32_t)msgbufp->msg_size, len = MIN(size, LASTLOG_MSG);
		uint32_t at = ((uint32_t)msgbufp->msg_bufx + size - len) % size;
		for (uint32_t i = 0; i < len; i++, at = (at + 1) % size) {
			const char c = msgbufp->msg_bufc[at];
			if (c != 0) {
				((volatile char *)l->msg)[n++] = c;
			}
		}
	}
	l->msg_len = n;
	__builtin_arm_dsb(0xf);
	l->magic = LASTLOG_MAGIC;
	__builtin_arm_dsb(0xf);
}

/* The first ten minutes' log as it is written, every 10 ms: a reset that asks nobody (a watchdog's, the secure world's) leaves it too */
static void
lastlog_thread(__unused void *a, __unused wait_result_t w)
{
	static char chan;
	uint32_t at = 0, n = 0;

	for (int i = 0; i < 60000 && n < LASTLOG_MSG; i++) {
		struct lastlog *l = lastlog;
		const uint32_t size = (uint32_t)msgbufp->msg_size, end = (uint32_t)msgbufp->msg_bufx;

		if (l == NULL) {
			break;
		}
		for (; at != end && n < LASTLOG_MSG; at = (at + 1) % size) {
			const char c = msgbufp->msg_bufc[at];
			if (c != 0) {
				((volatile char *)l->msg)[n++] = c;
			}
		}
		if (lastlog != NULL) {
			l->msg_len = n;
			__builtin_arm_dsb(0xf);
			l->magic = LASTLOG_MAGIC;
		}
		assert_wait_timeout((event_t)&chan, THREAD_UNINT, 10, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	thread_terminate(current_thread());
}

/* A place in a driver, written down at once: what the last one was before a reset that leaves no word (printed at the next start) */
void darwin_lastlog_mark(uint32_t place);
void
darwin_lastlog_mark(uint32_t place)
{
	struct lastlog *l = lastlog;

	if (l != NULL) {
		l->seen = (uint64_t)place | (uint64_t)place << 20 | (uint64_t)place << 40;      /* (memory loses bits over a restart: three of it) */
		__builtin_arm_dsb(0xf);
	}
}

/*
 * Why the phone was reset, as its power chip has it (PON block of the PM6125, 0x808-0x817 and 0x8c0-0x8c9), and the processor's own
 * watchdog (0xf017000: enable, status, bark, bite, in ticks of 32765 Hz): one that the boot loaders left running
 * would reset the phone some seconds into the run, and nobody here feeds it. Boot-arg soc_wdt=1: left as found.
 */
static void
reset_reason_say(void)
{
	const struct darwin_board *board = darwin_board();
	struct darwin_spmi arb;
	uint8_t r[16] = { 0 }, g[10] = { 0 };
	const char *problem = "no channel", *problem2 = NULL;
	bool ours = false;
	uint32_t keep = 0;
	int channel;
	vm_offset_t wdt;

	if (board == NULL || strcmp(board->soc, "sm6225") != 0) {
		return;
	}
	if ((wdt = ml_io_map(0xf017000, 0x1000)) != 0) {
		volatile uint32_t *w = (volatile uint32_t *)wdt;
		const uint32_t en = w[2], sts = w[3], bark = w[4], bite = w[5];

		(void)PE_parse_boot_argn("soc_wdt", &keep, sizeof(keep));
		if ((en & 1) && !keep) {
			w[1] = 1;               /* fed, */
			w[2] = 0;               /* and off */
			__builtin_arm_dsb(0xf);
		}
		printf("reset: the SoC's watchdog: enable %#x status %#x bark %u bite %u ticks -> enable %#x\n", en, sts, bark, bite, w[2]);
	}
	if (darwin_spmi_map(&arb) && (channel = darwin_spmi_find(&arb, 0x008, &ours)) >= 0) {
		const vm_offset_t in = darwin_spmi_observer(&arb, (uint32_t)channel);

		darwin_spmi_lock();
		problem = NULL;
		for (uint32_t i = 0; i < sizeof(r) && problem == NULL; i += 4) {
			problem = darwin_spmi_read(in, (uint8_t)(0x08 + i), r + i, 4);
		}
		for (uint32_t i = 0; i < sizeof(g) && problem2 == NULL; i += 2) {
			problem2 = darwin_spmi_read(in, (uint8_t)(0xc0 + i), g + i, 2);
		}
		darwin_spmi_unlock();
	}
	printf("reset: PON 808: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %s\n", r[0], r[1], r[2], r[3], r[4],
	    r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15], problem ? problem : "");
	printf("reset: PON 8c0: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %s\n", g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9],
	    problem2 ? problem2 : "");
}

/* boot-arg vuelta=N: into fastboot by itself N seconds after the drivers' start: how often a start fails, counted quickly from the host */
static void
vuelta_thread(void *seconds, __unused wait_result_t w)
{
	delay_for_interval((uint32_t)(uintptr_t)seconds, NSEC_PER_SEC);
	printf("vuelta: %u s: back to fastboot\n", (uint32_t)(uintptr_t)seconds);
	(void)restart_reason(2);
	psci_system_reset();
}

static void
lastlog_init(void)
{
	uint64_t pa = 0x5d000000;
	struct lastlog *l;

	(void)PE_parse_boot_argn("lastlog", &pa, sizeof(pa));
	if (pa == 0 || pmap_valid_address(pa) || (l = (struct lastlog *)ml_io_map((vm_offset_t)pa, round_page(sizeof(*l)))) == NULL) {
		return;
	}
	if (l->magic == LASTLOG_MAGIC && l->panic_len <= LASTLOG_TEXT && l->msg_len <= LASTLOG_MSG) {
		const uint32_t a = l->panic_len, b = l->msg_len;

		if ((lastlog_was = kalloc_data(a + b + 64, Z_WAITOK | Z_ZERO)) != NULL) {
			int h = scnprintf(lastlog_was, 64, "[panic text: %u bytes; log: %u]\n", a, b);
			for (uint32_t i = 0; i < a; i++) {
				lastlog_was[h + i] = ((volatile char *)l->panic)[i];
			}
			for (uint32_t i = 0; i < b; i++) {
				lastlog_was[h + a + i] = ((volatile char *)l->msg)[i];
			}
			lastlog_was_len = (uint32_t)h + a + b;
		}
		printf("lastlog: the kernel before this one left %u bytes of a panic and %u of its log (kern.last_log); last mark %u\n", a, b, (uint32_t)(((l->seen & l->seen >> 20) | (l->seen & l->seen >> 40) | (l->seen >> 20 & l->seen >> 40)) & 0xfffff));
		if (a > 0 && lastlog_was != NULL) {
			printf("lastlog: its panic: %.900s\n", lastlog_was);
		}
	} else {
		printf("lastlog: nothing left by the kernel before this one\n");
	}
	l->magic = 0;
	l->panic_len = l->msg_len = 0;
	l->seen = 0;
	lastlog = l;
	thread_t thread;
	if (kernel_thread_start(lastlog_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static int
sysctl_last_log SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return lastlog_was == NULL ? ENOENT : SYSCTL_OUT(req, lastlog_was, lastlog_was_len);
}
SYSCTL_PROC(_kern, OID_AUTO, last_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_last_log, "-", "");

void
darwin_failsafe_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	{
		uint32_t vuelta = 0;
		thread_t th;

		if (PE_parse_boot_argn("vuelta", &vuelta, sizeof(vuelta)) && vuelta != 0 &&
		    kernel_thread_start(vuelta_thread, (void *)(uintptr_t)vuelta, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
	}
	reset_reason_say();
	lastlog_init();
	if (!PE_parse_boot_argn("failsafe", &on, sizeof(on)) || on == 0) {
		return;
	}
	printf("failsafe: a reset leads to fastboot from here on%s\n", restart_reason(2) ? "" : " (NOT: the reason was not written)");
	if (kernel_thread_start(failsafe_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static int
sysctl_restart_phone SYSCTL_HANDLER_ARGS
{
	int value = 0, error;

#pragma unused(oidp, arg1, arg2)
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL || value < 1 || value > 3) {
		return error;
	}
	if (value == 1) {
		(void)restart_reason(0);
	} else if (!restart_reason(value == 2 ? 2 : 1)) {
		return EIO;
	}
	printf("\n--- kern.darwin.restart_phone: the whole phone restarts (PSCI SYSTEM_RESET), into %s ---\n", value == 1 ? "Android" : value == 2 ? "the bootloader" : "recovery");
	darwin_drivers_stop();
	psci_system_reset();
	return EIO;
}

SYSCTL_DECL(_kern_darwin);
SYSCTL_PROC(_kern_darwin, OID_AUTO, restart_phone, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_restart_phone, "I", "1: restart the whole phone (PSCI SYSTEM_RESET), into Android");

/*
 * kern.darwin.screen: the picture on the panel, a page at a time. The new value is the page's number (8 bytes), the old one
 * the page; page ~0 is the picture's geometry instead (width | height << 16 | stride << 32). Root alone, as every sysctl
 * that takes a value.
 */
extern uint64_t loader_screen_now(uint64_t *geometry);
extern void bcopy_phys(addr64_t from, addr64_t to, vm_size_t bytes);
extern addr64_t kvtophys(vm_offset_t va);

static int
sysctl_screen SYSCTL_HANDLER_ARGS
{
	uint64_t geometry = 0, page = 0;
	const uint64_t phys = loader_screen_now(&geometry);
	void *copy;
	int error;

#pragma unused(oidp, arg1, arg2)
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(page)) {
		return EINVAL;
	}
	if ((error = SYSCTL_IN(req, &page, sizeof(page))) != 0) {
		return error;
	}
	if (page == ~0ull) {
		return SYSCTL_OUT(req, &geometry, sizeof(geometry));
	}
	if (phys == 0 || geometry == 0 || (phys & (PAGE_SIZE - 1)) != 0 ||
	    page >= howmany((geometry >> 16 & 0xffff) * (geometry >> 32), PAGE_SIZE)) {
		return ENXIO;
	}
	if ((copy = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	bcopy_phys(phys + page * PAGE_SIZE, kvtophys((vm_offset_t)copy), PAGE_SIZE);
	error = SYSCTL_OUT(req, copy, PAGE_SIZE);
	kfree_data(copy, PAGE_SIZE);
	return error;
}
extern int darwin_passcode_bag(void *bytes, size_t length, bool put), darwin_passcode_wait(uint32_t *seen);
/* kern.darwin.passcode_bag: the passcode's state (iokit/Kernel/PasscodeState.cpp), for root alone: a verifier can be guessed at */
static int
sysctl_passcode_bag SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint8_t bag[104];
	int error = proc_suser(req->p);

	if (error != 0) {
		return error;
	}
	if (req->newptr != USER_ADDR_NULL) {
		if (req->newlen != sizeof(bag)) {
			return EINVAL;
		}
		if ((error = SYSCTL_IN(req, bag, sizeof(bag))) == 0) {
			error = darwin_passcode_bag(bag, sizeof(bag), true);
		}
	} else if ((error = darwin_passcode_bag(bag, sizeof(bag), false)) == 0) {
		error = SYSCTL_OUT(req, bag, sizeof(bag));
	}
	memset_s(bag, sizeof(bag), 0, sizeof(bag));
	return error;
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, passcode_bag, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_passcode_bag, "S", "");

/* kern.darwin.passcode_wait: given the count seen last, the count once it is another */
static int
sysctl_passcode_wait SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t seen = 0;
	int error = proc_suser(req->p);

	if (error != 0) {
		return error;
	}
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(seen)) {
		return EINVAL;
	}
	if ((error = SYSCTL_IN(req, &seen, sizeof(seen))) != 0 || (error = darwin_passcode_wait(&seen)) != 0) {
		return error;
	}
	return SYSCTL_OUT(req, &seen, sizeof(seen));
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, passcode_wait, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_passcode_wait, "I", "");

extern bool darwin_panel_sum(uint32_t out[4]);
/* kern.darwin.panel_sum: the display controller's sum of what it sends the panel (MiniIOMobileFramebuffer.cpp, panelSum) */
static int
sysctl_panel_sum SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t out[4] = {};
	char line[64];

	if (!darwin_panel_sum(out)) {
		return ENOTSUP;
	}
	snprintf(line, sizeof(line), "%08x %08x error %#x compressed %u", out[0], out[1], out[2], out[3]);
	return sysctl_handle_string(oidp, line, sizeof(line), req);
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, panel_sum, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_panel_sum, "A", "");

SYSCTL_PROC(_kern_darwin, OID_AUTO, screen, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_screen, "S", "the picture on the panel, a page at a time");

/* kern.darwin.pace: a new value of 1 starts over, 0 stops; read: the times (ns) and sums so far. MiniIOMobileFramebuffer.cpp */
extern uint32_t darwin_pace_on, darwin_pace_count;
extern uint64_t darwin_pace[2048][2];
static int
sysctl_pace SYSCTL_HANDLER_ARGS
{
	uint32_t on;

	if (req->newptr != USER_ADDR_NULL) {
		int error = SYSCTL_IN(req, &on, sizeof(on));

		if (error == 0) {
			darwin_pace_on = 0;
			if (on != 0) {
				darwin_pace_count = 0;
			}
			darwin_pace_on = on;
		}
		return error;
	}
	return SYSCTL_OUT(req, darwin_pace, (size_t)MIN(darwin_pace_count, 2048) * 16);
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, pace, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_pace, "S", "when the frames were shown");

/* kern.darwin.reel: new value ~0 records from now, ~1 how many there are (4 bytes), else page N of them. MiniIOMobileFramebuffer.cpp */
#define REEL_BYTES (240ull * (16 + 207 * 448 * 4))
extern uint8_t *darwin_reel;
extern uint32_t darwin_reel_count;
void darwin_cache_drop(const void *start, size_t size);
void
darwin_cache_drop(const void *start, size_t size)
{
	darwin_cache_flush((uintptr_t)start, (uintptr_t)start + size);
}

static int
sysctl_reel SYSCTL_HANDLER_ARGS
{
	uint64_t page = 0;
	int error;

#pragma unused(oidp, arg1, arg2)
	if (req->newptr == USER_ADDR_NULL || req->newlen != sizeof(page)) {
		return EINVAL;
	}
	if ((error = SYSCTL_IN(req, &page, sizeof(page))) != 0) {
		return error;
	}
	if (page == ~0ull) {
		if (darwin_reel == NULL) {
			vm_offset_t at = 0;

			if (kmem_alloc(kernel_map, &at, round_page(REEL_BYTES), KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				return ENOMEM;
			}
			darwin_reel = (uint8_t *)at;
		}
		darwin_reel_count = 0;
		return 0;
	}
	if (page == ~1ull) {
		return SYSCTL_OUT(req, &darwin_reel_count, sizeof(darwin_reel_count));
	}
	if (darwin_reel == NULL || page >= REEL_BYTES / PAGE_SIZE) {
		return ENXIO;
	}
	return SYSCTL_OUT(req, darwin_reel + page * PAGE_SIZE, PAGE_SIZE);
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, reel, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_reel, "S", "frames given to the panel");

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != DARWIN_TOUCH_DOWN && type != DARWIN_TOUCH_UP)) {
		return;
	}
	if (type == DARWIN_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct darwin_touch *t;

	darwin_cpufreq_hint();          /* (the interface is about to move: bsd/dev/board/cpufreq/cpufreq.c GOV_HINT_MS) */

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		darwin_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	if (from_driver) {
		count_fingers(type, finger);
	}
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
}

/* when a finger last touched the screen, in absolute time */
static uint64_t darwin_touch_last;

void
darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	darwin_touch_last = mach_absolute_time();
	touch_post(type, finger, x, y, true);
}

/* the program reading the queue (its process ID), 0: none yet; with touch_lock held */
static int touch_reader;

static bool
touch_root(void)
{
	return suser(kauth_cred_get(), NULL) == 0;
}

static int
touch_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	int me = proc_selfpid(), held = 0, error = 0;

	if ((flags & FWRITE) != 0 && !touch_root()) {
		return EPERM;
	}
	if ((flags & FREAD) == 0 || touch_root()) {
		return 0;
	}
	lck_mtx_lock(&touch_lock);
	if (touch_reader != 0 && touch_reader != me) {
		proc_t reader = proc_find(touch_reader);

		if (reader != NULL) {
			proc_rele(reader);
			held = touch_reader;
			error = EBUSY;
		}
	}
	if (error == 0) {
		touch_reader = me;      /* (the one before gone: its process ended without the node's last close) */
	}
	lck_mtx_unlock(&touch_lock);
	if (error != 0) {
		printf("darwin-touch: pid %d may not read the touches: pid %d does\n", me, held);
	}
	return error;
}

/* (the node's last close: nobody has it open any more) */
static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&touch_lock);
	touch_reader = 0;
	lck_mtx_unlock(&touch_lock);
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_touch t;
	int error = 0, moved = 0;

	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		/* (room for no record: refused at once, not slept on until a touch and then answered as the end of the file) */
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "darwin-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_touch t;
	int error = 0;

	if (!touch_root()) {
		return EPERM;           /* (also for a descriptor root opened and handed on) */
	}
	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < DARWIN_TOUCH_DOWN || t.type > DARWIN_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
darwin_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-touch") == NULL) {
		printf("darwin-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
}
