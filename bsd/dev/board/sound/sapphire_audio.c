/*
 * sm6225: the sound's last stretch on the Redmi Note 13. The audio DSP, the WCD937x and the two FS1815 amplifiers are driven by
 * iokit/Kernel/arm/TopazModem.cpp (boot-arg audio=2; 3: with beeps), as they were under iOS 16. Here is what that driver asks of the
 * rest of the kernel:
 *   the sink of /dev/darwin-audio (audio.c): a ring its thread empties 10 ms at a time, mixed to one channel;
 *   I2C on QUP0's engine 1, polled: the amplifiers (0x34, 0x35);
 *   /dev/darwin-mic: what the two microphones hear, summed, 48 kHz, for Darwin's audio server (as mic.c's on the phones that have it);
 *   kern.sweet_audio: requests for tests from a shell (op << 56 | target << 48 | address << 32 | value; op 1: beeps, value seconds).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/board/audio.h>
#include <pexpert/pexpert.h>

#pragma clang diagnostic ignored "-Wmissing-prototypes"
#pragma clang diagnostic ignored "-Wmissing-variable-declarations"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IOSleep(unsigned int milliseconds);

/* ---- the ring */

#define RING            16384u                  /* frames: 341 ms */
#define BELOW_UNSET     (20 * 8)                /* until Darwin has set a volume: 20 dB under the loudest */

static int16_t ring[RING];
static volatile uint32_t ring_head, ring_tail;  /* frames written and taken: counters that wrap */
volatile uint32_t sweet_audio_vol_below = BELOW_UNSET, sweet_audio_vol_muted, sweet_audio_vol_gen;
volatile uint64_t sweet_audio_frames_in, sweet_audio_frames_dropped;

/* audio.c's writer, with its lock held: must not wait */
static uint32_t
ring_put(const int16_t *frames, uint32_t count)
{
	uint32_t head = ring_head, room = RING - (head - ring_tail), n = count < room ? count : room;

	for (uint32_t i = 0; i < n; i++) {
		ring[(head + i) % RING] = (int16_t)(((int32_t)frames[2 * i] + frames[2 * i + 1]) / 2);
	}
	__asm__ volatile("dmb ish" ::: "memory");
	ring_head = head + n;
	sweet_audio_frames_in += n;
	sweet_audio_frames_dropped += count - n;
	return n;
}

static void
volume_look(void)
{
	uint32_t below, generation;
	bool muted;

	if (darwin_audio_volume(&below, &muted, &generation) && generation != sweet_audio_vol_gen) {
		sweet_audio_vol_below = below;
		sweet_audio_vol_muted = muted;
		sweet_audio_vol_gen = generation;
	}
}

uint32_t
sweet_audio_avail(void)
{
	return ring_head - ring_tail;
}

uint32_t
sweet_audio_take(int16_t *mono, uint32_t frames)
{
	uint32_t tail = ring_tail, n = ring_head - tail;

	volume_look();
	__asm__ volatile("dmb ish" ::: "memory");
	n = n < frames ? n : frames;
	for (uint32_t i = 0; i < n; i++) {
		mono[i] = ring[(tail + i) % RING];
	}
	__asm__ volatile("dmb ish" ::: "memory");
	ring_tail = tail + n;
	return n;
}

void
sweet_audio_flush(void)
{
	ring_tail = ring_head;
}

/* ---- the microphones: they listen only while /dev/darwin-mic is open */

#define MIC_RING        16384u                  /* frames: 341 ms */
#define MIC_KEEP        1920u                   /* 40 ms: how far behind the DSP (periods of 20 ms) the reader is kept */
#define MIC_MOST        4800u                   /* 100 ms waiting: the oldest is skipped */

static int16_t mic_ring[MIC_RING];
static uint64_t mic_written, mic_taken;
static bool mic_primed;
volatile uint32_t sweet_mic_want;

void sweet_mic_put(const int16_t *samples, uint32_t count);

void
sweet_mic_put(const int16_t *samples, uint32_t count)
{
	uint64_t at = mic_written;

	for (uint32_t i = 0; i < count; i++) {
		mic_ring[(at + i) % MIC_RING] = samples[i];
	}
	__atomic_store_n(&mic_written, at + count, __ATOMIC_RELEASE);
}

/* never waits: what has come, nothing until there are 40 ms (the audio server makes up the rest with silence) */
static int
mic_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint64_t written = __atomic_load_n(&mic_written, __ATOMIC_ACQUIRE), avail = written - mic_taken;
	uint64_t want = (uint64_t)uio_resid(uio) / 2;

	if (avail > MIC_MOST) {
		mic_taken = written - MIC_KEEP;
		avail = MIC_KEEP;
	}
	if (!mic_primed && avail < MIC_KEEP) {
		return 0;
	}
	mic_primed = avail >= want;
	while (want > 0 && avail > 0) {
		uint64_t at = mic_taken % MIC_RING, n = MIN(MIN(want, avail), MIC_RING - at);
		int error = uiomove((caddr_t)&mic_ring[at], (int)(n * 2), uio);

		if (error != 0) {
			return error;
		}
		mic_taken += n;
		want -= n;
		avail -= n;
	}
	return 0;
}

static int
mic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	mic_primed = false;
	mic_taken = __atomic_load_n(&mic_written, __ATOMIC_ACQUIRE);
	sweet_mic_want = 1;
	return 0;
}

static int
mic_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	sweet_mic_want = 0;
	return 0;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_open, .d_close = mic_close, .d_read = mic_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* the DSP's graph is ready */
void
sweet_audio_dev_init(void)
{
	static bool done;

	if (!done) {
		done = true;
		volume_look();
		darwin_audio_set_sink("the phone's speakers (audio DSP, WCD937x, FS1815)", ring_put);
		uint32_t on = 1;
		int major;

		PE_parse_boot_argn("mic", &on, sizeof(on));
		if (on != 0 && ((major = cdevsw_add(-1, &mic_cdevsw)) < 0 ||
		    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-mic") == NULL)) {
			printf("sapphire-audio: /dev/darwin-mic cannot be made\n");
		}
	}
}

/* ---- I2C (engine 1 of QUP0, GPIO 4 and 5) */

int sweet_i2c1_init(void);
int sweet_i2c1_read(uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len);
int sweet_i2c1_write(uint8_t addr, const uint8_t *buf, unsigned len);

#define I2C1_SE_PA      0x04a84000u
#define I2C1_GCC_PA     0x01400000u
#define I2C1_WEST_PA    0x00500000u     /* TLMM WEST tile: GPIO 4/5 */
#define I2C1_GCC_VOTE   0x7900cu        /* QUP0 wrapper + SE1 vote, bits 0xbc0 */
#define I2C1_CBCR       0x1f274u        /* qupv3_wrap0_s1 branch */

#define SE_STATUS       0x040u
#define SE_MCLK         0x048u
#define SE_FW           0x068u
#define SE_CLK_SEL      0x07cu
#define SE_DMA          0x258u
#define SE_TX_LEN       0x26cu
#define SE_RX_LEN       0x270u
#define SE_SCL          0x278u
#define SE_CMD          0x600u
#define SE_CTRL         0x604u
#define SE_IRQ          0x610u
#define SE_IRQ_EN       0x614u
#define SE_IRQ_CLR      0x618u
#define SE_TX           0x700u
#define SE_RX           0x780u
#define SE_TX_COUNT     0x800u
#define SE_RX_COUNT     0x804u
#define SE_TX_WM        0x80cu
#define SE_HW_RX        0xe28u
#define SE_DONE         (1u << 0)
#define SE_NACK         (1u << 10)
#define SE_TX_WM_IRQ    (1u << 30)
#define SE_ERRORS       (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13))
#define SE_PACK0        0x0007f8feu
#define SE_PACK1        0x000ffefeu

static vm_offset_t i2c1_se, i2c1_gcc, i2c1_west;
static bool i2c1_ready;
static LCK_GRP_DECLARE(sweet_i2c1_grp, "sweet_i2c1");
static LCK_MTX_DECLARE(sweet_i2c1_lock, &sweet_i2c1_grp);

static uint32_t
i2c1_rd(vm_offset_t b, uint32_t o)
{
	uint32_t v = *(volatile uint32_t *)(b + o);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
i2c1_wr(vm_offset_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
i2c1_wait_clear(vm_offset_t b, uint32_t o, uint32_t m)
{
	for (unsigned i = 0; i < 5000; ++i) {
		if (!(i2c1_rd(b, o) & m)) {
			return true;
		}
		delay(1);
	}
	return false;
}

static void
i2c1_abort(void)
{
	i2c1_wr(i2c1_se, SE_CTRL, 4);                /* cancel */
	for (unsigned i = 0; i < 1000 && !(i2c1_rd(i2c1_se, SE_IRQ) & (1u << 4)); ++i) {
		delay(1);
	}
	if (!(i2c1_rd(i2c1_se, SE_IRQ) & (1u << 4))) {
		i2c1_wr(i2c1_se, SE_CTRL, 2);        /* abort */
		for (unsigned i = 0; i < 1000 && !(i2c1_rd(i2c1_se, SE_IRQ) & (1u << 5)); ++i) {
			delay(1);
		}
	}
	for (unsigned i = 0; i < 64 && (i2c1_rd(i2c1_se, SE_RX_COUNT) & 0x1ffffffu); ++i) {
		(void)i2c1_rd(i2c1_se, SE_RX);
	}
	i2c1_wr(i2c1_se, SE_IRQ_CLR, 0xffffffffu);
}

/* One message: write nt (<= 3) bytes or read nr (<= 64) bytes. */
static int
i2c1_msg(uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, bool stretch)
{
	unsigned sent = 0, got = 0;
	if (!i2c1_wait_clear(i2c1_se, SE_STATUS, 1u)) {
		return EBUSY;
	}
	i2c1_wr(i2c1_se, SE_IRQ_CLR, 0xffffffffu);
	i2c1_wr(i2c1_se, SE_TX_WM, nt ? 1u : 0u);
	i2c1_wr(i2c1_se, nr ? SE_RX_LEN : SE_TX_LEN, nr ? nr : nt);
	i2c1_wr(i2c1_se, SE_CMD, ((nr ? 2u : 1u) << 27) | ((uint32_t)addr << 9) | (stretch ? 4u : 0u));
	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t irq = i2c1_rd(i2c1_se, SE_IRQ);
		if (irq & SE_ERRORS) {
			int err = (irq & SE_NACK) ? ENXIO : EIO;
			for (unsigned j = 0; j < 2000 && !(irq & SE_DONE); ++j) {
				delay(1);
				irq = i2c1_rd(i2c1_se, SE_IRQ);
			}
			if (!(irq & SE_DONE) || (i2c1_rd(i2c1_se, SE_STATUS) & 1u)) {
				i2c1_abort();
			}
			i2c1_wr(i2c1_se, SE_IRQ_CLR, 0xffffffffu);
			return err;
		}
		if (nt && !sent && (irq & SE_TX_WM_IRQ)) {
			uint32_t word = 0;
			for (unsigned j = 0; j < nt; ++j) {
				word |= (uint32_t)tx[j] << (8u * j);
			}
			i2c1_wr(i2c1_se, SE_TX, word);
			sent = nt;
			i2c1_wr(i2c1_se, SE_TX_WM, 0);
		}
		uint32_t count = i2c1_rd(i2c1_se, SE_RX_COUNT) & 0x1ffffffu;
		if (count > 16) {
			break;
		}
		while (count--) {
			uint32_t word = i2c1_rd(i2c1_se, SE_RX);
			for (unsigned j = 0; j < 4 && got < nr; ++j) {
				rx[got++] = (uint8_t)(word >> (8u * j));
			}
		}
		if (irq & SE_DONE) {
			i2c1_wr(i2c1_se, SE_IRQ_CLR, 0xffffffffu);
			return (got == nr && sent == nt) ? 0 : EIO;
		}
		i2c1_wr(i2c1_se, SE_IRQ_CLR, irq & ~SE_DONE);
		delay(1);
	}
	i2c1_abort();
	return ETIMEDOUT;
}

int
sweet_i2c1_read(uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len)
{
	if (!i2c1_ready || len == 0 || len > 64) {
		return ENXIO;
	}
	lck_mtx_lock(&sweet_i2c1_lock);
	int err = i2c1_msg(addr, &reg, 1, NULL, 0, true);
	if (!err) {
		err = i2c1_msg(addr, NULL, 0, buf, len, false);
	}
	lck_mtx_unlock(&sweet_i2c1_lock);
	return err;
}

/* One write of up to 3 bytes (register, then data): the speaker amplifiers (TopazModem audio). */
int
sweet_i2c1_write(uint8_t addr, const uint8_t *buf, unsigned len)
{
	if (!i2c1_ready || len == 0 || len > 3) {
		return ENXIO;
	}
	lck_mtx_lock(&sweet_i2c1_lock);
	int err = i2c1_msg(addr, buf, len, NULL, 0, false);
	lck_mtx_unlock(&sweet_i2c1_lock);
	return err;
}

int
sweet_i2c1_init(void)
{
	if (i2c1_ready) {
		return 0;
	}
	i2c1_gcc = ml_io_map(I2C1_GCC_PA, 0x80000);
	i2c1_west = ml_io_map(I2C1_WEST_PA, 0x6000);
	i2c1_se = ml_io_map(I2C1_SE_PA, 0x4000);
	if (!i2c1_gcc || !i2c1_west || !i2c1_se) {
		return ENOMEM;
	}
	/* OR our votes in: other bits of the shared register belong to others */
	i2c1_wr(i2c1_gcc, I2C1_GCC_VOTE, i2c1_rd(i2c1_gcc, I2C1_GCC_VOTE) | 0xbc0u);
	if (!i2c1_wait_clear(i2c1_gcc, I2C1_CBCR, 1u << 31)) {
		printf("i2c1: SE1 clock off (cbcr %#x)\n", i2c1_rd(i2c1_gcc, I2C1_CBCR));
		return EIO;
	}
	/* GPIO4/5: function 1 (qup1), 2 mA, no pull (TopazBattery CTL 0x4) */
	i2c1_wr(i2c1_west, 0x4000, (i2c1_rd(i2c1_west, 0x4000) & ~0x3ffu) | 0x4u);
	i2c1_wr(i2c1_west, 0x5000, (i2c1_rd(i2c1_west, 0x5000) & ~0x3ffu) | 0x4u);

	uint32_t fw = i2c1_rd(i2c1_se, SE_FW), rxp = i2c1_rd(i2c1_se, SE_HW_RX);
	if (((fw >> 8) & 0xffu) != 3u || (i2c1_rd(i2c1_se, SE_STATUS) & 0x1001u)) {
		printf("i2c1: SE1 not an idle I2C engine (fw %#x status %#x)\n",
		    fw, i2c1_rd(i2c1_se, SE_STATUS));
		return EIO;
	}
	i2c1_wr(i2c1_se, 0xe18, 0);
	i2c1_wr(i2c1_se, 0xe1c, 0);
	i2c1_wr(i2c1_se, 0x644, 0);
	i2c1_wr(i2c1_se, SE_IRQ_CLR, 0xffffffffu);
	i2c1_wr(i2c1_se, 0x648, 0xffffffffu);
	i2c1_wr(i2c1_se, SE_DMA, 0);
	i2c1_wr(i2c1_se, 0x28, i2c1_rd(i2c1_se, 0x28) | 0x7fu);
	i2c1_wr(i2c1_se, 0xe30, i2c1_rd(i2c1_se, 0xe30) | 0x0fu);
	i2c1_wr(i2c1_se, 0x24, 0x7f);
	i2c1_wr(i2c1_se, 0x20, 1);
	i2c1_wr(i2c1_se, SE_CLK_SEL, 0);
	i2c1_wr(i2c1_se, SE_MCLK, (2u << 4) | 1u);                  /* 400 kHz from 19.2 MHz */
	i2c1_wr(i2c1_se, SE_SCL, (5u << 20) | (11u << 10) | 22u);
	i2c1_wr(i2c1_se, 0x254, 0);
	i2c1_wr(i2c1_se, 0x260, SE_PACK0);
	i2c1_wr(i2c1_se, 0x264, SE_PACK1);
	i2c1_wr(i2c1_se, 0x284, SE_PACK0);
	i2c1_wr(i2c1_se, 0x288, SE_PACK1);
	i2c1_wr(i2c1_se, SE_TX_WM, 0);
	i2c1_wr(i2c1_se, 0x810, 0);
	i2c1_wr(i2c1_se, 0x814, ((rxp >> 16) & 0x3fu) - 1u);
	i2c1_wr(i2c1_se, SE_IRQ_EN, SE_DONE | SE_ERRORS | (3u << 26) | SE_TX_WM_IRQ);
	i2c1_ready = true;
	printf("i2c1: SE1 ready (fw %#x vote %#x)\n", fw, i2c1_rd(i2c1_gcc, I2C1_GCC_VOTE));
	return 0;
}

/* ---- kern.sweet_audio */

volatile uint64_t sweet_audio_req, sweet_audio_rsp;
volatile uint32_t sweet_audio_seq, sweet_audio_done;

static int
sysctl_sweet_audio SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t v = sweet_audio_rsp;
	int err = sysctl_io_number(req, (long long)v, sizeof(v), &v, NULL);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	uint32_t seq = sweet_audio_seq + 1;
	sweet_audio_req = v;
	__asm__ volatile("dmb ish" ::: "memory");
	sweet_audio_seq = seq;
	for (int i = 0; i < 60000 && sweet_audio_done != seq; i++) {
		IOSleep(1);
	}
	return sweet_audio_done == seq ? 0 : ETIMEDOUT;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_audio, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_audio, "Q", "audio test requests (sweet_audio_ctl.c)");

/* how often the modem's and the radio's thread looks (iokit/Kernel/arm/TopazModem.cpp: modem_watch()) */
extern int darwin_modem_pace(char *, size_t);
SYSCTL_DECL(_kern_darwin);

static int
modem_pace_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[200] = "";

	(void)darwin_modem_pace(text, sizeof(text));
	return sysctl_handle_string(oidp, text, sizeof(text), req);
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, modem, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, modem_pace_sysctl, "A", "the modem thread's pace");
