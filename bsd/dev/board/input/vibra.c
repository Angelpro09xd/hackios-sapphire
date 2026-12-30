/*
 * The vibration motor of the Redmi Note 13 (sm6225): a plain motor on a regulator of the PM7250B made for it (SPMI slave 3,
 * peripheral 0x53: Linux's leds-qpnp-vibrator-ldo.c), on or off, its strength the voltage. Darwin plays its haptics as a waveform
 * on the "Actuator" of the audio plug-in, which writes the samples to /dev/darwin-haptic (16 bits, one channel, 48000 a second, as
 * bsd/dev/board/haptic.c takes them): the motor runs while there is something to feel in them, a little longer than a tap lasts,
 * for it needs some 20 ms to be felt at all. With the motor there, AHSFirmwareReadyNotifier is published, and Darwin's haptic
 * server starts (iokit/Kernel/BoardHaptics.cpp) -- without it the first player of a ringtone, and SpringBoard at each feedback,
 * waited a second for a server that never came, and the ringtones, which have a track of haptics, did not play.
 * Boot-arg vibra=0: none of it. kern.vibra=N: on for N ms (at most 2000).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/board/drivers.h>
#include <sys/board/services.h>

#include "kernel.h"

#pragma clang diagnostic ignored "-Wmissing-prototypes"

static uint32_t
rd(vm_offset_t at)
{
	uint32_t v = *(volatile uint32_t *)at;

	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
wr(vm_offset_t at, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)at = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

#include "spmi.h"

#define VIB_ID          0x353           /* slave 3, peripheral 0x53 */
#define VIB_STATUS      0x08            /* bit 7: the regulator is up */
#define VIB_VSET        0x40            /* two bytes, millivolts */
#define VIB_ENABLE      0x46            /* bit 7 */
#define FELT            500             /* a sample louder than this is something to feel */
#define QUIET_US        12000           /* the waveform is over: no such sample for this long (a write is 5 to 21 ms of it) */
#define SHORTEST_US     22000           /* the motor's shortest run that is felt */
#define LONGEST_US      10000000        /* and its longest without a pause */

static struct darwin_spmi arb;
static vm_offset_t vib_read, vib_write;
static volatile uint64_t heard_at;      /* when the last sample to feel came */
static volatile uint32_t heard_peak;    /* the loudest since the motor's thread looked */
static volatile uint64_t asked_until;   /* kern.vibra */
static char wake;

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static bool
motor(bool on, uint32_t millivolts)
{
	const uint8_t v[2] = { (uint8_t)millivolts, (uint8_t)(millivolts >> 8) };
	const char *problem = NULL;
	static uint32_t set;

	darwin_spmi_lock();
	if (on && set != millivolts) {
		problem = darwin_spmi_write_bytes(vib_write, VIB_VSET, v, 2);
		set = problem == NULL ? millivolts : 0;
	}
	if (problem == NULL) {
		problem = darwin_spmi_write(vib_write, VIB_ENABLE, on ? 0x80 : 0);
	}
	darwin_spmi_unlock();
	if (problem != NULL) {
		printf("vibra: the motor %s: %s\n", on ? "on" : "off", problem);
	}
	return problem == NULL;
}

static void
nap(uint32_t us)
{
	assert_wait_timeout((event_t)&wake, THREAD_UNINT, us, NSEC_PER_USEC);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
vibra_thread(__unused void *a, __unused wait_result_t w)
{
	unsigned runs = 0;
	uint8_t was[7] = { 0 };

	nap(3000000);                   /* IOKit's platform first */
	darwin_spmi_lock();
	(void)darwin_spmi_read(vib_read, VIB_VSET, was, 7);
	darwin_spmi_unlock();
	printf("vibra: the motor's regulator: %u mV, enable %#x; what Darwin plays on its actuator is felt from here on\n",
	    was[0] | was[1] << 8, was[6]);
	DarwinHapticsReady();
	for (;;) {
		uint64_t began, now;
		uint32_t peak;

		assert_wait((event_t)&wake, THREAD_UNINT);
		now = now_us();
		if (now - heard_at < QUIET_US || now < asked_until) {
			thread_wakeup((event_t)&wake);
		}
		thread_block(THREAD_CONTINUE_NULL);
		now = began = now_us();
		if (now - heard_at >= QUIET_US && now >= asked_until) {
			continue;
		}
		nap(1500);              /* (the rest of its first samples) */
		peak = heard_peak;
		heard_peak = 0;
		if (!motor(true, now < asked_until || peak > 9000 ? 3000 : peak > 3000 ? 2600 : 2200)) {
			nap(1000000);
			continue;
		}
		do {
			nap(4000);
			now = now_us();
		} while (now - began < LONGEST_US && (now - began < SHORTEST_US || now - heard_at < QUIET_US || now < asked_until));
		(void)motor(false, 0);
		if (++runs <= 20) {
			printf("vibra: %llu ms, peak %u\n", (now_us() - began) / 1000, peak);
		}
		if (now - began >= LONGEST_US) {
			nap(1000000);
		}
	}
}

static int
vibra_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

/* the audio server's thread: must not wait */
static int
vibra_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	uint32_t peak = 0;
	int error = 0;

	while (uio_resid(uio) >= 2) {
		int bytes = uio_resid(uio) > (user_ssize_t)sizeof(samples) ? (int)sizeof(samples) : (int)(uio_resid(uio) & ~1);

		if ((error = uiomove((caddr_t)samples, bytes, uio)) != 0) {
			break;
		}
		for (int i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
	}
	if (peak > FELT) {
		heard_peak = peak > heard_peak ? peak : heard_peak;
		heard_at = now_us();
		thread_wakeup((event_t)&wake);
	}
	return error;
}

static const struct cdevsw vibra_cdevsw = {
	.d_open = vibra_open, .d_close = vibra_open, .d_read = eno_rdwrt, .d_write = vibra_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static int
sysctl_vibra SYSCTL_HANDLER_ARGS
{
	int value = 0, changed = 0;
	const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	(void)oidp; (void)arg1; (void)arg2;
	if (error == 0 && changed) {
		if (vib_write == 0) {
			return ENXIO;
		}
		asked_until = now_us() + (uint64_t)(value < 0 ? 0 : value > 2000 ? 2000 : value) * 1000;
		thread_wakeup((event_t)&wake);
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, vibra, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_vibra, "I", "");

void
darwin_vibra_init(void)
{
	const struct darwin_board *board = darwin_board();
	uint32_t on = 1;
	bool ours = false;
	thread_t thread;
	int channel, major;

	(void)PE_parse_boot_argn("vibra", &on, sizeof(on));
	if (on == 0 || board == NULL || strcmp(board->soc, "sm6225") != 0 || !darwin_spmi_map(&arb)) {
		return;
	}
	channel = darwin_spmi_find(&arb, VIB_ID, &ours);
	if (channel < 0 || !ours || (vib_write = darwin_spmi_map_write(&arb, (uint32_t)channel)) == 0) {
		printf("vibra: the motor's regulator is not ours (channel %d)\n", channel);
		return;
	}
	vib_read = darwin_spmi_observer(&arb, (uint32_t)channel);
	major = cdevsw_add(-1, &vibra_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-haptic") == NULL) {
		printf("vibra: /dev/darwin-haptic cannot be made\n");
		return;
	}
	if (kernel_thread_start(vibra_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
