/*
 * The panel's light, for any device: one driver; what differs between devices is the board's data
 * (board/board.h, from pexpert/boards/NAME/board.dts), and the arithmetic is bsd/dev/board/video/backlight_core.h
 * (tested on the host: tests/backlight_test.c, and the driver itself: tests/backlight_driver_test.c).
 *
 * What Darwin sees: the sysctls hw.backlight.* (any user may write the first four; the injected library
 * userland/components/brightness/inject_brightness.c is who does, for the slider of Control Center and Settings and
 * for the switch of automatic brightness):
 *
 *   level      0 to 1000: the slider (Darwin's DisplayBrightness times 1000). Written while the brightness
 *              is automatic, it moves the automatic curve by the difference, as on an iPhone
 *   auto       0 or 1: automatic brightness (Darwin's DisplayBrightnessAuto)
 *   power      the display: 1 on, 0 off (the panel dark), 2 dimmed (at most level 150); written by
 *              userland/components/brightness/inject_backlight.c from Darwin's display modes (the side button, the idle timer)
 *   lux        the ambient light in thousandths of a lux. Written: a reading of the "virtual" sensor
 *              (QEMU, tests, or user space with a sensor of its own); read: the light in use
 *   cap        the most it may show while the phone is hot (bsd/dev/board/power/thermal.c), 1000 otherwise
 *   shown      what is on the panel now, 0 to 1000 (it moves towards the level, see bl_step())
 *   raw        the last number the panel was given (backend dcs)
 *   offset     the user's move of the automatic curve
 *   backend    "dcs", "soft" or "none"; als: where the light readings come from
 *
 * A driver of a real light sensor reports with darwin_als_report(millilux, name).
 *
 * The backends:
 *
 *   dcs    MIPI DCS set_display_brightness (0x51) to a DSI panel, through a Qualcomm DSI controller
 *          (2.2 or later: SM7325, SM7350, SM8x50 ...) in its command FIFO -- the controller's "test
 *          pattern" store, which Linux's display driver uses where it may not use memory. The
 *          controller is the one the firmware set the panel going with; nothing of its setup is
 *          changed, only a command added. Every read and write is behind the same checks of clocks as
 *          the display scan (bsd/dev/board/video/display_scan.c): the display block's power switch and the bus
 *          clock of its registers. A command that could not be sent is tried again a moment later;
 *          three in a row the controller does not report sent within 20 ms stop this backend for the
 *          run (but for one last try at the run's end, to leave the panel lit for the loader).
 *   soft   no panel to tell: the display driver (MiniIOMobileFramebuffer.cpp) darkens every pixel on
 *          its way to the panel, from a copy in memory, so a new level is shown at once even when no
 *          new frame comes. Works anywhere (QEMU); costs a copy of each frame.
 *   none   nothing (the default where nothing is known and backlight=0).
 *   host   the GSI: the panel is Android's, lit by the launcher (osfmk/gsi/gsi_console.c's gsi_display_backlight(): the
 *          level through the curve, as a share of the panel's range, to SurfaceFlinger or the backlight's sysfs). The
 *          backend wherever the launcher shows the display on a panel, without backlight=N; backlight=0 turns it off.
 *
 * Boot-args (each overrides the profile of the board, so another device can be tried without a new
 * kernel):
 *
 *   backlight=0        off (default): nothing touched, no sysctls answer anything but "none"
 *   backlight=1        the profile's backend, read only: the DSI controller's version and state logged
 *   backlight=2        the profile's backend in use
 *   bl_backend=dcs|soft|none
 *   bl_dsi=ADDRESS     the DSI controller's registers (physical)
 *   bl_min= bl_max=    the panel's numbers for the lowest and the highest brightness
 *   bl_bytes=1|2       how many bytes the panel's 0x51 takes; bl_le=1: least significant first
 *   bl_level=N         the level at boot (default 600)
 *   bl_auto=1          automatic brightness from the start
 *   bl_floor=N         backend soft: what is kept of a pixel at level 0, of 256 (default 24)
 *
 * Adding a device: backlight { } in its pexpert/boards/NAME/board.dts -- the panel's
 * qcom,mdss-dsi-bl-min-level / -max-level, qcom,mdss-dsi-bl-inverted-dbv (MSB first), the panel's mode --
 * and in its SoC's file the DSI controller (mdss_dsi0 "dsi_ctrl") and the display clock controller's
 * offsets (Linux dispcc-*.c). `tools/boards.py new --dts` reads most of it from the device tree. Until
 * then the boot-args above do the same (the loader adds them from the phone's own device tree: the panel in use's
 * qcom,mdss-dsi-bl-* and the first DSI controller), and a board not described at all, or one whose SoC's display
 * clocks are not, gets backend soft.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/display.h>
#include <sys/board/drivers.h>

#include "kernel.h"
#include <sys/proc.h>
#include "backlight_core.h"
#include "board.h"
#include "log.h"

#define say darwin_say

/* ---- what differs between devices ----------------------------------------------------------------- */

enum bl_backend { BL_NONE, BL_DCS, BL_SOFT, BL_HOST };
static const char *const bl_backend_names[] = { "none", "dcs", "soft", "host" };
#if DARWIN_GSI
extern bool gsi_display_backlight_ok(void);             /* osfmk/gsi/gsi_console.c */
extern void gsi_display_backlight(uint32_t permille);
#define BL_HOST_MIN     10      /* level 0's share of the panel's range, of 1000: dim, not dark */
#endif

/*
 * What is used: the board's values (board/board.h: pexpert/boards/NAME/board.dts backlight { }, and its SoC's
 * clocks { } and display { }) with the boot-args over them.
 */
struct bl_profile {
	const char *board;              /* /chosen darwin-board */
	enum bl_backend backend;
	/* backend dcs */
	uint32_t dsi;                   /* the DSI controller's registers (dt: mdss_dsi0 "dsi_ctrl") */
	uint32_t raw_min, raw_max;      /* the panel's numbers: qcom,mdss-dsi-bl-min-level, -max-level (without HBM) */
	uint32_t raw_restore;           /* what the panel is left at for the loader (qcom,mdss-brightness-init-level) */
	uint8_t bytes;                  /* 0x51 takes 1 or 2 bytes */
	bool little_endian;             /* (2 bytes) least significant first: no qcom,mdss-dsi-bl-inverted-dbv */
	bool video_mode;                /* a video-mode panel: commands go between frames */
	/* the clocks the DSI controller's registers need (the same chain as the display scan) */
	uint32_t gcc, gcc_disp_ahb_cbcr;
	uint32_t dispcc, dispcc_core_gdscr, dispcc_ahb_cbcr;
};

/* the profile in use: the board's, with the boot-args over it */
static struct bl_profile profile;
static uint32_t mode;                   /* backlight=: 0 off, 1 look only, 2 in use */
static bool chosen;
/* (the display driver asks, from its own thread, while the drivers are started: the second to ask waits for the first's answer) */
extern boolean_t preemption_enabled(void);
static LCK_GRP_DECLARE(bl_lock_group, "backlight");
static LCK_MTX_DECLARE(bl_choose_lock, &bl_lock_group);

static void
bl_choose(void)
{
	const struct darwin_board *board = darwin_board();
	char backend[8];
	uint32_t value;

	lck_mtx_lock(&bl_choose_lock);
	if (chosen) {
		lck_mtx_unlock(&bl_choose_lock);
		return;
	}
	bzero(&profile, sizeof(profile));
	if (board == NULL) {
		profile.backend = BL_SOFT;      /* a board the table has not got: only what is safe anywhere */
		profile.board = "unknown";
	} else {
		profile.board = board->name;
		profile.backend = board->backlight.type == DARWIN_BACKLIGHT_DCS ? BL_DCS :
		    board->backlight.type == DARWIN_BACKLIGHT_SOFT ? BL_SOFT : BL_NONE;
		profile.dsi = board->backlight.dsi;
		profile.raw_min = board->backlight.raw_min;
		profile.raw_max = board->backlight.raw_max;
		profile.raw_restore = board->backlight.raw_restore;
		profile.bytes = board->backlight.bytes;
		profile.little_endian = board->backlight.lsb_first != 0;
		profile.video_mode = board->backlight.video_mode != 0;
		profile.gcc = board->clocks.gcc;
		profile.gcc_disp_ahb_cbcr = board->clocks.gcc_disp_ahb_cbcr;
		profile.dispcc = board->clocks.dispcc;
		profile.dispcc_core_gdscr = board->clocks.dispcc_mdss_gdscr;
		profile.dispcc_ahb_cbcr = board->clocks.dispcc_mdss_ahb_cbcr;
	}
	if (!PE_parse_boot_argn("backlight", &mode, sizeof(mode))) {
		mode = 0;
#if DARWIN_GSI
		/* (gsi: the launcher's panel, lit by the launcher, wherever it has one) */
		if (gsi_display_backlight_ok()) {
			profile.backend = BL_HOST;
			profile.board = "Android's panel";
			mode = 2;
		}
#endif
	}
	mode = mode > 2 ? 2 : mode;
	if (PE_parse_boot_argn("bl_backend", backend, sizeof(backend))) {
		profile.backend = strcmp(backend, "dcs") == 0 ? BL_DCS : strcmp(backend, "soft") == 0 ? BL_SOFT :
		    strcmp(backend, "host") == 0 ? BL_HOST : BL_NONE;
	}
	if (PE_parse_boot_argn("bl_dsi", &value, sizeof(value))) {
		profile.dsi = value;
	}
	if (PE_parse_boot_argn("bl_min", &value, sizeof(value))) {
		profile.raw_min = value;
	}
	if (PE_parse_boot_argn("bl_max", &value, sizeof(value))) {
		profile.raw_max = value;
	}
	if (PE_parse_boot_argn("bl_bytes", &value, sizeof(value))) {
		profile.bytes = (uint8_t)value;
	}
	if (PE_parse_boot_argn("bl_le", &value, sizeof(value))) {
		profile.little_endian = value != 0;
	}
	if (mode == 0) {
		profile.backend = BL_NONE;
	}
	/*
	 * A lowest number of 0 would make the slider's lowest a black panel (Darwin's lowest brightness is dim,
	 * not dark: dark is the display off); one byte holds no more than 255.
	 */
	if (profile.backend == BL_DCS && (profile.dsi == 0 || profile.dispcc == 0 || profile.gcc == 0 ||
	    profile.raw_min == 0 || profile.raw_max <= profile.raw_min || (profile.bytes != 1 && profile.bytes != 2) ||
	    (profile.bytes == 1 && profile.raw_max > 0xff))) {
		/*
		 * Not the panel itself, then, but the picture: darkened on its way to the panel (backend soft), which any
		 * phone can do. Where this SoC's display clocks are not described, or the panel's numbers are not known.
		 */
		say("backlight: %s: no complete DCS profile (DSI %#x, display clocks %#x, %u to %u, %u bytes): the picture is "
		    "darkened instead (backend soft)\n", profile.board, profile.dsi, profile.dispcc, profile.raw_min, profile.raw_max,
		    profile.bytes);
		profile.backend = mode == 2 ? BL_SOFT : BL_NONE;
	}
	chosen = true;                  /* (last: whoever finds it set finds the profile filled) */
	lck_mtx_unlock(&bl_choose_lock);
}

/* ---- state ------------------------------------------------------------------------------------- */

static volatile uint32_t user_level = 600;      /* the slider */
static volatile uint32_t automatic;             /* automatic brightness */
static volatile uint32_t power = 1;             /* the display: 0 off, 1 on, 2 dimmed (hw.backlight.power) */
static volatile uint32_t thermal_cap = BL_LEVEL_MAX;    /* the most the panel may show while the phone is hot */
static volatile int32_t auto_offset;            /* the user's move of the curve */
static volatile uint32_t ambient_mlx = 300000;  /* the light around, thousandths of a lux (an office until told) */
static const char *ambient_source = "virtual";
static volatile uint32_t shown_level;           /* on the panel now, 0 to 1000 */
static volatile uint32_t shown_raw;
static volatile uint32_t soft_dim = 256;        /* backend soft: what the display driver keeps of a pixel */
static uint32_t soft_floor = 24;
static bool broken;                             /* backend dcs: something went wrong, nothing more is written */
static uint32_t unsent;                         /* backend dcs: commands not sent in time, one after another */
static bool error_said;                         /* backend dcs: the controller's error said, for the commands since */
static int poke;                                /* the thread's wait channel */
static void (*soft_redraw)(void);

static volatile uint32_t pokes;                 /* how many times it was poked: what a turn of the thread read may be older */

static void
bl_poke(void)
{
	pokes++;
	thread_wakeup(&poke);
}

/* ---- backend dcs: a Qualcomm DSI controller (dsi_ctrl_reg.h, dsi_ctrl_hw_cmn.c of Linux's SDE driver) --- */

#define DSI_HW_VERSION                  0x000
#define DSI_CTRL                        0x004
#define   DSI_CTRL_ENABLE               (1u << 0)
#define   DSI_CTRL_VIDEO_MODE           (1u << 1)
#define   DSI_CTRL_CMD_MODE             (1u << 2)
#define DSI_STATUS                      0x008
#define   DSI_STATUS_CMD_MDP_BUSY       (1u << 2)
#define DSI_COMMAND_MODE_DMA_CTRL       0x03c
#define   DMA_CTRL_EMBEDDED             (1u << 28)
#define   DMA_CTRL_LOW_POWER            (1u << 26)
#define   DMA_CTRL_BROADCAST            (3u << 30)
#define DSI_DMA_CMD_LENGTH              0x04c
#define DSI_CMD_MODE_DMA_SW_TRIGGER     0x090
#define DSI_INT_CTRL                    0x110
#define   INT_CMD_DMA_DONE              (1u << 0)
#define   INT_VIDEO_DONE                (1u << 16)
#define   INT_ERROR                     (1u << 24)
/* the status bits of INT_CTRL (written 1: cleared); the others enable interrupts and are kept as they are */
#define   INT_STATUS_BITS               (0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | \
	                                 0x1000000u | 0x10000000u | 0x40000000u)
#define DSI_TEST_PATTERN_GEN_CTRL       0x15c
#define   TPG_CMD_DMA_FIFO              ((1u << 1) | (1u << 2) | (3u << 16))   /* TPG on, its DMA FIFO, our pattern */
#define DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL 0x17c
#define DSI_TPG_DMA_FIFO_RESET          0x1ec
#define DSI_SIZE                        0x400

#define CBCR_ENABLE                     (1u << 0)
#define CBCR_OFF                        (1u << 31)
#define GDSC_POWER_ON                   (1u << 31)

static vm_offset_t dsi, gcc, dispcc;

/* (each write has reached the controller before the next line runs: a command follows its payload) */
#define DARWIN_MMIO_SYNC
#include "mmio.h"
#include "time.h"

/*
 * May the DSI controller's registers be touched now? The display block powered, the bus clock of its
 * registers running. With MAY_ENABLE (level 2, and every command) a clock the firmware left off is
 * turned on, as the display scan does (the same two writes, and only those), and GCC's put back as it
 * was found when the display block turns out to be powered down after all. Without it (level 1, which
 * only looks) nothing is written: a clock that is off is an answer, and no register behind it is read.
 * Every command looks again: whoever else might take the clock away.
 */
static bool
dsi_reachable(bool may_enable)
{
	uint32_t clock, found;

	if (gcc == 0 || dispcc == 0 || dsi == 0) {
		return false;
	}
	found = rd(gcc + profile.gcc_disp_ahb_cbcr);
	if (!(found & CBCR_ENABLE)) {
		if (!may_enable) {
			return false;
		}
		wr(gcc + profile.gcc_disp_ahb_cbcr, found | CBCR_ENABLE);
		delay(10000);
		if (!(rd(gcc + profile.gcc_disp_ahb_cbcr) & CBCR_ENABLE)) {
			wr(gcc + profile.gcc_disp_ahb_cbcr, found);
			return false;
		}
	}
	/* (read through the clock just made sure of: the display clock controller's registers need it) */
	if (!(rd(dispcc + profile.dispcc_core_gdscr) & GDSC_POWER_ON)) {
		if (!(found & CBCR_ENABLE)) {
			wr(gcc + profile.gcc_disp_ahb_cbcr, found);
		}
		return false;
	}
	clock = rd(dispcc + profile.dispcc_ahb_cbcr);
	if (clock & CBCR_OFF) {
		if (!may_enable) {
			return false;
		}
		wr(dispcc + profile.dispcc_ahb_cbcr, clock | CBCR_ENABLE);
		delay(10000);
		if (rd(dispcc + profile.dispcc_ahb_cbcr) & CBCR_OFF) {
			/* (both back as found: this one while GCC's still lets its register be written) */
			wr(dispcc + profile.dispcc_ahb_cbcr, clock);
			if (!(found & CBCR_ENABLE)) {
				wr(gcc + profile.gcc_disp_ahb_cbcr, found);
			}
			return false;
		}
	}
	return true;
}

static bool
dcs_start(void)
{
	uint32_t revision, control;

	gcc = ml_io_map(profile.gcc, 0x80000);
	dispcc = ml_io_map(profile.dispcc, 0x4000);
	dsi = ml_io_map(profile.dsi, DSI_SIZE);
	if (!dsi_reachable(mode >= 2)) {
		say("backlight: dcs: the display block is off or its registers have no clock%s: nothing done\n",
		    mode >= 2 ? "" : " (backlight=1 turns none on)");
		return false;
	}
	revision = rd(dsi + DSI_HW_VERSION);
	control = rd(dsi + DSI_CTRL);
	say("backlight: dcs: DSI controller at %#x: version %u.%u (%#x), ctrl %#x (%s%s%s), status %#x, dma ctrl %#x, int %#x\n",
	    profile.dsi, revision >> 28, revision >> 16 & 0xfff, revision, control, control & DSI_CTRL_ENABLE ? "on" : "OFF",
	    control & DSI_CTRL_VIDEO_MODE ? ", video" : "", control & DSI_CTRL_CMD_MODE ? ", command" : "", rd(dsi + DSI_STATUS),
	    rd(dsi + DSI_COMMAND_MODE_DMA_CTRL), rd(dsi + DSI_INT_CTRL));
	if (revision >> 28 != 2 || (revision >> 16 & 0xfff) < 2) {
		say("backlight: dcs: not a DSI controller of 2.2 or later (no command FIFO): nothing done\n");
		return false;
	}
	if (!(control & DSI_CTRL_ENABLE)) {
		say("backlight: dcs: the controller is off (the firmware did not leave the panel lit through it): nothing done\n");
		return false;
	}
	if (((control & DSI_CTRL_VIDEO_MODE) != 0) != profile.video_mode) {
		say("backlight: dcs: the controller runs a %s-mode panel, the profile says %s mode: going by the controller\n",
		    control & DSI_CTRL_VIDEO_MODE ? "video" : "command", profile.video_mode ? "video" : "command");
		profile.video_mode = (control & DSI_CTRL_VIDEO_MODE) != 0;
	}
	return true;
}

/* commands not sent in time, one after another, that stop the backend for the run */
#define DCS_UNSENT_MAX                  3

/*
 * Wait until `bit` of INT_CTRL is set, for `us` microseconds of looking. Looks are counted, not the clock read: a thread
 * that lost its core for that long after one look would give up on a controller that had long been done.
 */
static bool
int_wait(uint32_t bit, uint32_t us)
{
	for (uint32_t looks = us / 20 + 1; looks != 0; looks--) {
		if (rd(dsi + DSI_INT_CTRL) & bit) {
			return true;
		}
		delay(20);
	}
	return false;
}

static void
int_clear(uint32_t bits)
{
	wr(dsi + DSI_INT_CTRL, (rd(dsi + DSI_INT_CTRL) & ~INT_STATUS_BITS) | bits);
}

/*
 * The DMA control and command mode as the firmware left them, taken once: a send cut off half way (the other cores stopped
 * at the run's end while this one was in dcs_send()) leaves them changed, and the next send -- the run's end's own -- is not
 * to take that for what was found and put it back so.
 */
static bool found_known, found_cmd_mode;
static uint32_t found_dma_control;

/* WORDS (N of them, LENGTH bytes of commands) to the panel; RAW: the brightness they set, for what is said. dcs_lock held. */
static bool
dcs_send_words(const uint32_t *words, unsigned n, uint32_t length, uint32_t raw)
{
	uint32_t control, dma_control;
	bool sent, error;

	/* (`broken' is the caller's to look at: the run's end tries once more even so) */
	if (n == 0 || !dsi_reachable(true)) {
		return false;
	}
	control = rd(dsi + DSI_CTRL);
	if (!(control & DSI_CTRL_ENABLE)) {
		say("backlight: dcs: the controller has been switched off: no more commands this run\n");
		broken = true;
		return false;
	}
	if (profile.video_mode) {
		/* between two frames: the end of one, then the command in the blanking after it */
		int_clear(INT_VIDEO_DONE);
		(void)int_wait(INT_VIDEO_DONE, 40000);
	} else {
		/* not while a frame is on its way to a command-mode panel (about half of every frame): 20 ms of looking, not
		 * 20 ms by the clock, after which a thread that had lost its core sent the command into the frame */
		for (unsigned looks = 400; looks != 0 && (rd(dsi + DSI_STATUS) & DSI_STATUS_CMD_MDP_BUSY); looks--) {
			delay(50);
		}
	}
	if (!found_known) {
		found_dma_control = rd(dsi + DSI_COMMAND_MODE_DMA_CTRL);
		found_cmd_mode = (control & DSI_CTRL_CMD_MODE) != 0;
		found_known = true;
	}
	if (!found_cmd_mode) {
		wr(dsi + DSI_CTRL, control | DSI_CTRL_CMD_MODE);       /* (Linux's driver does the same for a video panel) */
	}
	/*
	 * The error bit too: it stays set until it is cleared, and one the firmware left (or a command of
	 * long ago) would otherwise be taken for this command's.
	 */
	int_clear(INT_CMD_DMA_DONE | INT_ERROR);
	/* (an empty FIFO to begin with: a send cut off half way may have left words of its own in it) */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, 0);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 1);
	delay(1);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 0);
	/* the command into the FIFO, then the length, embedded mode, high speed, this controller alone, and go */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, TPG_CMD_DMA_FIFO);
	for (unsigned i = 0; i < n; i++) {
		wr(dsi + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, words[i]);
	}
	dma_control = found_dma_control;
	wr(dsi + DSI_COMMAND_MODE_DMA_CTRL, (dma_control & ~(DMA_CTRL_BROADCAST | DMA_CTRL_LOW_POWER)) | DMA_CTRL_EMBEDDED);
	wr(dsi + DSI_DMA_CMD_LENGTH, length);
	wr(dsi + DSI_CMD_MODE_DMA_SW_TRIGGER, 1);
	sent = int_wait(INT_CMD_DMA_DONE, 20000);
	/* the FIFO emptied and the pattern generator off, as after every command of Linux's */
	wr(dsi + DSI_TEST_PATTERN_GEN_CTRL, 0);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 1);
	delay(1);
	wr(dsi + DSI_TPG_DMA_FIFO_RESET, 0);
	wr(dsi + DSI_COMMAND_MODE_DMA_CTRL, dma_control);
	if (!found_cmd_mode) {
		wr(dsi + DSI_CTRL, rd(dsi + DSI_CTRL) & ~DSI_CTRL_CMD_MODE);
	}
	int_clear(INT_CMD_DMA_DONE);
	if (!sent) {
		/* (one may be lost to a moment's trouble; more in a row and the controller is not listening) */
		broken = broken || ++unsent >= DCS_UNSENT_MAX;
		say("backlight: dcs: brightness %u NOT SENT in 20 ms (int %#x, status %#x)%s\n", raw, rd(dsi + DSI_INT_CTRL),
		    rd(dsi + DSI_STATUS), broken ? ": no more commands this run" : "");
		return false;
	}
	unsent = 0;
	/* said once, not again for every command after it while the controller keeps saying it */
	error = (rd(dsi + DSI_INT_CTRL) & INT_ERROR) != 0;
	if (error && !error_said) {
		say("backlight: dcs: the controller reports an error after brightness %u (int %#x)\n", raw, rd(dsi + DSI_INT_CTRL));
	}
	error_said = error;
	return true;
}

static LCK_MTX_DECLARE(dcs_lock, &bl_lock_group);      /* one command at a time: the light's and the fingerprint reader's */

static bool
dcs_send(uint32_t raw)
{
	uint32_t words[4], length = 0;
	const unsigned n = bl_dcs_brightness_words(raw, profile.bytes, profile.little_endian, 0, words, &length);
	/* (at the run's end the other cores are stopped, perhaps with the lock held) */
	const bool locks = preemption_enabled();
	bool sent;

	if (locks) {
		lck_mtx_lock(&dcs_lock);
	}
	sent = dcs_send_words(words, n, length, raw);
	if (locks) {
		lck_mtx_unlock(&dcs_lock);
	}
	return sent;
}

/*
 * A panel's command sequence as Qualcomm's device trees write them -- for each: type, last, channel, flags, wait, length (two
 * bytes, the high one first), payload -- sent in batches the FIFO holds, each batch between two frames: the light under the finger
 * for the fingerprint reader (iokit/Kernel/arm/SweetQsee.cpp). 0; -1 no such panel here; -2 the display off; -3 not all sent.
 */
/*
 * 64 bytes: the most Linux's driver puts in this FIFO (DSI_CTRL_MAX_CMD_FIFO_STORE_SIZE, its 4 bytes of header in it). With 128
 * it overflowed: the panel got half a sequence and the controller took no command after it (2026-12-28).
 */
#define DSI_BATCH_WORDS         15u
int
darwin_dsi_sequence(const uint8_t *seq, uint32_t length)
{
	uint32_t words[DSI_BATCH_WORDS + 2], at = 0, last = 0;
	unsigned n = 0;
	int result = 0;

	const bool locks = preemption_enabled();        /* (as in dcs_send()) */

	if (profile.backend != BL_DCS) {
		return -1;
	}
	if (locks) {
		lck_mtx_lock(&dcs_lock);
	}
	while (result == 0 && (at < length || n != 0)) {
		uint32_t size = 0, need = 0;

		if (at < length) {
			if (length - at < 7 || (size = (uint32_t)seq[at + 5] << 8 | seq[at + 6]) == 0 || size > length - at - 7) {
				result = -3;
				break;
			}
			need = 1 + (size + 3) / 4;
			if (need > DSI_BATCH_WORDS) {
				result = -3;
				break;
			}
		}
		if (n != 0 && (at >= length || n + need > DSI_BATCH_WORDS)) {
			const uint32_t bytes = n * 4;

			words[last] |= (uint32_t)DSI_CMD_LAST << 24;
			if (n & 1) {
				words[n++] = 0;
			}
			result = dcs_send_words(words, n, bytes, 0) ? 0 : -3;
			n = 0;
			continue;
		}
		last = n;
		words[n++] = size | (uint32_t)DSI_DT_DCS_LONG_WRITE << 16 | (uint32_t)DSI_CMD_LONG << 24;
		for (uint32_t i = 0; i < size; i += 4, n++) {
			words[n] = 0xffffffffu;
			memcpy(&words[n], seq + at + 7 + i, MIN(4u, size - i));
		}
		at += 7 + size;
	}
	if (locks) {
		lck_mtx_unlock(&dcs_lock);
	}
	return result;
}

/*
 * The panel's own spot under the finger (local HBM: a disc of 1000 nits it draws itself over the fingerprint reader, the rest of
 * the picture as it was). The sequences are the panel's and come from the reader's driver, once. Whoever lights it, it does not
 * stay lit: bl_thread() puts it out after SPOT_MS, when the display goes off, and again every tick for as long as the panel could
 * not be told; darwin_backlight_quiesce() at the run's end.
 */
#define SPOT_MS                 4000
static const uint8_t *spot_seq_on, *spot_seq_off;
static uint32_t spot_on_length, spot_off_length;
static volatile bool spot_lit;
static volatile uint64_t spot_until;
static uint32_t spot_failed;                    /* times it could not be lit, one after another: 2 and it is not used */
static LCK_MTX_DECLARE(spot_lock, &bl_lock_group);

void
darwin_panel_spot_set(const uint8_t *on, uint32_t on_length, const uint8_t *off, uint32_t off_length)
{
	spot_on_length = on_length;
	spot_off_length = off_length;
	spot_seq_off = off;
	spot_seq_on = on;
}

/* put out; true when the panel was told */
static bool
spot_out(unsigned tries)
{
	const bool was_broken = broken;

	while (tries-- != 0) {
		if (darwin_dsi_sequence(spot_seq_off, spot_off_length) == 0) {
			spot_lit = false;
			broken = was_broken;            /* (it listens after all) */
			return true;
		}
	}
	return false;
}

/* 0 done; -1 the panel has no spot of its own or it cannot be used; -2 the display is off; -3 not all sent (and put out again) */
int
darwin_panel_spot(bool on)
{
	uint64_t length;
	int result = 0;

	if (profile.backend != BL_DCS || spot_seq_on == NULL || (on && (broken || spot_failed >= 2))) {
		return -1;
	}
	if (on && power != 1) {
		return -2;
	}
	lck_mtx_lock(&spot_lock);
	if (on) {
		nanoseconds_to_absolutetime(SPOT_MS * NSEC_PER_MSEC, &length);
		spot_until = mach_absolute_time() + length;
		spot_lit = true;                        /* (before: half sent is lit too) */
		result = darwin_dsi_sequence(spot_seq_on, spot_on_length);
		if (result != 0) {
			spot_failed++;
			(void)spot_out(5);
			say("backlight: the panel's spot could not be lit (%u)\n", spot_failed);
			result = -3;
		} else {
			spot_failed = 0;
		}
	} else if (!spot_out(5)) {
		spot_until = 0;
		say("backlight: the panel's spot could not be put out: tried again every %u ms\n", 50);
		result = -3;
	}
	lck_mtx_unlock(&spot_lock);
	bl_poke();
	return result;
}

/* bl_thread(), every turn: true while the spot is to be looked after */
static bool
spot_watch(void)
{
	if (spot_lit && (power != 1 || mach_absolute_time() >= spot_until)) {
		lck_mtx_lock(&spot_lock);
		if (spot_lit && (power != 1 || mach_absolute_time() >= spot_until)) {
			(void)spot_out(1);
		}
		lck_mtx_unlock(&spot_lock);
	}
	return spot_lit;
}

/* ---- the light, followed ------------------------------------------------------------------------- */

/* the light at `level': false when the panel could not be told (then it is to be tried again) */
static bool
apply(uint32_t level)
{
	shown_level = level;
	switch (profile.backend) {
	case BL_DCS: {
		uint32_t raw = bl_level_to_raw(level, profile.raw_min, profile.raw_max);

		if (raw == shown_raw) {
			break;
		}
		if (broken || !dcs_send(raw)) {
			return false;
		}
		shown_raw = raw;
		break;
	}
	case BL_SOFT: {
		uint32_t dim = bl_level_to_dim(level, soft_floor);

		if (dim != soft_dim) {
			soft_dim = dim;
			if (soft_redraw != NULL) {
				soft_redraw();
			}
		}
		break;
	}
#if DARWIN_GSI
	case BL_HOST: {
		uint32_t share = bl_level_to_raw(level, BL_HOST_MIN, 1000);

		if (share != shown_raw) {
			gsi_display_backlight(share);
			shown_raw = share;
		}
		break;
	}
#endif
	default:
		break;
	}
	return true;
}

/*
 * The display off: the panel dark (a DSI panel at brightness 0: black, and back at once; the software light:
 * every pixel black). Not the panel's display-off command, which would need its power-on sequence again.
 * False, as apply()'s, when the panel could not be told.
 */
static bool
apply_dark(void)
{
	shown_level = 0;
	switch (profile.backend) {
	case BL_DCS:
		if (shown_raw == 0) {
			break;
		}
		if (broken || !dcs_send(0)) {
			return false;
		}
		shown_raw = 0;
		break;
	case BL_SOFT:
		if (soft_dim != 0) {
			soft_dim = 0;
			if (soft_redraw != NULL) {
				soft_redraw();
			}
		}
		break;
#if DARWIN_GSI
	case BL_HOST:
		if (shown_raw != 0) {
			gsi_display_backlight(0);
			shown_raw = 0;
		}
		break;
#endif
	default:
		break;
	}
	return true;
}

/* dimmed (the idle timer's first step, or Darwin's dimmed display mode): at most this */
#define BL_DIMMED_MAX   150

#define TICK_MS         50

static volatile uint64_t boost_until;   /* the light at its most until then (absolute time): the fingerprint reader's; 0 not */

static void
bl_thread(__unused void *argument, __unused wait_result_t result)
{
	uint32_t now = user_level << 10;        /* in 1024ths of a level */
	uint32_t reference_mlx = ambient_mlx, target = automatic ? bl_auto_target(ambient_mlx, auto_offset) : user_level;
	bool dark = false, boosted = false;
	uint32_t before = 0;
	bool behind = !apply(user_level);       /* the panel not told what `now' is: to be tried again */

	for (;;) {
		/*
		 * What the sysctls and the other drivers set, each read once a turn: one that changes in the
		 * middle of a turn is not seen as two different things in it (the change pokes the thread,
		 * and the next turn sees it).
		 */
		uint32_t seen = pokes, on = power, cap = thermal_cap, lux = ambient_mlx, goal, want;
		bool by_hand = automatic == 0;

		const bool spot = spot_watch();

		want = by_hand ? user_level : bl_auto_target(lux, auto_offset);
		if (on == 0) {
			/* dark once the panel was told; until then tried again every tick (no use once broken) */
			if (!dark) {
				dark = apply_dark();
			}
			behind = true;                  /* lit again at once, where it was, when it is switched on */
			if ((dark || broken) && !spot) {
				assert_wait(&poke, THREAD_UNINT);
			} else {
				assert_wait_timeout(&poke, THREAD_UNINT, TICK_MS, NSEC_PER_MSEC);
			}
			if (pokes != seen) {
				clear_wait(current_thread(), THREAD_AWAKENED);  /* (as at the loop's end: poked since `power' was read) */
				continue;
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		dark = false;

		if (by_hand) {
			target = want;
		} else if (bl_lux_moved(lux, reference_mlx) || (want > target ? want - target : target - want) > 20) {
			/* a real change of the light (not a flicker), or the user's own move of the curve */
			reference_mlx = lux;
			target = want;
		}
		goal = on == 2 && target > BL_DIMMED_MAX ? BL_DIMMED_MAX : target;
		goal = goal > cap ? cap : goal;
		if (boost_until != 0) {
			if (mach_absolute_time() < boost_until) {
				if (!boosted) {
					boosted = true;
					before = now;
				}
				goal = BL_LEVEL_MAX;
				now = goal << 10;
				behind = behind || shown_level != BL_LEVEL_MAX;
			} else {
				boost_until = 0;
			}
		}
		if (boosted && boost_until == 0) {
			boosted = false;                /* at once back where it was */
			now = before;
			behind = true;
		}
		if (now != goal << 10) {
			/* by hand: there in a fifth of a second; automatic: bl_step()'s pace */
			now = by_hand ? (now < goal << 10 ? now + ((goal << 10) - now + 3) / 4 :
			    now - (now - (goal << 10) + 3) / 4) : bl_step(now, goal << 10);
			behind = true;
		}
		if (behind) {
			behind = !apply((now + 512) >> 10);
		}
		/* asleep until poked only with nothing more to do: a send that failed is tried again at the next tick */
		if (now == goal << 10 && by_hand && boost_until == 0 && !spot && (!behind || broken)) {
			assert_wait(&poke, THREAD_UNINT);
		} else {
			assert_wait_timeout(&poke, THREAD_UNINT, TICK_MS, NSEC_PER_MSEC);
		}
		/*
		 * A poke that came after this turn read what it acted on and before the wait above was
		 * declared has woken nobody: without this look the thread would sleep on what it no longer
		 * knows to be true -- for good, where it waits without a time.
		 */
		if (pokes != seen) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- for other parts of the kernel -------------------------------------------------------------- */

/* the display driver: is the light made in software (then it keeps a copy of the frame to darken) */
bool
darwin_backlight_soft(void)
{
	bl_choose();
	return profile.backend == BL_SOFT;
}

/* ... how much of a pixel to keep (256: all), and whom to tell when that changes */
uint32_t
darwin_backlight_dim(void)
{
	return soft_dim;
}

void
darwin_backlight_set_redraw(void (*redraw)(void))
{
	soft_redraw = redraw;
}

/* the sensors (bsd/dev/board/sensors/ssc.c): whether the display is lit -- on or dimmed, not dark */
bool
darwin_backlight_lit(void)
{
	return power != 0;
}

/* the fingerprint reader: the light at its most while a finger is looked at, 3 seconds and no longer whatever becomes of the reader */
int
darwin_backlight_boost(bool on)
{
	uint64_t length;

	if (profile.backend == BL_NONE || broken || power == 0) {
		return -1;
	}
	nanoseconds_to_absolutetime(3 * NSEC_PER_SEC, &length);
	boost_until = on ? mach_absolute_time() + length : 0;
	bl_poke();
	return 0;
}

/* the thermal limiter (bsd/dev/board/power/thermal.c): the most the panel may show, 0 to 1000 */
void
darwin_backlight_set_cap(uint32_t level)
{
	level = level > BL_LEVEL_MAX ? BL_LEVEL_MAX : level;
	if (level != thermal_cap) {
		thermal_cap = level;
		bl_poke();
	}
}

/* a light sensor's reading */
void
darwin_als_report(uint32_t millilux, const char *source)
{
	ambient_mlx = millilux;
	ambient_source = source;
	if (automatic) {
		bl_poke();
	}
}

/* ---- sysctl hw.backlight ------------------------------------------------------------------------ */

SYSCTL_NODE(_hw, OID_AUTO, backlight, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the panel's light");

static int
sysctl_level SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	uint32_t value = *(volatile uint32_t *)arg1;
	int changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	if (arg1 == &user_level) {
		value = value > BL_LEVEL_MAX ? BL_LEVEL_MAX : value;
		if (value < 30 && user_level >= 30) {
			char who[32] = "?";

			proc_selfname(who, sizeof(who));
			printf("backlight: level %u, almost dark, asked for by %s[%d] (it was %u)\n", value, who, proc_selfpid(), user_level);
		}
		user_level = value;
		if (automatic) {
			/* by hand while automatic: the curve moves by the difference */
			auto_offset = (int32_t)value - (int32_t)bl_auto_level(ambient_mlx);
		}
	} else if (arg1 == &automatic) {
		value = value != 0;
		if (value != automatic) {
			auto_offset = 0;
		}
		automatic = value;
	} else if (arg1 == &power) {
		power = value > 2 ? 1 : value;
	} else if (arg1 == &ambient_mlx) {
		ambient_mlx = value;
		ambient_source = "virtual";
	}
	bl_poke();
	return 0;
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, level, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &user_level), 0, sysctl_level, "IU", "the slider, 0 to 1000");
SYSCTL_PROC(_hw_backlight, OID_AUTO, auto, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &automatic), 0, sysctl_level, "IU", "automatic brightness");
SYSCTL_PROC(_hw_backlight, OID_AUTO, power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &power), 0, sysctl_level, "IU", "the display: 0 off, 1 on, 2 dimmed");
SYSCTL_PROC(_hw_backlight, OID_AUTO, lux, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    __DEVOLATILE(void *, &ambient_mlx), 0, sysctl_level, "IU", "ambient light, thousandths of a lux");
SYSCTL_UINT(_hw_backlight, OID_AUTO, shown, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &shown_level), 0,
    "on the panel now, 0 to 1000");
SYSCTL_UINT(_hw_backlight, OID_AUTO, raw, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &shown_raw), 0,
    "the panel's number");
SYSCTL_UINT(_hw_backlight, OID_AUTO, cap, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &thermal_cap), 0,
    "the most the panel may show while the phone is hot");
SYSCTL_INT(_hw_backlight, OID_AUTO, offset, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &auto_offset), 0,
    "the user's move of the automatic curve");

/* spot: 0 the panel has none (or it failed), 1 it has, 2 lit. Written by root: 1 lights it, 0 puts it out (sent even when it is not lit) */
static int
sysctl_spot SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = profile.backend != BL_DCS || spot_seq_on == NULL || broken || spot_failed >= 2 ? 0 : spot_lit ? 2 : 1, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error == 0 && changed) {
		error = darwin_panel_spot(value != 0) == 0 ? 0 : EIO;
	}
	return error;
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, spot, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_spot, "I",
    "the panel's own light under the finger");

static int
sysctl_names SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const char *name = arg2 == 0 ? bl_backend_names[profile.backend] : ambient_source;

	return SYSCTL_OUT(req, name, strlen(name) + 1);
}

SYSCTL_PROC(_hw_backlight, OID_AUTO, backend, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_names, "A",
    "dcs, soft or none");
SYSCTL_PROC(_hw_backlight, OID_AUTO, als, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 1, sysctl_names, "A",
    "where the light readings come from");

/* ---- start and end ------------------------------------------------------------------------------- */

void
darwin_backlight_init(void)
{
	thread_t thread;
	uint32_t value;

	bl_choose();
	if (PE_parse_boot_argn("bl_level", &value, sizeof(value))) {
		user_level = value > BL_LEVEL_MAX ? BL_LEVEL_MAX : value;
	}
	if (PE_parse_boot_argn("bl_auto", &value, sizeof(value))) {
		automatic = value != 0;
	}
	if (PE_parse_boot_argn("bl_floor", &value, sizeof(value))) {
		soft_floor = value > 256 ? 256 : value;
	}
	say("backlight: board %s, backend %s%s, level %u%s\n", profile.board, bl_backend_names[profile.backend],
	    mode == 1 ? " (backlight=1: looking only)" : "", user_level, automatic ? ", automatic" : "");
	if (profile.backend == BL_DCS) {
		if (!dcs_start() || mode < 2) {
			profile.backend = BL_NONE;
			return;
		}
		say("backlight: dcs: the panel's brightness is ours: %u to %u, %u byte%s%s, %s mode\n", profile.raw_min,
		    profile.raw_max, profile.bytes, profile.bytes == 1 ? "" : "s", profile.bytes == 2 ?
		    (profile.little_endian ? " LSB first" : " MSB first") : "", profile.video_mode ? "video" : "command");
	}
	if (profile.backend == BL_NONE) {
		return;
	}
	if (kernel_thread_start(bl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "backlight");
		thread_deallocate(thread);
	}
}

/*
 * At the run's end (and on a panic's way out): the panel left lit for the loader and whatever comes next (also when it was dark).
 * Tried also when the backend stopped for the run: a dark panel is worse than one more command the controller may not
 * send, and a send has its own limits of time.
 */
void
darwin_backlight_quiesce(void)
{
	if (profile.backend != BL_DCS || profile.raw_restore == 0) {
		return;
	}
	if (spot_lit) {
		(void)spot_out(3);
	}
	if (dcs_send(profile.raw_restore)) {
		say("backlight: at the run's end: the panel back at %u\n", profile.raw_restore);
	}
}
