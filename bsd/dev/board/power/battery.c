/*
 * The battery, as the phone's resident UEFI reports it (feature battery-uefi).
 *
 * On a phone whose charger is behind the audio DSP (qcom,battery-charger over PMIC GLINK) rather
 * than a fuel gauge of its own, the resident UEFI carries Qualcomm's charger drivers.  xnuloader owns that firmware context on core 0,
 * polls it, and publishes a read-only cache; XNU only consumes that cache.
 * Charger limits and JEITA protection therefore remain firmware-owned.
 *
 * What is read is only believed while it is new: a cache whose loader has stopped polling still looks whole, and
 * an audio DSP that has stopped answering simply says nothing more. The source in use that has said nothing new
 * for BATTERY_QUIET_SECONDS is taken for quiet: its temperature is no longer handed out (-273), which the
 * flashlight's guard takes for trouble (darwin_battery_went_quiet()), and this is said once, and once again when
 * it speaks again. A quiet audio DSP gives way to the loader's cache while that is new.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/battery.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "battery_core.h"
/* what is said goes to the loader's log as it is said, and to the kernel's (board/log.h) */
#include "log.h"
#define printf darwin_say

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures;

SYSCTL_NODE(_kern, OID_AUTO, darwin, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the values the drivers keep");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

/* what was loaded so far is loaded before what follows (the loader writes the cache on another core) */
static inline void
barrier(void)
{
#if defined(__arm64__) || defined(__aarch64__)
	__asm__ volatile ("dmb ishld" ::: "memory");
#else
	__asm__ volatile ("" ::: "memory");     /* (the host tests on another processor) */
#endif
}

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		barrier();
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		barrier();
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

static int battery_source_dsp;

/*
 * When the source in use last said something new (mach_absolute_time): the loader's cache when its polls or its
 * sequence have moved on since the last look, the audio DSP's battery manager at every report. Written under
 * battery_report_lock; read without it (a 64-bit word: read whole).
 */
#define BATTERY_QUIET_SECONDS   60
static uint64_t battery_fresh_at;
static bool battery_heard;              /* the source in use has said something in this run */
static bool battery_quiet_said;         /* that it went quiet was said, and not yet that it speaks again */
static bool battery_dsp_gave_way;       /* the audio DSP went quiet and the loader's cache was passed on again */
static uint32_t loader_polls, loader_sequence;  /* the cache's at the last whole look */

static const char *
battery_source_name(void)
{
	return battery_source_dsp ? "the audio DSP's battery manager" : "xnuloader's cache";
}

/* nothing new from the source in use for BATTERY_QUIET_SECONDS, at `now` */
static bool
battery_silent_at(uint64_t now)
{
	uint64_t limit, fresh_at = __atomic_load_n(&battery_fresh_at, __ATOMIC_RELAXED);

	nanoseconds_to_absolutetime(BATTERY_QUIET_SECONDS * NSEC_PER_SEC, &limit);
	return __atomic_load_n(&battery_heard, __ATOMIC_RELAXED) && now > fresh_at && now - fresh_at >= limit;
}

/* The same, and said when it changes: once on going quiet, once on speaking again. */
static bool
battery_quiet(void)
{
	bool quiet = battery_silent_at(mach_absolute_time());

	if (__atomic_exchange_n(&battery_quiet_said, quiet, __ATOMIC_RELAXED) != quiet) {
		if (quiet) {
			printf("battery: nothing new from %s for %d s: the battery's temperature is taken for unknown until there is\n",
			    battery_source_name(), BATTERY_QUIET_SECONDS);
		} else {
			printf("battery: %s has news again: the battery's temperature is known again (%d C)\n", battery_source_name(),
			    battery_temperature_c);
		}
	}
	return quiet;
}

/*
 * A temperature that no cell has -- a thermistor open or shorted, a word of the firmware's status that is something
 * else (the loader passes it on unchecked), a number of the DSP's near the int's end -- is not a temperature: it is
 * taken for "not known" (-273). Taken as it was, a cell said to be at -400 C was cool enough for the flashlight's
 * guard, one at 6553 C kept the light off for good, and one near the int's end was multiplied past it for Darwin.
 */
#define BATTERY_COLDEST_C       (-40)
#define BATTERY_HOTTEST_C       100
static bool battery_temperature_was_known;      /* a temperature that can be was taken in this run */

static int
battery_plausible_c(int c)
{
	if (c < BATTERY_COLDEST_C || c > BATTERY_HOTTEST_C) {
		return -273;
	}
	__atomic_store_n(&battery_temperature_was_known, true, __ATOMIC_RELAXED);
	return c;
}

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known, or no longer */
int
darwin_battery_temperature(void)
{
	return battery_quiet() ? -273 : battery_temperature_c;
}

/*
 * For the flashlight's guard: a temperature known earlier in this run is no longer reported -- its source went
 * quiet holding one, or what it says now cannot be a temperature (battery_plausible_c()). Never true where no
 * battery was ever heard of, nor where no temperature that can be was ever said.
 */
bool
darwin_battery_went_quiet(void)
{
	return __atomic_load_n(&battery_temperature_was_known, __ATOMIC_RELAXED) &&
	       (battery_quiet() || battery_temperature_c == -273);
}

static int battery_shown_tenths = -1;   /* what iOS is shown, tenths of a percent (-1: nothing yet) */
/*
 * Boot-arg battery_shown=N (a test): iOS is shown N percent whatever the cell says, the rest (voltage, current, the
 * charger, the temperature) as it is -- for iOS's own low-battery alert at 19, an alert to look at on purpose
 * (the Metal plug-in's binning once left one out of most frames while a finger moved on it). The log's battery lines say N
 * as well.
 */
static uint32_t battery_shown_override = ~0u;

SYSCTL_INT(_kern_darwin, OID_AUTO, battery_shown, CTLFLAG_RD | CTLFLAG_LOCKED, &battery_shown_tenths, 0,
    "the charge iOS is shown, tenths of a percent: the firmware's when the voltage agrees, else the voltage's (-1 if none)");


/*
 * How long the charge lasts, for Darwin's power source to say beside the percentage (battery_core.h has what is
 * said when; after the idea of the OnePlus Nord 2 port's piece 0701). The current of every reading that is handed
 * on, the loader's or the audio DSP's, goes into the one average; the charge is the gauge's count of it, or the full
 * charge the gauge has learnt at the percentage shown -- so a phone whose only source is the loader's cache, which
 * has neither, is never told a time, and one whose audio DSP reports is.
 * Boot-arg battery_time=0: nothing is averaged and nothing of it is said to Darwin, whose power source is then as
 * it was before this (no TimeRemaining, AvgTimeToEmpty or AvgTimeToFull at all).
 */
static struct bat_time battery_time;
static uint32_t battery_time_wanted = ~0u;      /* (~0: the boot-arg is not read yet) */
static int battery_minutes = BAT_TIME_UNKNOWN, battery_average_ma;
static int battery_time_said_way = 2;           /* which way the charge went when a time was last said in the log */
static int battery_full_uah;                    /* (below, with the audio DSP's other figures) */

SYSCTL_INT(_kern_darwin, OID_AUTO, battery_minutes, CTLFLAG_RD | CTLFLAG_LOCKED, &battery_minutes, 0,
    "minutes until the battery is empty, or full while it takes charge; -1 not known, -2 not worked out (battery_time=0)");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_average_ma, CTLFLAG_RD | CTLFLAG_LOCKED, &battery_average_ma, 0,
    "the battery's current averaged over about a minute, in milliamps, more than 0 while it takes charge");

/* What is handed on gets its minutes, and the average its look. Under battery_report_lock, as all of a report. */
static void
battery_time_tell(struct darwin_battery_state *state)
{
	uint64_t now_ns;
	int way, minutes;

	if (battery_time_wanted == ~0u) {
		battery_time_wanted = 1;
		PE_parse_boot_argn("battery_time", &battery_time_wanted, sizeof(battery_time_wanted));
	}
	if (!battery_time_wanted) {
		state->minutes_to_empty = state->minutes_to_full = battery_minutes = BAT_TIME_OFF;
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	way = bat_time_way(state->external, state->status);
	bat_time_look(&battery_time, way, state->current_ua, now_ns / NSEC_PER_MSEC);
	/* (no battery: no time. The average is the look's own way, which is this reading's unless its current cannot be) */
	minutes = state->present && battery_time.way == way ? bat_time_minutes(&battery_time,
	    bat_time_charge_uah(state->charge_uah, state->full_uah > 0 ? state->full_uah : battery_full_uah,
	    state->percent_hundredths), state->full_uah > 0 ? state->full_uah : battery_full_uah) : BAT_TIME_UNKNOWN;
	battery_average_ma = battery_time.average_ua / 1000;
	if (minutes >= 0 && battery_time_said_way != way) {
		/* (once each time the charge turns: what Darwin is told can be read beside it, userland's battery_test) */
		battery_time_said_way = way;
		printf("battery: at %d mA on average, %d min until it is %s: said to Darwin from here on\n", battery_average_ma,
		    minutes, way > 0 ? "full" : "empty");
	}
	battery_minutes = minutes;
	state->minutes_to_empty = way < 0 ? minutes : BAT_TIME_UNKNOWN;
	state->minutes_to_full = way > 0 ? minutes : BAT_TIME_UNKNOWN;
}

/*
 * DarwinBatteryReport() takes one caller at a time, and two threads call it: the loader's readings here and the audio DSP's
 * battery manager (darwin_battery_report()). Both at once had the service's properties replaced under the other's
 * update, or two power sources made at the first reading. The lock is held around each report, and the readings
 * here look again under it whether the DSP has taken over. The values kept for the sysctls and for the flashlight's
 * guard are taken under it too, with the look at which source is in use: the loader's readings took theirs after
 * the look, unlocked, and a report of the DSP's that came in between -- its first, or its first after it had gone
 * quiet -- was written over by the cache's, the DSP then the source and its temperature, its charge not the ones
 * kept until it reported again.
 */
static LCK_GRP_DECLARE(battery_lock_group, "darwin-battery");
static LCK_MTX_DECLARE(battery_report_lock, &battery_lock_group);

/*
 * The firmware's reading as iOS's power source wants it (iokit/Kernel/BoardBattery.cpp): the charge judged by
 * bsd/dev/board/power/battery_core.h, the current the other way round (iOS's is more than 0 while the battery takes charge), and
 * charging only while charge goes in -- on a computer's port the phone can draw more than the port gives, and is
 * then on a charger and not charging, as iOS says of a battery on hold. Not while the audio DSP's battery manager
 * reports (darwin_battery_report): it knows better.
 */
static void
battery_tell_ios(const struct loader_battery *sample)
{
	const int mv = (sample->flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample->voltage_mv : -1;
	const int external = (sample->flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	/* (a current that cannot be is none: battery_core.h, BAT_MOST_MA) */
	const int ma = sample->current_ma >= -BAT_MOST_MA && sample->current_ma <= BAT_MOST_MA ? sample->current_ma : 0;
	const int gaining = external && ma < BAT_GAINING_MA;
	struct darwin_battery_state state;

	if (battery_source_dsp) {
		return;
	}
	battery_shown_tenths = bat_shown_tenths(battery_shown_tenths,
	    bat_estimate_tenths(sample->soc_percent, (sample->flags & LOADER_BATTERY_SOC_ESTIMATED) != 0, mv, ma), gaining);
	if (battery_shown_override <= 100) {
		battery_shown_tenths = (int)battery_shown_override * 10;
	}
	memset(&state, 0, sizeof(state));
	state.percent_hundredths = battery_shown_tenths * 10;
	state.voltage_uv = mv > 0 ? mv * 1000 : 0;
	state.current_ua = -ma * 1000;
	state.temperature_hundredths = battery_plausible_c(sample->temperature_c) * 100;
	state.present = (sample->flags & LOADER_BATTERY_PRESENT) != 0;
	state.external = external;
	/* (POWER_SUPPLY_STATUS_*: charging 1, discharging 2, not charging 3, full 4) */
	state.status = !external ? 2 : gaining ? 1 : battery_shown_tenths >= 1000 ? 4 : 3;
	lck_mtx_lock(&battery_report_lock);
	if (!battery_source_dsp) {
		battery_time_tell(&state);
		DarwinBatteryReport(&state);
	}
	lck_mtx_unlock(&battery_report_lock);
	{
		uint64_t now_ns;

		/* (a line a look, beside the thermal ones: userland/darwin/tools/frames.py shows what the battery did in each phase) */
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		darwin_tl("tl: b at %llu shown %d mv %d ma %d c %d external %d\n", now_ns / 1000, battery_shown_tenths, mv,
		    -ma, battery_plausible_c(sample->temperature_c), external);
	}
}

/*
 * A look at the loader's cache. It is new when the loader has polled since the last look (its polls or its sequence
 * moved on; the loader polls every 5 seconds while the kernel runs, except while the kernel's own UFS list is in).
 * While the audio DSP's battery manager reports, the cache is only looked at: the DSP knows better, unless it has
 * gone quiet while the cache is new -- then the cache is passed on again, until the DSP speaks again.
 */
static void
battery_poll(void)
{
	struct loader_battery sample;
	bool fresh, taken_over = false;

	if (!battery_snapshot(&sample) || sample.magic != LOADER_BATTERY_MAGIC ||
	    sample.version != LOADER_BATTERY_VERSION || sample.size < sizeof(sample) ||
	    !(sample.flags & LOADER_BATTERY_VALID) || sample.soc_percent < 0 || sample.soc_percent > 100) {
		battery_failures++;
		return;
	}
	lck_mtx_lock(&battery_report_lock);
	fresh = loader_polls != sample.polls || loader_sequence != sample.sequence || !battery_heard;
	loader_polls = sample.polls;
	loader_sequence = sample.sequence;
	if (battery_source_dsp && fresh && battery_silent_at(mach_absolute_time())) {
		battery_source_dsp = 0;
		battery_dsp_gave_way = taken_over = true;
		/* (what is shown goes on from the DSP's last figure, not from the cache's of before the DSP spoke) */
		battery_shown_tenths = battery_soc_percent * 10;
	}
	if (battery_source_dsp) {
		lck_mtx_unlock(&battery_report_lock);
		return;
	}
	if (fresh) {
		__atomic_store_n(&battery_fresh_at, mach_absolute_time(), __ATOMIC_RELAXED);
		__atomic_store_n(&battery_heard, true, __ATOMIC_RELAXED);
	}
	/* (under the lock, with the look above: see battery_report_lock) */
	battery_soc_percent = sample.soc_percent;
	battery_voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
	battery_current_ma = sample.current_ma;
	battery_temperature_c = battery_plausible_c(sample.temperature_c);
	battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
	battery_soc_estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	battery_updates++;
	lck_mtx_unlock(&battery_report_lock);
	if (taken_over) {
		/* (this says it, not battery_quiet(): the source is another now, and it is not quiet) */
		__atomic_store_n(&battery_quiet_said, false, __ATOMIC_RELAXED);
		printf("battery: nothing new from the audio DSP's battery manager for %d s: xnuloader's cache, which is new, is "
		    "passed on again\n", BATTERY_QUIET_SECONDS);
	}
	battery_tell_ios(&sample);
}

/*
 * What the audio DSP's battery manager says (bsd/dev/board/soc/adsp.c, with adsp=1 unless battmgr=0):
 * the values that Android shows, from where Android takes them. They are kept here for the sysctls
 * and passed on to the power source that Darwin reads (iokit/Kernel/BoardBattery.cpp).
 */
static int battery_design_uah, battery_cycles;  /* (and battery_full_uah, above) */

SYSCTL_INT(_kern_darwin, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_darwin, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

void
darwin_battery_report(const struct darwin_battery_state *b)
{
	int percent = (b->percent_hundredths + 50) / 100;
	const int hundredths = b->temperature_hundredths;
	struct darwin_battery_state told = *b;  /* what is handed on: the DSP's, and how long the charge lasts */
	bool back;

	/* (under the lock, as the loader's readings: see battery_report_lock) */
	lck_mtx_lock(&battery_report_lock);
	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	/*
	 * (looked at before it is rounded: near the int's end, adding to it went past. Rounded half away from 0: C's division
	 * goes toward 0, and + 50 made -1.00 C 0 C, -40.00 C -39 C)
	 */
	battery_temperature_c = hundredths >= BATTERY_COLDEST_C * 100 && hundredths <= BATTERY_HOTTEST_C * 100 ?
	    battery_plausible_c((hundredths + (hundredths < 0 ? -50 : 50)) / 100) : -273;
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	back = !battery_source_dsp && battery_dsp_gave_way;
	battery_dsp_gave_way = false;
	battery_source_dsp = 1;
	__atomic_store_n(&battery_fresh_at, mach_absolute_time(), __ATOMIC_RELAXED);
	__atomic_store_n(&battery_heard, true, __ATOMIC_RELAXED);
	battery_updates++;
	battery_time_tell(&told);
	DarwinBatteryReport(&told);
	lck_mtx_unlock(&battery_report_lock);
	if (back) {
		printf("battery: the audio DSP's battery manager speaks again: its readings are passed on again\n");
	}
	(void)battery_quiet();          /* (that it speaks again, if it had gone quiet) */
}

/*
 * The audio DSP's battery manager is gone for good in this run (the DSP has said it gave up: adsp.c). Its last report
 * said what the port and the battery were then -- a charger on, charging -- and with no other source (the loader's
 * cache is not valid where the firmware has no charger protocols) iOS went on showing that: the bolt with the cable
 * out. From here the charge stays at its last figure, and nothing is said to be on the port or going into the battery:
 * not known is shown as not there, not as the last thing heard.
 */
void
darwin_battery_source_lost(const char *why)
{
	struct darwin_battery_state told;

	lck_mtx_lock(&battery_report_lock);
	if (!battery_source_dsp) {
		lck_mtx_unlock(&battery_report_lock);
		return;
	}
	memset(&told, 0, sizeof(told));
	told.percent_hundredths = battery_soc_percent * 100;
	told.voltage_uv = battery_voltage_mv * 1000;
	told.temperature_hundredths = battery_temperature_c > -273 ? battery_temperature_c * 100 : 2500;
	told.present = battery_present;
	told.external = 0;
	told.status = 3;                        /* POWER_SUPPLY_STATUS_NOT_CHARGING */
	told.full_uah = battery_full_uah;
	told.design_uah = battery_design_uah;
	told.cycles = battery_cycles;
	battery_charger_present = 0;
	battery_charging = 0;
	battery_current_ma = 0;
	battery_charger_action = 3;
	battery_time_tell(&told);
	DarwinBatteryReport(&told);
	lck_mtx_unlock(&battery_report_lock);
	printf("battery: %s: its last charge (%d%%) is kept, the port and the charging are no longer said to be as it last said\n",
	    why, battery_soc_percent);
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		battery_poll();
		(void)battery_quiet();  /* (said here too: nothing else may ask) */
		if (tick % 12 == 0) {
			printf("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%llu reads, %llu failed)\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures);
		}
		delay_for_interval(5000, NSEC_PER_MSEC);
	}
}

/*
 * The Redmi Note 13's (sm6225) battery: a PM7250B's gauge (QG, 0x4800) and charger (SMB5, 0x1000 to 0x13ff) on SPMI
 * slave 2, read here with nothing in between: no loader's cache and no audio DSP. As the iOS 16 port's 0206 to 0328:
 * the start is Android's own percent while it is fresh (the gauge's SDAM, 0xb100, stamped with the PM6125's RTC), else
 * the cell's open-circuit curve at the voltage with the current's drop taken out; from then on the charge is counted.
 * Reads, and one write: qg_input_limit(). Boot-arg battery=1 (0, or absent: off).
 */
#include "mmio.h"
#include "spmi.h"

#define QG_CAPACITY_UAH         (5020ll * 1000)
#define QG_POLL_MS              2000

static struct darwin_spmi qg_arb;

/* `n' registers from sid's address on; false when the PMIC did not answer */
static bool
qg_read(unsigned sid, unsigned address, uint8_t *bytes, unsigned n)
{
	static struct { uint16_t id; int channel; } known[8];
	const uint16_t id = (uint16_t)(sid << 8 | address >> 8);
	const char *problem;
	unsigned slot;

	for (slot = 0; slot < 8 && known[slot].id != id && known[slot].id != 0; slot++) {
	}
	if (slot == 8) {
		return false;
	}
	if (known[slot].id == 0) {
		known[slot].channel = darwin_spmi_find(&qg_arb, id, NULL);
		known[slot].id = id;
	}
	if (known[slot].channel < 0) {
		return false;
	}
	darwin_spmi_lock();
	problem = darwin_spmi_read(darwin_spmi_observer(&qg_arb, (uint32_t)known[slot].channel), (uint8_t)address, bytes, n);
	darwin_spmi_unlock();
	return problem == NULL;
}

static bool
qg_word(unsigned address, uint16_t *value)
{
	uint8_t b[2];

	if (!qg_read(2, address, b, 2)) {
		return false;
	}
	*value = (uint16_t)(b[0] | b[1] << 8);
	return true;
}

/* hundredths of a percent at that open-circuit voltage: the 25 C column of the phone's device tree (guanyu, 5000 mAh) */
static int
qg_curve(int mv)
{
	static const uint16_t volts[] = { 3000, 3325, 3474, 3563, 3625, 3671, 3696, 3704, 3709, 3720, 3736, 3753, 3766, 3778, 3789,
		                          3797, 3806, 3816, 3829, 3844, 3860, 3879, 3892, 3909, 3932, 3962, 3985, 4004, 4041, 4083,
		                          4129, 4178, 4230, 4282, 4331, 4377, 4422, 4452, 4495 };
	static const uint8_t soc[] = { 0, 1, 2, 3, 4, 5, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 50, 52, 54, 56,
		                       58, 60, 64, 68, 72, 76, 80, 84, 88, 92, 96, 98, 100 };
	const unsigned n = sizeof(soc);

	_Static_assert(sizeof(volts) / sizeof(volts[0]) == sizeof(soc), "the curve");
	if (mv <= volts[0]) {
		return 0;
	}
	for (unsigned i = 1; i < n; i++) {
		if (mv < volts[i]) {
			return soc[i - 1] * 100 + (mv - volts[i - 1]) * (soc[i] - soc[i - 1]) * 100 / (volts[i] - volts[i - 1]);
		}
	}
	return 10000;
}

/* Android's percent, from the gauge's SDAM, when it is no older than ten minutes; -1 otherwise */
static int
qg_androids(int *temperature_tenths)
{
	uint8_t valid, soc, temp[2], when[4], magic[4], now[4];
	uint32_t stamp, clock;

	if (!qg_read(2, 0xb146, &valid, 1) || !qg_read(2, 0xb147, &soc, 1) || !qg_read(2, 0xb148, temp, 2) ||
	    !qg_read(2, 0xb154, when, 4) || !qg_read(2, 0xb180, magic, 4) || !qg_read(0, 0x6048, now, 4)) {
		printf("battery: the gauge's SDAM or the RTC does not answer\n");
		return -1;
	}
	memcpy(&stamp, when, 4);
	memcpy(&clock, now, 4);
	printf("battery: Android's gauge left %u%% (valid %u, magic %02x%02x%02x%02x), %d s ago\n", soc, valid, magic[3], magic[2],
	    magic[1], magic[0], (int)(clock - stamp));
	if (valid != 1 || magic[0] != 0x78 || magic[1] != 0x56 || magic[2] != 0x34 || magic[3] != 0x12 || soc > 100 ||
	    clock < stamp || clock - stamp > 600) {
		return -1;
	}
	*temperature_tenths = (int16_t)(temp[0] | temp[1] << 8);
	return soc;
}

/*
 * The charger comes up in "USB 5/1" mode (USBIN_ICL_OPTIONS, 0x1366, bit 0 clear): 500 mA from any source, less than
 * iOS spends. With the bit set, as Linux's smb5 leaves it, the limit follows the source the hardware detects (a
 * computer's port 500 mA, a wall charger's more). The iOS 16 port's 0242. Boot-arg battery_charge=0: left alone.
 */
static void
qg_input_limit(void)
{
	static int mode = -1;
	uint8_t was = 0, now = 0;
	const char *problem;
	vm_offset_t out;
	bool ours = false;
	int channel;

	if (mode < 0) {
		uint32_t on = 1;

		PE_parse_boot_argn("battery_charge", &on, sizeof(on));
		mode = on != 0;
	}
	if (mode == 0 || !qg_read(2, 0x1366, &was, 1) || (was & 1)) {
		return;
	}
	channel = darwin_spmi_find(&qg_arb, 0x213, &ours);
	if (channel < 0 || !ours || (out = darwin_spmi_map_write(&qg_arb, (uint32_t)channel)) == 0) {
		printf("battery: the charger's input channel is not ours: its limit stays\n");
		mode = 0;
		return;
	}
	darwin_spmi_lock();
	problem = darwin_spmi_write(out, 0x66, was | 1);
	darwin_spmi_unlock();
	(void)qg_read(2, 0x1366, &now, 1);
	printf("battery: the charger's input limit is the hardware's now: %#x -> %#x%s%s\n", was, now, problem ? ": " : "",
	    problem ? problem : "");
	if (problem != NULL || !(now & 1)) {
		mode = 0;                       /* (not every two seconds) */
	}
}

static void
qg_thread(__unused void *parameter, __unused wait_result_t result)
{
	static const uint16_t volts_at[] = { 0x48c0, 0x4880, 0x4890, 0x4870 }, amps_at[] = { 0x48c2, 0x4882, 0x48a0, 0x4872 };
	uint64_t then = 0, began = mach_absolute_time();
	int64_t charge = -1;
	int shown = -1, resistance = 150, before_mv = 0, before_ma = 0, temperature = 250;
	unsigned still = 0, full_looks = 0, light = 0, failed = 0;
	uint16_t last_v = 0, last_i = 0;
	bool from_android = false;

	for (unsigned look = 0;; look++) {
		uint8_t subtype = 0, usb = 0, path = 0, charger = 0, error = 0, jeita = 0;
		uint16_t v = 0, i = 0;
		struct darwin_battery_state state;
		uint64_t now, ns;
		int mv = 0, ma = 0, ocv, curve, target, which;
		bool external, charging, full, live, amps;

		if (look != 0) {
			delay_for_interval(QG_POLL_MS, NSEC_PER_MSEC);
		}
		if (!qg_read(2, 0x1310, &usb, 1) || !qg_read(2, 0x110b, &path, 1) || !qg_read(2, 0x1006, &charger, 1) ||
		    !qg_read(2, 0x1007, &error, 1) || !qg_read(2, 0x100d, &jeita, 1) || !qg_read(2, 0x4805, &subtype, 1)) {
			battery_failures++;
			if (failed++ % 100 == 0) {
				printf("battery: the PM7250B does not answer\n");
			}
			continue;
		}
		/* the newest sample; the average of the gauge's S2; its FIFO; the one taken at power on */
		for (which = 0; which < 4; which++) {
			if (qg_word(volts_at[which], &v) && v != 0 && v != 0x8000) {
				mv = (int)((uint64_t)v * 194637 / 1000000);
				if (mv >= 2800 && mv <= 4600) {
					break;
				}
			}
		}
		if (which == 4) {
			battery_failures++;
			if (failed++ % 100 == 0) {
				printf("battery: the gauge has no voltage (raw %#x)\n", v);
			}
			continue;
		}
		amps = (subtype == 3 || subtype == 4) && qg_word(amps_at[which], &i) && i != 0x8000;
		if (amps) {
			/* (the gauge's is less than 0 while charging: Darwin's is more) */
			ma = (int)(-((int64_t)(int16_t)i * (subtype == 3 ? 152588 : 305176)) / 1000000);
		}
		external = (usb & 0x10) != 0;
		qg_input_limit();
		charging = external && (path & 0x11) == 0x11 && !(path & 0x40) && (charger & 7) >= 1 && (charger & 7) <= 4 &&
		    !(error & 2) && !(jeita & 0x0c);
		full_looks = external && (charger & 7) == 5 && !(error & 2) ? full_looks + 1 : 0;
		full = full_looks >= 3;

		/* the cell's resistance, learnt from steps of the load */
		if (amps && before_mv != 0) {
			const int di = ma - before_ma, dv = mv - before_mv;

			if ((di >= 300 || di <= -300) && dv != 0 && (di > 0) == (dv > 0)) {
				const int r = dv * 1000 / di;

				if (r >= 50 && r <= 500) {
					resistance += (r - resistance) / 8;
				}
			}
		}
		before_mv = amps ? mv : 0;
		before_ma = ma;
		ocv = mv - ma * resistance / 1000;
		curve = qg_curve(ocv);

		now = mach_absolute_time();
		still = v == last_v && i == last_i ? still + 1 : 0;
		last_v = v;
		last_i = i;
		live = amps && which < 3 && still < 30;
		if (charge < 0) {
			int android = qg_androids(&temperature);

			from_android = android >= 0;
			charge = QG_CAPACITY_UAH * (from_android ? android * 100 : curve) / 10000;
			printf("battery: PM7250B: %d mV at %d mA (registers %#x), %d mV open: %d.%02d%% by the curve; starting from %s\n", mv, ma,
			    volts_at[which], ocv, curve / 100, curve % 100, from_android ? "Android's" : "that");
		} else {
			const int64_t off = QG_CAPACITY_UAH * curve / 10000 - charge;
			bool settling;

			absolutetime_to_nanoseconds(now - then, &ns);
			if (live && ns <= 30 * NSEC_PER_SEC) {
				charge += (int64_t)ma * (int64_t)(ns / NSEC_PER_MSEC) / 3600;
			}
			absolutetime_to_nanoseconds(now - began, &ns);
			settling = !from_android && ns < 300 * NSEC_PER_SEC;
			light = live && ma > -150 && ma < 150 ? light + 1 : 0;
			if (!live) {
				charge += off / 30;             /* (no gauge at work: the curve is all there is) */
			} else if (settling && ma > -400 && ma < 400) {
				charge += off / 15;
			} else if (light >= 60 && (off > QG_CAPACITY_UAH * 3 / 100 || off < -QG_CAPACITY_UAH * 3 / 100)) {
				charge += off / 900;
			}
			if (!external && mv < 3450 && charge > QG_CAPACITY_UAH * 3 / 100) {
				charge -= (charge - QG_CAPACITY_UAH * 3 / 100) / 10;
			}
		}
		then = now;
		charge = full ? QG_CAPACITY_UAH : charge < 0 ? 0 : charge > QG_CAPACITY_UAH ? QG_CAPACITY_UAH : charge;
		target = (int)((charge * 100 + QG_CAPACITY_UAH / 2) / QG_CAPACITY_UAH);
		target = target >= 100 && !full ? 99 : target == 0 && mv > 3500 ? 1 : target;
		if (shown < 0 || full) {
			shown = target;
		} else if (target != shown) {
			/* (a point a look the way the current goes; against it only when it is clearly off, a point a minute) */
			const bool with = !live || (target > shown) == (ma > 0);
			const int gap = target > shown ? target - shown : shown - target;

			if (with || (gap >= 2 && look % 30 == 0)) {
				shown += target > shown ? 1 : -1;
			}
		}

		memset(&state, 0, sizeof(state));
		state.percent_hundredths = (battery_shown_override <= 100 ? (int)battery_shown_override : shown) * 100;
		state.voltage_uv = mv * 1000;
		state.current_ua = ma * 1000;
		state.temperature_hundredths = temperature > -400 && temperature < 1000 ? temperature * 10 : 2500;
		state.present = 1;
		state.external = external;
		state.status = !external ? 2 : full ? 4 : charging ? 1 : 3;
		state.charge_uah = (int32_t)charge;
		state.full_uah = (int32_t)QG_CAPACITY_UAH;
		state.design_uah = 5000 * 1000;
		state.usb_type = external ? 1 : 0;
		darwin_battery_report(&state);
		if (look % 60 == 0) {
			printf("battery: %d%% (%lld uAh), %d mV, %d mA, %d mOhm; port %#x path %#x charger %#x error %#x: %s\n", shown,
			    (long long)charge, mv, ma, resistance, usb, path, charger, error,
			    full ? "full" : charging ? "charging" : external ? "on a charger, not charging" : "on the battery");
		}
	}
}

/* true: this board's battery is that one (started, or left off by the boot-arg) */
static bool
qg_init(void)
{
	const struct darwin_board *board = darwin_board();
	uint32_t enabled = 0;
	thread_t thread;

	if (board == NULL || strcmp(board->soc, "sm6225") != 0) {
		return false;
	}
	PE_parse_boot_argn("battery", &enabled, sizeof(enabled));
	PE_parse_boot_argn("battery_shown", &battery_shown_override, sizeof(battery_shown_override));
	if (enabled == 0) {
		return true;
	}
	if (!darwin_spmi_map(&qg_arb)) {
		printf("battery: no PMIC arbiter this driver knows\n");
		return true;
	}
	if (kernel_thread_start(qg_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	return true;
}

void
darwin_battery_init(void)
{
	uint32_t enabled = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	if (qg_init()) return;
	if (!darwin_board_has(DARWIN_HAS_BATTERY_UEFI)) return;
	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;
	PE_parse_boot_argn("battery_shown", &battery_shown_override, sizeof(battery_shown_override));
	/* battery_shared_pa=ADDRESS: the page the loader shares the charger's state in (the loader gives it) */
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		printf("battery: xnuloader did not provide battery_shared_pa\n");
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every 5 seconds\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
