/*
 * Redmi Note 7 (lavender, SDM660) Gold cluster CPU max clock scaling.
 *
 * Ported from lavender-ios16 (patches 0329 + 0333 + 0331):
 *   - Primary path: SDM660 Gold cluster (4x Kryo 260 Gold / Cortex-A73, APC1)
 *     OSM (0x179c2000) + CPRh (0x179c4000) open-loop frequency/voltage scaling
 *     up to 2208 MHz (2.21 GHz @ 1068 mV). XPU-protected saw4 (0x17812000) and
 *     efuse (0x00784000) are never accessed (0333 SError fix).
 *   - If TrustZone rejects SCM_IO_WRITE (0xC2000502) for APM crossover, the
 *     target caps safely at 1747.2 MHz (row 3, 868 mV, below APM threshold).
 *   - Fallback path (0331): if OSM is unavailable or fails to move the PLL
 *     above 1 GHz, directly switches the Gold PLL (0x17816000) to L=0x3a
 *     (1113.6 MHz, needs no voltage change over ABL's 0.700 V hand-off).
 *
 * Note on 4x Cortex-A53 Silver cores (cluster 0, MPIDR 0x000..0x003):
 *   Cortex-A53 silicon does not implement the ARMv8 16 KiB translation granule
 *   (ID_AA64MMFR0_EL1.TGran16 == 0). Because XNU 12377 / iOS 27 runs with
 *   16 KiB hardware page tables, Silver cores remain parked by silicon limit
 *   and performance comes from running all 4 Gold Cortex-A73 cores at max clock.
 *
 * Boot-args:
 *   sweetcpufreq=0           disable CPU clock boost (stay at ABL 600 MHz)
 *   sweetcpufreq=1           read-only diagnostic probe
 *   sweetcpufreq=1113..2208  target Gold frequency in MHz (default 2208 on lavender)
 *   sweetcpul=L              direct Gold PLL L-multiplier fallback (default 0x3a)
 */
#if defined(ARM64_BOARD_CONFIG_BCM2837)

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>

#include "board.h"
#include "kconfig.h"
#include "kernel.h"
#include "log.h"

#define LAV_RD(b, o) (*(volatile uint32_t *)((b) + (o)))
#define LAV_WR(b, o, v) do { \
	*(volatile uint32_t *)((b) + (o)) = (uint32_t)(v); \
	__asm__ volatile("dsb sy" ::: "memory"); \
} while (0)

static int
gold_rcg_update(volatile uint32_t *cmd)
{
	*cmd |= 1u;
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < 1000; i++) {
		if (!(*cmd & 1u)) {
			return 0;
		}
		delay(1);
	}
	return ETIMEDOUT;
}

extern bool lavender_spmi_boot_hook(void);

static void
gold_pll_fallback(uint32_t l)
{
	vm_offset_t pll, rcg;
	volatile uint32_t *p, *cmd, *cf;
	uint32_t oldl, mode, cfg;
	bool raised_v = lavender_spmi_boot_hook();
	uint32_t max_l = raised_v ? 0x5bu : 0x3au;	/* 0x5b = 1747.2 MHz when Gold rail >= 860 mV; else 1113.6 MHz */

	if (l == 0) {
		return;
	}
	if (l > max_l) {
		l = max_l;
	}
	pll = ml_io_map(0x17816000ull, 0x1000);
	rcg = ml_io_map(0x17811000ull, 0x1000);
	if (!pll || !rcg) {
		hakios_say("LAVENDER CPUFREQ: PLL fallback map failed\n");
		return;
	}
	p = (volatile uint32_t *)pll;
	cmd = (volatile uint32_t *)(rcg + 0x50);
	cf = (volatile uint32_t *)(rcg + 0x54);
	oldl = p[1] & 0xffu;
	mode = p[0];
	cfg = *cf;
	hakios_say("LAVENDER CPUFREQ: PLL fallback mode=%#x L=%#x rcg_cfg=%#x -> L=%#x (~%u MHz)\n",
	    mode, oldl, cfg, l, (l * 192u) / 10u);
	if (l <= oldl || (mode & 7u) != 7u) {
		return;
	}
	*cf = cfg & ~(7u << 8);
	__asm__ volatile("dsb sy" ::: "memory");
	if (gold_rcg_update(cmd) != 0) {
		*cf = cfg;
		__asm__ volatile("dsb sy" ::: "memory");
		(void)gold_rcg_update(cmd);
		hakios_say("LAVENDER CPUFREQ: PLL fallback RCG XO switch timed out\n");
		return;
	}
	p[0] = 0;
	p[1] = l;
	(void)p[1];
	p[0] = 2;
	delay(10);
	p[0] = 6;
	delay(75);
	p[0] = 7;
	delay(100);
	/* Source 3 = Gold PLL; ABL leaves source 4 (600 MHz GPLL0). */
	*cf = (cfg & ~(7u << 8)) | (3u << 8);
	__asm__ volatile("dsb sy" ::: "memory");
	(void)gold_rcg_update(cmd);
	hakios_say("LAVENDER CPUFREQ: PLL fallback done mode=%#x L=%#x (~%u MHz) rcg_cfg=%#x\n",
	    p[0], p[1] & 0xffu, ((p[1] & 0xffu) * 192u) / 10u, *cf);
}

void
lavender_cpufreq_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t req = 0u;	/* default safe direct Gold PLL (up to 1.75 GHz via SPMI rail check); OSM opt-in via sweetcpufreq= */
	uint32_t cpul = 0x5bu;	/* 1747.2 MHz if Gold rail >= 860 mV, else auto-capped to 0x3a (1113.6 MHz) */
	static bool done;

	if (board == NULL || strcmp(board->name, "lavender") != 0) {
		return;
	}
	if (done) {
		return;
	}
	done = true;

	(void)PE_parse_boot_argn("sweetcpufreq", &req, sizeof(req));
	(void)PE_parse_boot_argn("sweetcpul", &cpul, sizeof(cpul));
	if (req == 0) {
		if (cpul != 0) {
			gold_pll_fallback(cpul);
		} else {
			hakios_say("LAVENDER CPUFREQ: disabled (sweetcpufreq=0)\n");
		}
		return;
	}

	const vm_offset_t gcc_pa  = 0x00100000u;
	const vm_offset_t pll_pa  = 0x17816000u;
	const vm_offset_t osm_pa  = 0x179c2000u;	/* OSM base + cluster 1 (Gold) */
	const vm_offset_t cprh_pa = 0x179c4000u;	/* Gold cluster (APC1) CPRh */
	const vm_offset_t apcs_pa = 0x179d1000u;	/* APCS_COMMON (osm_clk_src) */

	vm_offset_t gcc_rbcpr = ml_io_map(gcc_pa + 0x48000u, 0x1000);
	vm_offset_t pll       = ml_io_map(pll_pa, 0x1000);
	vm_offset_t osm       = ml_io_map(osm_pa, 0x2000);
	vm_offset_t cprh      = ml_io_map(cprh_pa, 0x4000);
	vm_offset_t apcs      = ml_io_map(apcs_pa, 0x1000);
	if (!gcc_rbcpr || !pll || !osm || !cprh || !apcs) {
		hakios_say("LAVENDER CPUFREQ: ml_io_map failed\n");
		gold_pll_fallback(cpul ? cpul : 0x3au);
		return;
	}

	uint32_t pll_mode = LAV_RD(pll, 0x0);
	uint32_t pll_l    = LAV_RD(pll, 0x4);
	uint32_t osm_ver  = LAV_RD(osm, 0x0);
	uint32_t osm_en   = LAV_RD(osm, 0x1004);
	uint32_t osm_pst  = LAV_RD(osm, 0x1c00);
	uint32_t osm_des  = LAV_RD(osm, 0x1f10);
	uint32_t rbcpr_cb = LAV_RD(gcc_rbcpr, 0x008);
	uint32_t gpll0_cf = LAV_RD(gcc_rbcpr, 0x060);
	uint32_t osm_cf   = LAV_RD(apcs, 0x130);

	hakios_say("LAVENDER CPUFREQ: probe pll mode=%#x L=%u (~%u MHz) osm ver=%#x en=%#x pstate=%#x des=%u\n",
	    pll_mode, pll_l & 0xffu, ((pll_l & 0xffu) * 192u) / 10u, osm_ver, osm_en, osm_pst, osm_des);
	hakios_say("LAVENDER CPUFREQ: rbcpr=%#x gpll0_cfg=%#x osm_cfg=%#x\n", rbcpr_cb, gpll0_cf, osm_cf);
	if (req == 1u) {
		return;
	}

	/* Gold OPP table (perfcl-speedbin1-v0 from lavender DTB) */
	static const struct {
		uint32_t mhz;
		uint32_t freq_data;
		uint32_t override_data;
		uint32_t spare_data;
		uint32_t vc;
		uint32_t mv;
	} lut[7] = {
		{  300, 0x0004000fu, 0x01200020u, 1u, 0u,  724u },
		{ 1113, 0x0404003au, 0x052e002eu, 1u, 1u,  724u },
		{ 1401, 0x04040049u, 0x073a003au, 2u, 2u,  788u },
		{ 1747, 0x0404005bu, 0x09480048u, 2u, 3u,  868u },
		{ 1958, 0x04040066u, 0x0a510051u, 2u, 4u,  988u },
		{ 2150, 0x04040070u, 0x0b590059u, 2u, 5u,  988u },
		{ 2208, 0x04040073u, 0x0b5c005cu, 3u, 6u, 1068u },
	};
	uint32_t target = 6u;	/* 2208 MHz */
	if (req <= 6u) {
		target = req;
	} else if (req <= 1200u) {
		target = 1u;
	} else if (req <= 1500u) {
		target = 2u;
	} else if (req <= 1800u) {
		target = 3u;
	} else if (req <= 2000u) {
		target = 4u;
	} else if (req <= 2180u) {
		target = 5u;
	} else {
		target = 6u;
	}

	/* Step 1: Enable GCC_HMSS_RBCPR_CLK, ensure hmss_gpll0 = 300 MHz and osm_clk = 200 MHz */
	if (rbcpr_cb & 0x80000000u) {
		LAV_WR(gcc_rbcpr, 0x008, rbcpr_cb | 1u);
		for (int i = 0; i < 1000 && (LAV_RD(gcc_rbcpr, 0x008) & 0x80000000u); i++) {
			delay(1);
		}
	}
	if ((LAV_RD(gcc_rbcpr, 0x060) & 0x71fu) != 0x103u) {
		LAV_WR(gcc_rbcpr, 0x060, 0x103u);	/* GPLL0_OUT_MAIN / 2 = 300 MHz */
		LAV_WR(gcc_rbcpr, 0x05c, 1u);
		for (int i = 0; i < 1000 && (LAV_RD(gcc_rbcpr, 0x05c) & 1u); i++) {
			delay(1);
		}
	}
	if ((LAV_RD(apcs, 0x130) & 0x71fu) != 0x102u) {
		LAV_WR(apcs, 0x130, 0x102u);		/* hmss_gpll0 / 1.5 = 200 MHz */
		LAV_WR(apcs, 0x12c, 1u);
		for (int i = 0; i < 1000 && (LAV_RD(apcs, 0x12c) & 1u); i++) {
			delay(1);
		}
	}

	/* Step 2: Program Gold CPRh (0x179c4000) in open-loop mode with safe DTB ceiling voltages */
	static const uint32_t cprh_mv[8] = { 724u, 724u, 788u, 868u, 988u, 988u, 1068u, 872u };
	for (uint32_t i = 0; i < 8u; i++) {
		uint32_t steps = (cprh_mv[i] > 400u) ? ((cprh_mv[i] - 400u + 3u) / 4u) : 0u;
		if (steps > 255u) {
			steps = 255u;
		}
		uint32_t creg = (steps & 0xffu) | ((steps & 0xffu) << 8) | (1u << 29) | (1u << 30);
		LAV_WR(cprh, 0x3a00u + i * 4u, creg);
	}
	{
		uint32_t mac = LAV_RD(cprh, 0x7f8u);
		mac &= ~((0x1fu << 12) | (1u << 4) | (1u << 8) | (1u << 1) | (1u << 2));
		mac |= (4u << 12);			/* PMIC step = 4 mV, open-loop */
		LAV_WR(cprh, 0x7f8u, mac);
		LAV_WR(cprh, 0x7a4u, (1u << 5) | 1u);	/* SAW error step limit up=1 dn=1 */
		uint32_t tmr = LAV_RD(cprh, 0x7a8u);
		tmr = (tmr & ~(0x7ffu << 18)) | (34u << 18);
		LAV_WR(cprh, 0x7a8u, tmr);
		uint32_t hctl = LAV_RD(cprh, 0x3aa0u);
		hctl &= ~((0x3ffu << 1) | (0xffu << 17) | (0xfu << 25) | 1u);
		hctl |= (100u << 1) | (1u << 17) | (4u << 25) | 1u; /* base=400mV mult=4mV OSM_EN=1 */
		LAV_WR(cprh, 0x3aa0u, hctl);
		LAV_WR(cprh, 0x4u, LAV_RD(cprh, 0x4u) | 1u);	/* CPR_CTL LOOP_EN */
	}

	/* Step 3: Populate Gold OSM 40-entry HW LUT */
	for (uint32_t i = 0; i < 40u; i++) {
		uint32_t k = i < 7u ? i : 6u;
		uint32_t off = i * 0x20u;
		uint32_t vval = ((lut[k].vc & 0x3fu) << 16) | (lut[k].mv & 0xfffu);
		LAV_WR(osm, 0x1150u + off, i);
		LAV_WR(osm, 0x1154u + off, lut[k].freq_data);
		LAV_WR(osm, 0x1158u + off, vval);
		LAV_WR(osm, 0x115cu + off, lut[k].override_data);
		LAV_WR(osm, 0x1164u + off, lut[k].spare_data);
	}

	/* Step 4: Program APM crossover & MEM-ACC virtual corners via SCM_IO_WRITE (0xC2000502) */
	{
		const uint64_t apm_vc = 4u, apm_pre = 3u, apm_xover = 7u;
		LAV_WR(osm, 0x1048u, (uint32_t)apm_vc);
		static const struct { uint32_t reg_idx; uint32_t val; } scm_ops[] = {
			{ 72u, (uint32_t)apm_xover },
			{ 15u, (uint32_t)apm_vc },
			{ 31u, (uint32_t)apm_pre },
			{ 76u, 0x39u | ((uint32_t)apm_vc << 6) },
			{ 55u, 1u }, { 56u, 2u }, { 57u, 5u }, { 58u, 6u },
			{ 32u, 0x73u },
		};
		uint64_t scm_err = 0;
		for (unsigned s = 0; s < sizeof(scm_ops) / sizeof(scm_ops[0]); s++) {
			register uint64_t x0 __asm__("x0") = 0xc2000502ull;
			register uint64_t x1 __asm__("x1") = 2ull;
			register uint64_t x2 __asm__("x2") = (uint64_t)osm_pa + 0x300ull + (uint64_t)scm_ops[s].reg_idx * 4ull;
			register uint64_t x3 __asm__("x3") = scm_ops[s].val;
			register uint64_t x4 __asm__("x4") = 0;
			register uint64_t x5 __asm__("x5") = 0;
			register uint64_t x6 __asm__("x6") = 0;
			register uint64_t x7 __asm__("x7") = 0;
			__asm__ volatile("smc #0"
			    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
			    : : "memory");
			if (x0 != 0 && scm_err == 0) {
				scm_err = x0;
			}
		}
		if (scm_err != 0) {
			hakios_say("LAVENDER CPUFREQ: scm_io_write returned %#llx (capping target <= 1747 MHz)\n",
			    (unsigned long long)scm_err);
			if (target > 3u) {
				target = 3u;
			}
		}
	}

	/* Step 5: Enable OSM at row 1 (1113 MHz), then ramp smoothly to target */
	if (!(LAV_RD(osm, 0x1004u) & 1u)) {
		LAV_WR(osm, 0x1f10u, 1u);
		delay(10);
		LAV_WR(osm, 0x1004u, 1u);
		delay(50);
	}
	for (uint32_t step = 2u; step <= target; step++) {
		LAV_WR(osm, 0x1f10u, step);
		delay(250);
	}

	uint32_t new_l   = LAV_RD(pll, 0x4u) & 0xffu;
	uint32_t new_mhz = (new_l * 192u) / 10u;
	uint32_t new_pst = LAV_RD(osm, 0x1c00u);
	hakios_say("LAVENDER CPUFREQ: Gold target row %u (%u MHz @ %u mV) -> PLL L=%u (~%u MHz) pstate=%#x\n",
	    target, lut[target].mhz, lut[target].mv, new_l, new_mhz, new_pst);

	/* If OSM failed to raise Gold PLL above 1 GHz, apply safe 1113.6 MHz direct PLL bump. */
	if (new_mhz < 1000u) {
		gold_pll_fallback(cpul ? cpul : 0x3au);
	}
}

#else

void
lavender_cpufreq_init(void)
{
}

#endif /* ARM64_BOARD_CONFIG_BCM2837 */
