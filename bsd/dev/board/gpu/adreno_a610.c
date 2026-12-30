/*
 * The Adreno 610 of the SM6225 ("Khaje"): what this driver does another way on a GPU that has no GMU and no RPMh behind it. The
 * processor switches the power domains and the clocks itself (Linux's "GMU wrapper"), and from there on -- the SMMU, the ring, the
 * zap shader, the command processor, the submissions -- the steps are the ones of the other GPUs, with this chip's values where they
 * differ (adreno_a610 asked in those files). The power-up and its values are those of the driver this phone had under iOS 16
 * (ios-sapphire, xnu/patches/0145), which has them from Linux (gpucc-sm6115.c, a6xx_gpu.c) and topaz-woa.
 *
 * Boot-args besides the ones of adreno.c: gpu_mhz=N, a speed of the vendor's above 600 (785 820 980) from the GPU's own PLL; the
 * supply is not raised for it, so it is not the default. gpu_div=N: 600 MHz divided by N (default 1).
 */
#include <sys/sysctl.h>
#include "adreno.h"
/* made from the phone's own firmware by sapphire/tools/mkfirmware.py; not in the repository. Without it the GPU does not start */
#if __has_include("adreno_a610_fw.h")
#include "adreno_a610_fw.h"
#else
static const uint8_t a610_sqe[8], a610_zap_mdt[8], a610_zap_b02[8];
#define ADRENO_A610_NO_FIRMWARE 1
#endif

bool adreno_a610;

#define A610_GCC                0x01400000u
#define A610_GPU                0x05900000u
#define A610_GPUCC              0x05990000u
#define A610_SMMU               0x059a0000u
#define A610_GICD               0x0f200000u
#define A610_INTERRUPT          209             /* SPI 177: nobody handles it here */

#define A610_GCC_PLL_VOTE       0x79004         /* bit 15: GPLL0 to the GPU's clock controller */
#define A610_GCC_BIMC_AXI       0x71154
#define A610_GCC_MEMNOC         0x3600c
#define A610_GCC_SNOC_DVM       0x36018
#define A610_GX_CLAMP           0x1508
#define A610_GX_RCGR            0x101c
#define A610_GX_GFX3D           0x1054
#define A610_GX_CXO             0x1060

static struct block gicd = { "gicd", A610_GICD, 0x1000 };
static bool powered;

static struct adreno_board_profile profile = {
	.board = "sapphire", .model = "Adreno 610", .firmware_directory = "a610",
	.chip_id = 0x06010001, .gmem_bytes = 128 * 1024, .primitive_fifo = 0x00080000, .hang_cycles = 0x3ffff,
	.highest_bank_bit = 14, .zap_must_authenticate = true,
	.speed_count = 2, .default_speed = 1, .speeds = { { 0, 0 }, { 600000, 0 } },
};

/* Is this that phone? Then the blocks are where they are and the profile is this one. */
bool
adreno_a610_board(void)
{
	const struct darwin_board *board = darwin_board();

	if (board == NULL || board->soc == NULL || strcmp(board->soc, "sm6225") != 0) {
		return false;
	}
	adreno_a610 = true;
	adreno_profile = &profile;
	adreno_gcc.phys = A610_GCC;
	adreno_gpucc.phys = A610_GPUCC;
	adreno_core.phys = A610_GPU;
	adreno_gbif.phys = A610_GPU + 4 * 0x3c00;
	adreno_smmu.phys = A610_SMMU;
	adreno_smmu.size = 0x10000;
	return true;
}

/* The firmware, by the names the steps ask for. */
const uint8_t *
adreno_a610_file(const char *name, uint64_t *size)
{
#if ADRENO_A610_NO_FIRMWARE
	printf("gpu: this kernel was built without the phone's GPU firmware (sapphire/tools/mkfirmware.py)\n");
	*size = 0;
	return NULL;
#endif
	if (strcmp(name, "a660_sqe.fw") == 0) {
		*size = sizeof(a610_sqe);
		return a610_sqe;
	}
	if (strcmp(name, "a660_zap.mdt") == 0) {
		*size = sizeof(a610_zap_mdt);
		return a610_zap_mdt;
	}
	if (strcmp(name, "a660_zap.b02") == 0) {
		*size = sizeof(a610_zap_b02);
		return a610_zap_b02;
	}
	return NULL;
}

/*
 * TrustZone's calls here take addresses below 4 GB, and the kernel's own memory on this phone is all above: the header goes into the
 * end of what the loader kept there (lowdma=), which MiniIOLowMemory() leaves alone (iokit/Kernel/MiniIOSurface.cpp). Written a word at
 * a time: a mapping of memory the kernel does not manage may be a device's.
 */
bool
adreno_a610_low_copy(const uint8_t *from, uint64_t size, uint64_t *phys)
{
	uint64_t low = 0;
	uint32_t megabytes = 0;
	volatile uint32_t *to;

	if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || !PE_parse_boot_argn("lowdma_mb", &megabytes, sizeof(megabytes)) ||
	    low == 0 || megabytes == 0 || low + ((uint64_t)megabytes << 20) > 0x100000000ull || size > ADRENO_A610_LOW) {
		step_say("the loader kept no memory below 4 GB (lowdma=)\n");
		return false;
	}
	low = trunc_page_64(low + ((uint64_t)megabytes << 20)) - ADRENO_A610_LOW;
	to = (volatile uint32_t *)ml_io_map_wcomb(low, ADRENO_A610_LOW);
	for (uint64_t at = 0; at < ADRENO_A610_LOW; at += 4) {
		uint32_t word = 0;

		for (unsigned i = 0; i < 4; i++) {
			word |= at + i < size ? (uint32_t)from[at + i] << 8 * i : 0;
		}
		to[at / 4] = word;
	}
	darwin_barrier();
	step_say("the header is at %#llx, below 4 GB; it reads back %#x\n", low, to[0]);
	*phys = low;
	return true;
}

/* After the core's half was reset, TrustZone lets the zap shader run again (qcom_scm_set_remote_state). */
bool
adreno_a610_zap_resume(void)
{
	uint64_t answer = ~0ull;
	int status = darwin_scm_call(SCM_64 | SCM_SIP | SCM_CALL(1, 0xa), 2, 0, 13, 0, &answer);

	step_say("the zap shader resumed: %d, %#llx\n", status, answer);
	return status == 0 && answer == 0;
}

/* ---- the power and the clocks ---- */

static bool
clock_on(struct block *b, const char *name, uint32_t offset, bool must)
{
	uint32_t is;

	set(b, name, offset, CBCR_ENABLE);
	for (int i = 0; ((is = rd(b->base + offset)) & CBCR_OFF) && i < 200; i++) {
		spin_us(1);
	}
	if (is & CBCR_OFF) {
		step_say("%s is still off (%#x)%s\n", name, is, must ? ": NOT GOING ON" : ", a clock that runs when it is asked for");
		return !must;
	}
	return true;
}

static bool
domain_on(const char *name, uint32_t gdscr, uint32_t status)
{
	put(&adreno_gpucc, name, gdscr, rd(adreno_gpucc.base + gdscr) & ~GDSC_SW_COLLAPSE);
	if (!wait_for(&adreno_gpucc, status, GDSC_POWER_ON, GDSC_POWER_ON, 10)) {
		step_say("%s does not come on (%#x, %#x)\n", name, rd(adreno_gpucc.base + gdscr), rd(adreno_gpucc.base + status));
		return false;
	}
	return true;
}

static bool
source(const char *name, uint32_t rcgr, uint32_t from, uint32_t divider)
{
	put(&adreno_gpucc, name, rcgr + 4, from << 8 | (2 * divider - 1));
	put(&adreno_gpucc, name, rcgr, rd(adreno_gpucc.base + rcgr) | RCG_UPDATE);
	if (!wait_for(&adreno_gpucc, rcgr, RCG_UPDATE, 0, 5)) {
		step_say("%s does not take its source (%#x)\n", name, rd(adreno_gpucc.base + rcgr));
		return false;
	}
	return true;
}

/* gpu_cc_pll0, a Zonda PLL: 19.2 MHz * (l + alpha / 2^16), and what the core takes of it, OUT_MAIN, is half of that
 * (gpucc-khaje.c: post_div_table_gpu_cc_pll0_out_main): the PLL runs at twice the core's speed. Set up for the speed itself, as
 * the iOS 16 driver had it, "980" was 490 (kern.gpu_khz). */
extern int topaz_rpm_vote(uint32_t set, uint32_t type, uint32_t id, uint32_t key, uint32_t value);

extern int sapphire_cam_spmi(unsigned sid, unsigned addr, uint8_t *value, bool write);

/* what the CX rail (the PM6125's S3) is set to, in millivolts */
uint32_t darwin_cx_millivolts(void);
uint32_t
darwin_cx_millivolts(void)
{
	uint8_t lo = 0, hi = 0;

	(void)sapphire_cam_spmi(1, 0x1a40, &lo, false);
	(void)sapphire_cam_spmi(1, 0x1a41, &hi, false);
	return (uint32_t)hi << 8 | lo;
}

/*
 * The rails held at LEVEL in both of the RPM's sets, the one for the processor awake and the one for all its cores at rest: the graphics
 * run while they rest. MX before CX, never under it.
 */
int darwin_rails_hold(uint32_t level);
int
darwin_rails_hold(uint32_t level)
{
	static const uint32_t rails[] = { 0x786d7772 /* rwmx */, 0x78637772 /* rwcx */ };
	int r = 0;

	for (unsigned i = 0; i < 2 && r == 0; i++) {
		if ((r = topaz_rpm_vote(1, rails[i], 0, 0x6c766c76, level)) == 0) {
			r = topaz_rpm_vote(0, rails[i], 0, 0x6c766c76, level);
		}
	}
	return r;
}

/*
 * No vote for the rails unless boot-arg gpu_cx=LEVEL asks for one. The boot loader leaves CX as high as it goes (868 mV), and it stays there;
 * the processor's first vote takes the place of the boot loader's, and at any level tried (0x100 to 0x1a0) half the starts or more
 * ended in the phone resetting itself while the modem, the WLAN and the Bluetooth came up, some 3 s in. Without a vote,
 * at 980 MHz: none did.
 */
static bool
pll_on(uint32_t mhz)
{
	static const uint32_t speeds[][3] = { { 785, 81, 0xc555 }, { 820, 85, 0x6aab }, { 980, 102, 0x1555 } };
	struct block *b = &adreno_gpucc;
	unsigned i = 0;

	while (i < 3 && speeds[i][0] != mhz) {
		i++;
	}
	if (i == 3) {
		step_say("gpu_mhz=%u is not one of 785, 820, 980: 600 MHz\n", mhz);
		return false;
	}
	/* the CX rail feeds the core (RPM "rwcx" 0, key "vlvl"): NOMINAL to 785 MHz, TURBO to 1025, or no more than 600 */
	/*
	 * The MX rail (RPM "rwmx" 0) first, to the same level: it feeds the on-chip memories' cells and this PLL (the device tree's
	 * vdd_mx-supply of the clock controller), and is never to be under CX. Boot-arg gpu_mx=0: not asked for.
	 */
	uint32_t mx = 1, level = 0;

	(void)PE_parse_boot_argn("gpu_cx", &level, sizeof(level));      /* (RPM levels: 0x100 NOMINAL, 0x140 NOMINAL_L1, 0x180 TURBO, 0x1a0 TURBO_L1) */

	(void)PE_parse_boot_argn("gpu_mx", &mx, sizeof(mx));
	if (mx != 0 && level != 0) {
		const int r = topaz_rpm_vote(0, 0x786d7772, 0, 0x6c766c76, level);

		step_say("the MX rail to level %#x: %d\n", level, r);
		if (r != 0) {
			return false;
		}
	}
	const uint32_t cx_was = darwin_cx_millivolts();
	const int refused = level == 0 ? 0 : topaz_rpm_vote(0, 0x78637772, 0, 0x6c766c76, level);
	step_say("the CX rail to level %#x for %u MHz: %d\n", level, mhz, refused);
	step_say("the CX rail: %u mV before, %u mV now\n", cx_was, darwin_cx_millivolts());
	if (refused != 0) {
		return false;
	}
	put(b, "pll0 mode", 0x00, rd(b->base) & ~1u);
	put(b, "pll0 opmode", 0x28, 0);
	put(b, "pll0 l", 0x04, speeds[i][1]);
	put(b, "pll0 alpha", 0x08, speeds[i][2]);
	put(b, "pll0 config", 0x10, 0x08200800);
	put(b, "pll0 config, high", 0x14, 0x05022001);
	put(b, "pll0 config, higher", 0x18, 0x00000010);
	put(b, "pll0 user", 0x0c, 0x01000101);
	put(b, "pll0 mode", 0x00, rd(b->base) & ~2u);
	put(b, "pll0 mode", 0x00, rd(b->base) | 4);
	put(b, "pll0 mode", 0x00, rd(b->base) | 2);
	spin_us(1);
	put(b, "pll0 mode", 0x00, rd(b->base) | 4);
	put(b, "pll0 opmode", 0x28, 1);
	if (!wait_for(b, 0x00, 1u << 31, 1u << 31, 10)) {
		step_say("the PLL does not lock (%#x): 600 MHz\n", rd(b->base));
		return false;
	}
	put(b, "pll0 user", 0x0c, rd(b->base + 0x0c) | 0xf);
	put(b, "pll0 mode", 0x00, rd(b->base) | 1);
	spin_us(100);
	return true;
}

bool
adreno_a610_ready(void)
{
	return powered && (rd(adreno_gpucc.base + GPUCC_CX_HW_CTRL) & GDSC_POWER_ON) &&
	       (rd(adreno_gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) &&
	       (rd(adreno_gpucc.base + A610_GX_GFX3D) & (CBCR_ENABLE | CBCR_OFF)) == CBCR_ENABLE;
}

static void
power_off(void)
{
	powered = false;
	put(&adreno_gpucc, "gx_gfx3d", A610_GX_GFX3D, rd(adreno_gpucc.base + A610_GX_GFX3D) & ~CBCR_ENABLE);
	put(&adreno_gpucc, "gx_gdscr", GPUCC_GX_GDSCR, rd(adreno_gpucc.base + GPUCC_GX_GDSCR) | GDSC_SW_COLLAPSE);
	put(&adreno_gpucc, "gx clamp", A610_GX_CLAMP, rd(adreno_gpucc.base + A610_GX_CLAMP) | 1);
	put(&adreno_gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, rd(adreno_gpucc.base + GPUCC_CX_GMU_CBCR) & ~CBCR_ENABLE);
	put(&adreno_gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, rd(adreno_gpucc.base + GPUCC_SMMU_VOTE_CBCR) & ~CBCR_ENABLE);
	put(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(adreno_gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
	adreno_is.core_on = false;
	adreno_is.cx_off = true;
}

/* Everything stopped, in reverse: adreno_block_stop() here. The bus first: a domain collapsed under a transfer takes the display with it. */
void
adreno_a610_stop(void)
{
	bringup.step = 0;
	bringup.new_from = ~0u;
	if (!powered) {
		return;
	}
	if (adreno_is.core_on && !adreno_is.core_lost && adreno_a610_ready()) {
		if (!adreno_core_bus_halt(true)) {
			step_say("THE GPU'S BUS DOES NOT SAY IT HAS HALTED: its power is left on\n");
			adreno_core_space_off();
			return;
		}
	}
	if (adreno_is.zap_loaded) {
		step_say("the zap shader: %s\n", adreno_zap_unload() ? "TrustZone has given it up" : "TRUSTZONE DOES NOT GIVE IT UP");
		adreno_is.zap_loaded = false;
	}
	adreno_core_space_off();
	power_off();
	step_say("the GPU is off\n");
}

/* ---- the steps that are this chip's ---- */

static bool
step_look(void)
{
	announce("read the clocks and the power switches of the GPU, as the boot loader left them");
	get(&adreno_gcc, "gpll0 vote", A610_GCC_PLL_VOTE);
	get(&adreno_gcc, "bimc_gpu_axi", A610_GCC_BIMC_AXI);
	get(&adreno_gcc, "gpu_memnoc_gfx", A610_GCC_MEMNOC);
	get(&adreno_gcc, "gpu_snoc_dvm_gfx", A610_GCC_SNOC_DVM);
	get(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&adreno_gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	get(&adreno_gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&adreno_gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	return true;
}

static bool
step_power(void)
{
	uint32_t mhz = 0, divider = 1;
	bool pll;

	PE_parse_boot_argn("gpu_mhz", &mhz, sizeof(mhz));
	if (PE_parse_boot_argn("gpu_div", &divider, sizeof(divider)) && (divider < 1 || divider > 16)) {
		divider = 1;
	}
	announce("the GPU's interrupt off, its bus clocks on, then the CX half's power");
	put(&gicd, "icenabler", 0x180 + 4 * (A610_INTERRUPT / 32), 1u << (A610_INTERRUPT % 32));
	set(&adreno_gcc, "gpll0 vote", A610_GCC_PLL_VOTE, 1u << 15);
	clock_on(&adreno_gcc, "bimc_gpu_axi", A610_GCC_BIMC_AXI, false);
	clock_on(&adreno_gcc, "gpu_memnoc_gfx", A610_GCC_MEMNOC, false);
	clock_on(&adreno_gcc, "gpu_snoc_dvm_gfx", A610_GCC_SNOC_DVM, false);
	if (!domain_on("cx_gdscr", GPUCC_CX_GDSCR, GPUCC_CX_HW_CTRL) || !clock_on(&adreno_gpucc, "cxo", GPUCC_CXO_CBCR, true) ||
	    !clock_on(&adreno_gpucc, "ahb", GPUCC_AHB_CBCR, true)) {
		return false;
	}
	source("gmu source", GPUCC_GMU_RCGR, 5, 3);
	set(&adreno_gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, 0xff0);
	clock_on(&adreno_gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, false);
	clock_on(&adreno_gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false);

	announce("the 3D core's power, and its clock");
	put(&adreno_gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET, rd(adreno_gpucc.base + GPUCC_GX_SW_RESET) | 1);
	spin_us(1);
	put(&adreno_gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET, rd(adreno_gpucc.base + GPUCC_GX_SW_RESET) & ~1u);
	put(&adreno_gpucc, "gx clamp", A610_GX_CLAMP, rd(adreno_gpucc.base + A610_GX_CLAMP) & ~1u);
	if (!domain_on("gx_gdscr", GPUCC_GX_GDSCR, GPUCC_GX_GDSCR)) {
		return false;
	}
	pll = mhz != 0 && pll_on(mhz);
	{
		uint32_t only = 0;              /* (a test: the CX rail asked for, and the PLL left alone) */

		if (!pll && PE_parse_boot_argn("gpu_cx_only", &only, sizeof(only)) && only != 0) {
			step_say("the CX rail to level %#x alone: %d\n", only, topaz_rpm_vote(0, 0x78637772, 0, 0x6c766c76, only));
		}
	}
	if (!source("gfx3d source", A610_GX_RCGR, pll ? 1 : 5, pll ? 1 : divider)) {
		return false;
	}
	set(&adreno_gpucc, "gx_gfx3d", A610_GX_GFX3D, 1u << 14 | 1u << 13);     /* its memories' cores and edges stay on */
	if (!clock_on(&adreno_gpucc, "gx_gfx3d", A610_GX_GFX3D, true)) {
		return false;
	}
	clock_on(&adreno_gpucc, "gx_cxo", A610_GX_CXO, false);
	adreno_core_khz = pll ? mhz * 1000 : 600000 / divider;
	profile.speeds[1].khz = adreno_core_khz;
	powered = true;
	adreno_is.core_on = true;
	step_say("the 3D core has power and %u MHz\n", adreno_core_khz / 1000);
	return adreno_a610_ready();
}

/*
 * The phone too hot (thermal.c): the core at two thirds of its PLL's speed (980 -> 653 MHz) by the clock's divider alone,
 * which the generator changes between two edges, the core running; and back. Nothing without the PLL (600 MHz is cool).
 */
void darwin_a610_held(bool held);
void
darwin_a610_held(bool held)
{
	static bool is;

	if (held == is || !powered || adreno_core_khz <= 600000) {
		return;
	}
	if (!adreno_a610_ready()) {
		return;
	}
	wr(adreno_gpucc.base + A610_GX_RCGR + 4, 1u << 8 | (held ? 2 : 1));
	wr(adreno_gpucc.base + A610_GX_RCGR, rd(adreno_gpucc.base + A610_GX_RCGR) | RCG_UPDATE);
	is = held;
	printf("adreno: %s: %u MHz\n", held ? "the phone is hot" : "cool again", adreno_core_khz / 1000 * 2 / (held ? 3 : 2));
}

static bool
step_first_words(void)
{
	uint32_t before, after;

	announce("read the first registers of the 3D core, and mask its interrupts");
	get(&adreno_core, "rbbm_status", RBBM_STATUS);
	get(&adreno_core, "rbbm_int_0_status", RBBM_INT_0_STATUS);
	put(&adreno_core, "rbbm_int_0_mask", GPU_WORD(0x0038), 0);
	put(&adreno_core, "rbbm_int_clear_cmd", RBBM_INT_CLEAR_CMD, 0xffffffff);
	get(&adreno_core, "cp_hw_fault", CP_HW_FAULT);
	before = rd(adreno_core.base + GPU_WORD(CP_ALWAYS_ON_COUNTER));
	sleep_ms(10);
	after = rd(adreno_core.base + GPU_WORD(CP_ALWAYS_ON_COUNTER));
	step_say("its counter went on by %u in 10 ms (19.2 MHz: 192000)\n", after - before);
	return after != before;
}

static bool
step_smmu(void)
{
	announce("read the layout of the GPU's SMMU, and its first stream");
	if (!adreno_smmu_layout()) {
		return false;
	}
	get(&adreno_smmu, "scr0", SMMU_SCR0);
	get(&adreno_smmu, "sgfsr", SMMU_SGFSR);
	get(&adreno_smmu, "smr", SMMU_SMR(0));
	get(&adreno_smmu, "s2cr", SMMU_S2CR(0));
	return true;
}

/* by the numbers of adreno.c's steps: the ones that are not here (ADRENO_A610_SKIPS) are the GMU's, the fuses' and the questions' */
bool(*const adreno_a610_steps[22])(void) = {
	step_look, NULL, NULL, step_power, NULL, step_first_words, NULL, step_smmu,
	NULL, NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL, adreno_step_core_space, adreno_step_zap_load, adreno_step_core_start, adreno_step_core_commands,
	adreno_step_frame,
};

/* This chip's values for step 20 (Linux's a6xx_hw_init and its catalogue's entry for the A610). */
void
adreno_a610_core_registers(void)
{
	static const uint32_t protect[] = {     /* a630_protect */
		PROTECT_RDONLY(0x00000, 0x04ff), PROTECT_RDONLY(0x00501, 0x0005), PROTECT_RDONLY(0x0050b, 0x02f4),
		PROTECT_NORDWR(0x0050e, 0x0000), PROTECT_NORDWR(0x00510, 0x0000), PROTECT_NORDWR(0x00534, 0x0000),
		PROTECT_NORDWR(0x00800, 0x0082), PROTECT_NORDWR(0x008a0, 0x0008), PROTECT_NORDWR(0x008ab, 0x0024),
		PROTECT_RDONLY(0x008de, 0x00ae), PROTECT_NORDWR(0x00900, 0x004d), PROTECT_NORDWR(0x0098d, 0x0272),
		PROTECT_NORDWR(0x00e00, 0x0001), PROTECT_NORDWR(0x00e03, 0x000c), PROTECT_NORDWR(0x03c00, 0x00c3),
		PROTECT_RDONLY(0x03cc4, 0x1fff), PROTECT_NORDWR(0x08630, 0x01cf), PROTECT_NORDWR(0x08e00, 0x0000),
		PROTECT_NORDWR(0x08e08, 0x0000), PROTECT_NORDWR(0x08e50, 0x001f), PROTECT_NORDWR(0x09624, 0x01db),
		PROTECT_NORDWR(0x09e70, 0x0001), PROTECT_NORDWR(0x09e78, 0x0187), PROTECT_NORDWR(0x0a630, 0x01cf),
		PROTECT_NORDWR(0x0ae02, 0x0000), PROTECT_NORDWR(0x0ae50, 0x032f), PROTECT_NORDWR(0x0b604, 0x0000),
		PROTECT_NORDWR(0x0be02, 0x0001), PROTECT_NORDWR(0x0be20, 0x17df), PROTECT_NORDWR(0x0f000, 0x0bff),
		PROTECT_RDONLY(0x0fc00, 0x1fff), PROTECT_NORDWR(0x11c00, 0x0000),       /* (the last: to the end) */
	};
	const unsigned count = sizeof(protect) / sizeof(protect[0]);
	uint32_t on = 1;

	put(&adreno_core, "uche_gmem_range_min", GPU_WORD(0x0e0b), 0x100000);
	put(&adreno_core, "uche_gmem_range_min, high", GPU_WORD(0x0e0c), 0);
	put(&adreno_core, "uche_gmem_range_max", GPU_WORD(0x0e0d), 0x100000 + 0x21000 - 1);
	put(&adreno_core, "uche_gmem_range_max, high", GPU_WORD(0x0e0e), 0);
	put(&adreno_core, "uche_filter_cntl", UCHE_FILTER_CNTL, 0x804);
	put(&adreno_core, "uche_cache_ways", UCHE_CACHE_WAYS, 0x4);
	/* the tiled and compressed layouts (a6xx_set_ubwc_config with ubwc_1_0_hbb14: highest bank bit 14, UBWC 1.0, its mode bit
	 * and 64-byte minimum access, every swizzle level, no macrotiles); Mesa is told the same (darwin_gpu_parameter()) */
	put(&adreno_core, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 3 | 1u << 1 | 1);
	put(&adreno_core, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 1u << 3 | 1u << 1 | 1);
	put(&adreno_core, "sp_nc_mode_cntl", GPU_WORD(0xae02), 1u << 3 | 1u << 1 | 1);
	put(&adreno_core, "uche_mode_cntl", GPU_WORD(0x0e01), 1u << 23 | 1u << 21);
	put(&adreno_core, "rbbm_nc_mode_cntl", GPU_WORD(0x0534), 0);
	put(&adreno_core, "cp_roq_thresholds_2", CP_ROQ_THRESHOLDS_2, 0x00800060);
	put(&adreno_core, "cp_roq_thresholds_1", CP_ROQ_THRESHOLDS_1, 0x40201b16);
	put(&adreno_core, "cp_mem_pool_size", CP_MEM_POOL_SIZE, 48);
	put(&adreno_core, "pc_dbg_eco_cntl", PC_DBG_ECO_CNTL, profile.primitive_fifo);
	put(&adreno_core, "cp_ahb_cntl", CP_AHB_CNTL, 1);
	put(&adreno_core, "rbbm_perfctr_cntl", RBBM_PERFCTR_CNTL, 1);
	put(&adreno_core, "rbbm_interface_hang_int_cntl", RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | profile.hang_cycles);
	put(&adreno_core, "uche_client_pf", UCHE_CLIENT_PF, 1u << 7 | 1);
	PE_parse_boot_argn("adreno_protect", &on, sizeof(on));
	if (on) {
		put(&adreno_core, "cp_protect_cntl", CP_PROTECT_CNTL, 1u << 3 | 1u << 1 | 1u << 0);
		for (unsigned i = 0; i < count; i++) {
			put(&adreno_core, "cp_protect", CP_PROTECT(i), protect[i]);
		}
	}
	put(&adreno_core, "rb_dbg_eco_cntl", RB_DBG_ECO_CNTL, 0x04100000);
}

/* kern.gpu_khz: the 3D core's clock as the core counts it (CP's counter 0 told to count every cycle, over 5 ms); 0: it is off.
 * Written, 1000000 * REGISTER's low 16 bits is not supported: reading only. */
static int
sysctl_gpu_khz SYSCTL_HANDLER_ARGS
{
	int khz = 0;

	(void)oidp; (void)arg1; (void)arg2;
	if (adreno_a610_ready()) {
		wr(adreno_core.base + GPU_WORD(0x0500), 1);             /* RBBM_PERFCTR_CNTL */
		wr(adreno_core.base + GPU_WORD(0x08d0), 0);             /* CP_PERFCTR_CP_SEL_0: PERF_CP_ALWAYS_COUNT */
		const uint32_t from = rd(adreno_core.base + GPU_WORD(0x0400));
		const uint32_t ticks = rd(adreno_core.base + GPU_WORD(CP_ALWAYS_ON_COUNTER));
		sleep_ms(5);
		const uint32_t to = rd(adreno_core.base + GPU_WORD(0x0400));
		const uint32_t passed = rd(adreno_core.base + GPU_WORD(CP_ALWAYS_ON_COUNTER)) - ticks;
		khz = passed != 0 ? (int)((uint64_t)(to - from) * 19200 / passed) : 0;
	}
	return sysctl_io_number(req, khz, sizeof(khz), NULL, NULL);
}
SYSCTL_PROC(_kern, OID_AUTO, gpu_khz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_gpu_khz, "I", "");

/* kern.soc_decidegrees: the hottest of the SoC's sensors, tenths of a degree (TSENS v2, dt tsens@4411000, status words from 0xa0) */
static int
sysctl_soc_decidegrees SYSCTL_HANDLER_ARGS
{
	static vm_offset_t tsens;
	int hottest = -1000;

	(void)oidp; (void)arg1; (void)arg2;
	if (tsens == 0) {
		tsens = ml_io_map(0x04411000, 0x1000);
	}
	for (unsigned i = 0; tsens != 0 && i < 16; i++) {
		const uint32_t w = rd(tsens + 0xa0 + 4 * i);
		const int t = (int)(w << 20) >> 20;
		if ((w >> 21 & 1) != 0 && t > hottest) {
			hottest = t;
		}
	}
	return sysctl_io_number(req, hottest, sizeof(hottest), NULL, NULL);
}
SYSCTL_PROC(_kern, OID_AUTO, soc_decidegrees, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_soc_decidegrees, "I", "");

/* how long GPU work waits for the panel to let its surface go while another frame is on its way there (30: as it was), how often
 * it went past 30 ms, how often it drew into the surface on the panel all the same, and old pictures shown (iokit/Kernel) */
extern uint32_t darwin_shown_wait_ms, darwin_shown_long, darwin_shown_late, darwin_stale_shown;
SYSCTL_UINT(_kern, OID_AUTO, shown_wait_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_shown_wait_ms, 0, "");
extern uint32_t darwin_push_server_ms;
SYSCTL_UINT(_kern, OID_AUTO, push_server_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_push_server_ms, 0, "");
SYSCTL_UINT(_kern, OID_AUTO, shown_long, CTLFLAG_RD | CTLFLAG_LOCKED, &darwin_shown_long, 0, "");
SYSCTL_UINT(_kern, OID_AUTO, shown_late, CTLFLAG_RD | CTLFLAG_LOCKED, &darwin_shown_late, 0, "");
SYSCTL_UINT(_kern, OID_AUTO, stale_shown, CTLFLAG_RD | CTLFLAG_LOCKED, &darwin_stale_shown, 0, "");

extern uint64_t darwin_a64emu_total(unsigned kind);
static int
sysctl_a64emu_total SYSCTL_HANDLER_ARGS
{
	uint64_t n[12];

	(void)oidp; (void)arg1; (void)arg2;
	for (unsigned i = 0; i < 12; i++) {
		n[i] = darwin_a64emu_total(i == 0 ? ~0u : i - 1);
	}
	return SYSCTL_OUT(req, n, sizeof(n));
}
SYSCTL_PROC(_kern, OID_AUTO, a64emu_total, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_a64emu_total, "Q", "");

/*
 * kern.os_log_mode: what the programs' logging does, the word libtrace reads in the commpage (boot-arg
 * atm_diagnostic_config): 0x400 nothing at all (os_log and signposts return at once), 0 as Apple's, 1 info, 3 debug. With
 * logd behind, a program that logs waits for it: SpringBoard's main thread 0.2 to 0.7 s at a time while the phone starts.
 */
extern uint32_t atm_get_diagnostic_config(void);
extern int atm_set_diagnostic_config(uint32_t);
static int
sysctl_os_log_mode SYSCTL_HANDLER_ARGS
{
	(void)arg1; (void)arg2;
	uint32_t mode = atm_get_diagnostic_config();
	const int error = sysctl_handle_int(oidp, &mode, 0, req);

	return error != 0 || req->newptr == USER_ADDR_NULL ? error : atm_set_diagnostic_config(mode) == 0 ? 0 : EINVAL;
}
SYSCTL_PROC(_kern, OID_AUTO, os_log_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_os_log_mode, "I", "");

/* the storage's waits (bsd/dev/board/ufshc.c) */
extern uint32_t hc_irq_spin_us, hc_irq_late;
SYSCTL_UINT(_kern, OID_AUTO, ufs_spin, CTLFLAG_RW | CTLFLAG_LOCKED, &hc_irq_spin_us, 0, "");
SYSCTL_UINT(_kern, OID_AUTO, ufs_late, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_irq_late, 0, "");

/* kern.kwaits: the long waits there were (osfmk/kern/sched_prim.c), 160 bytes each; anything written empties them */
extern uint8_t darwin_esperas[160 * 4096];
extern uint32_t _Atomic darwin_esperas_next;
extern uint32_t darwin_esperas_ms;
static int
sysctl_kwaits SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	const uint32_t n = darwin_esperas_next < 4096 ? darwin_esperas_next : 4096;
	const int error = SYSCTL_OUT(req, darwin_esperas, 160 * (size_t)n);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		bzero(darwin_esperas, sizeof(darwin_esperas));
		darwin_esperas_next = 0;
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, kwaits, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_kwaits, "S", "");
SYSCTL_UINT(_kern, OID_AUTO, kwaits_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_esperas_ms, 200, "");

/* kern.kprof: N empties the looks and starts them, one in N; 0 stops them; read, the looks there are (osfmk/arm64/sleh.c) */
extern uint8_t darwin_kprof[96 * 16384];
extern uint32_t _Atomic darwin_kprof_next;
extern int darwin_kprof_on;
extern uint32_t darwin_kprof_every;
static int
sysctl_kprof SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	const uint32_t n = darwin_kprof_next < 16384 ? darwin_kprof_next : 16384;
	int on, error = SYSCTL_OUT(req, darwin_kprof, 96 * (size_t)n);

	if (error == 0 && req->newptr != USER_ADDR_NULL && (error = SYSCTL_IN(req, &on, sizeof(on))) == 0) {
		darwin_kprof_on = 0;
		if (on != 0) {
			darwin_kprof_next = 0;
			darwin_kprof_every = (uint32_t)on;
			darwin_kprof_on = 1;
		}
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, kprof, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_kprof, "", "");

/* kern.a64emu_places: the table of darwin_a64emu_places (24 bytes each: pc, instruction, count, pid); a write empties it */
extern uint8_t darwin_a64emu_places[24 * 1024];
static int
sysctl_a64emu_places SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	const int error = SYSCTL_OUT(req, darwin_a64emu_places, sizeof(darwin_a64emu_places));
	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		bzero(darwin_a64emu_places, sizeof(darwin_a64emu_places));
	}
	return error;
}
SYSCTL_PROC(_kern, OID_AUTO, a64emu_places, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_a64emu_places, "", "");

/*
 * kern.reg (root; boot-arg peek=1, or it refuses): 8 bytes in, a register's physical address, and its word out; 16 bytes in,
 * the address and a word to write there first. For the memory controller's and the buses' settings, tried while it runs.
 */
static int
sysctl_reg SYSCTL_HANDLER_ARGS
{
	static uint64_t at;
	uint32_t peek = 0;
	uint64_t in[2] = { 0, 0 };

	(void)oidp; (void)arg1; (void)arg2;
	if (!PE_parse_boot_argn("peek", &peek, sizeof(peek)) || peek == 0) {
		return EPERM;
	}
	if (req->newptr != USER_ADDR_NULL) {
		if (req->newlen != 8 && req->newlen != 16) {
			return EINVAL;
		}
		const int error = SYSCTL_IN(req, in, req->newlen);
		if (error != 0) {
			return error;
		}
		at = in[0];
	}
	/* (registers alone: the SoC's lie under 1 GB, the memory over it) */
	if (at == 0 || at >= 0x40000000ull || (at & 3) != 0) {
		return EINVAL;
	}
	volatile uint32_t *page = (volatile uint32_t *)ml_io_map(at & ~0x3fffull, 0x4000);
	if (page == NULL) {
		return ENOMEM;
	}
	volatile uint32_t *word = &page[(at & 0x3fff) / 4];
	if (req->newptr != USER_ADDR_NULL && req->newlen == 16) {
		*word = (uint32_t)in[1];
		__builtin_arm_dsb(0xf);
	}
	uint32_t value = *word;
	return SYSCTL_OUT(req, &value, sizeof(value));
}
SYSCTL_PROC(_kern, OID_AUTO, reg, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_reg, "", "");

extern int topaz_ddr_vote(uint32_t khz);
static int
sysctl_ddr_vote SYSCTL_HANDLER_ARGS
{
	static int khz;
	const int error = sysctl_handle_int(oidp, &khz, 0, req);

	(void)arg1; (void)arg2;
	return error != 0 || req->newptr == USER_ADDR_NULL ? error : topaz_ddr_vote((uint32_t)khz) == 0 ? 0 : EIO;
}
SYSCTL_PROC(_kern, OID_AUTO, ddr_vote, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_ddr_vote, "I", "");

extern uint64_t _Atomic darwin_objc_pairs;
SYSCTL_QUAD(_kern, OID_AUTO, objc_pairs, CTLFLAG_RD | CTLFLAG_LOCKED, (uint64_t *)(uintptr_t)&darwin_objc_pairs,
    "objc_msgSend's cache hits made to test their IMP (a64emu.c)");
