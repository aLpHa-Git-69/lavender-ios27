/*
 * Redmi Note 7 (lavender, SDM660) PM660/PM660L hardware buttons driver.
 *
 * Ported from lavender-ios16 (bsd/dev/sweet_keys.c, patches 0060 + 0201) and
 * wired into /dev/hakios-touch via hakios_touch_post().
 *
 * Hardware (SDM660 SPMI PMIC arbiter v3, DTB qcom,spmi@800f000):
 *   core   0x0800f000 (size 0x1000, APID->PPID table at +0x800, 512 APIDs)
 *   cnfg   0x0800a000 (owner table at +0x700 + 4*apid, EE 0 = apps)
 *   obsrvr 0x09400000 (per-APID stride 0x8000, EE 0)
 *
 * Keys:
 *   Power       : PM660 PON (PPID 0x008, reg 0x0810 bit 0 KPDPWR, active high)
 *                 -> HAKIOS_BUTTON_LOCK
 *   Volume Down : PM660 PON (PPID 0x008, reg 0x0810 bit 1 RESIN, active high)
 *                 -> HAKIOS_BUTTON_VOLUME_DOWN
 *   Volume Up   : PM660L GPIO7 (PPID 0x2c6, reg 0xc610 bit 0, active low)
 *                 -> HAKIOS_BUTTON_VOLUME_UP
 *
 * PMIC access is strictly READ ONLY: the only MMIO write issues EXT_READL on
 * an observer channel. No PMIC config, IRQ acknowledge, or reset writes exist.
 *
 * Runs automatically on board "lavender" unless disabled via sweetkeys=0 or
 * buttons=0.
 */
#if defined(ARM64_BOARD_CONFIG_BCM2837)

#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "board.h"
#include "kconfig.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

#define KEYS_CORE_PA		0x0800f000u
#define KEYS_CHNLS_PA		0x08400000u
#define KEYS_OBS_PA		0x09400000u
#define KEYS_CNFG_PA		0x0800a000u
#define KEYS_APID_MAP		0x800u		/* arbiter v2/v3 */
#define KEYS_CORE_SIZE		0x1000u		/* table ends at 0xffc */
#define KEYS_OBS_STRIDE		0x8000u		/* per APID, EE 0 */
#define KEYS_MAX_APIDS		512u
#define KEYS_ARB_MIN		0x20000000u	/* v2 */
#define KEYS_ARB_END		0x50000000u	/* v5+ uses another layout */

#define KEYS_PON_PPID		0x008u		/* PM660 SID 0, peripheral 0x08 */
#define KEYS_GPIO_PPID		0x2c6u		/* PM660L SID 2, peripheral 0xc6 (GPIO7) */
#define KEYS_NAME		"PM660L GPIO7"

#define KEYS_PON_RT		0x0810u
#define KEYS_GPIO_RT		(((KEYS_GPIO_PPID & 0xffu) << 8) | 0x10u)
#define KEYS_GPIO_SUBTYPE	(((KEYS_GPIO_PPID & 0xffu) << 8) | 0x05u)
#define KEYS_GPIO_MODE		(((KEYS_GPIO_PPID & 0xffu) << 8) | 0x40u)
#define KEYS_GPIO_EN		(((KEYS_GPIO_PPID & 0xffu) << 8) | 0x46u)
#define KEYS_NO_APID		0xffffu

static vm_offset_t keys_core, keys_cnfg;
static vm_offset_t keys_pon_chan, keys_gpio_chan;
static uint16_t keys_pon_apid = KEYS_NO_APID, keys_gpio_apid = KEYS_NO_APID;
static uint32_t keys_version, keys_last_status;
static bool keys_started;

static uint32_t
keys_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);

	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

/* An arbiter can map one PPID more than once; prefer the apps-owned (EE 0) entry. */
static uint16_t
keys_find_apid(uint16_t ppid, uint32_t count)
{
	uint16_t found = KEYS_NO_APID;

	for (uint32_t i = 0; i < count; ++i) {
		uint32_t map = keys_rd(keys_core, KEYS_APID_MAP + 4u * i);

		if (map == 0 || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		uint32_t owner = keys_rd(keys_cnfg, 0x700u + 4u * i) & 7u;

		if (found == KEYS_NO_APID || owner == 0) {
			found = (uint16_t)i;
		}
	}
	return found;
}

static vm_offset_t
keys_map_chan(uint16_t apid)
{
	if (apid == KEYS_NO_APID) {
		return 0;
	}
	return ml_io_map(KEYS_OBS_PA + KEYS_OBS_STRIDE * apid, 0x1000);
}

static bool
keys_read(vm_offset_t chan, uint16_t addr, uint8_t *out)
{
	if (chan == 0) {
		return false;
	}
	uint32_t cmd = (1u << 27) | ((uint32_t)(addr & 0xffu) << 4);

	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)chan = cmd;	/* EXT_READL, 1 byte */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000u; ++i) {
		keys_last_status = keys_rd(chan, 0x08u);
		if (keys_last_status & 1u) {
			if (keys_last_status & 0x0eu) {
				return false;
			}
			*out = (uint8_t)keys_rd(chan, 0x18u);
			return true;
		}
		spin_us(1);
	}
	return false;
}

static void lavender_battery_poll(bool log_always);
static bool lavender_rtc_init_once(void);
bool lavender_rtc_boot_seconds(uint32_t *out);

static void
lavender_keys_thread(__unused void *arg, __unused wait_result_t result)
{
	static const uint32_t btn_id[3] = {
		HAKIOS_BUTTON_LOCK,
		HAKIOS_BUTTON_VOLUME_UP,
		HAKIOS_BUTTON_VOLUME_DOWN,
	};
	static const char *const btn_name[3] = {
		"power", "vol+", "vol-",
	};
	int state[3] = { 0, 0, 0 };
	unsigned errors = 0, bat_ticks = 0;

	thread_set_thread_name(current_thread(), "lavender-keys");

	for (;;) {
		uint8_t pon = 0, gpio = 0;
		bool pok = keys_read(keys_pon_chan, KEYS_PON_RT, &pon);
		bool gok = keys_read(keys_gpio_chan, KEYS_GPIO_RT, &gpio);
		/* 0: power (KPDPWR), 1: vol+ (PM660L GPIO7, active low), 2: vol- (RESIN) */
		int now[3] = { !!(pon & 1u), !(gpio & 1u), !!(pon & 2u) };

		if (!pok || (keys_gpio_chan != 0 && !gok)) {
			if ((errors++ % 250u) == 0) {
				hakios_say("LAVENDER KEYS: read error pon-ok=%d gpio-ok=%d arb-status=%#x\n",
				    pok ? 1 : 0, gok ? 1 : 0, keys_last_status);
			}
		} else {
			errors = 0;
		}

		for (int k = 0; k < 3; ++k) {
			if ((k == 1 ? gok : pok) && now[k] != state[k]) {
				state[k] = now[k];
				hakios_say("LAVENDER KEYS: %s %s (pon=%#x gpio-rt=%#x)\n",
				    btn_name[k], state[k] ? "down" : "up", pon, gpio);
				hakios_touch_post(state[k] ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP,
				    btn_id[k], 0, 0);
			}
		}
		if (++bat_ticks >= 250u) {
			bat_ticks = 0;
			lavender_battery_poll(false);
		}
		sleep_ms(20);
	}
}

void
lavender_keys_init(void)
{
	const struct hakios_board *board = hakios_board();
	int enabled = 1, btns = 1;
	uint8_t pon = 0, gpio = 0, mode = 0, en = 0, subtype = 0;
	bool pok, gok, mok, eok, sok;
	unsigned dir;
	thread_t thread;
	kern_return_t kr;

	if (board == NULL || strcmp(board->name, "lavender") != 0) {
		return;
	}
	if (keys_started) {
		return;
	}
	if (PE_parse_boot_argn("sweetkeys", &enabled, sizeof(enabled)) && !enabled) {
		hakios_say("LAVENDER KEYS: disabled (sweetkeys=0)\n");
		return;
	}
	if (PE_parse_boot_argn("buttons", &btns, sizeof(btns)) && !btns) {
		hakios_say("LAVENDER KEYS: disabled (buttons=0)\n");
		return;
	}
	keys_started = true;

	keys_core = ml_io_map(KEYS_CORE_PA, KEYS_CORE_SIZE);
	keys_cnfg = ml_io_map(KEYS_CNFG_PA, 0x1000);
	if (keys_core == 0 || keys_cnfg == 0) {
		hakios_say("LAVENDER KEYS: MMIO mapping failed\n");
		return;
	}

	keys_version = keys_rd(keys_core, 0);
	if (keys_version < KEYS_ARB_MIN || keys_version >= KEYS_ARB_END) {
		hakios_say("LAVENDER KEYS: unsupported arbiter version=%#x\n", keys_version);
		return;
	}

	keys_pon_apid = keys_find_apid(KEYS_PON_PPID, KEYS_MAX_APIDS);
	keys_gpio_apid = keys_find_apid(KEYS_GPIO_PPID, KEYS_MAX_APIDS);
	keys_pon_chan = keys_map_chan(keys_pon_apid);
	keys_gpio_chan = keys_map_chan(keys_gpio_apid);

	pok = keys_read(keys_pon_chan, KEYS_PON_RT, &pon);
	gok = keys_read(keys_gpio_chan, KEYS_GPIO_RT, &gpio);
	mok = keys_read(keys_gpio_chan, KEYS_GPIO_MODE, &mode);
	eok = keys_read(keys_gpio_chan, KEYS_GPIO_EN, &en);
	sok = keys_read(keys_gpio_chan, KEYS_GPIO_SUBTYPE, &subtype);

	hakios_say("LAVENDER KEYS: arb=%#x apids=%u pon-apid=%u gpio-apid=%u (%s) "
	    "pon=%#x/%d gpio=%#x/%d mode=%#x/%d en=%#x/%d subtype=%#x/%d\n",
	    keys_version, KEYS_MAX_APIDS, keys_pon_apid, keys_gpio_apid, KEYS_NAME,
	    pon, pok ? 1 : 0, gpio, gok ? 1 : 0, mode, mok ? 1 : 0,
	    en, eok ? 1 : 0, subtype, sok ? 1 : 0);

	/* GPIO configuration belongs to firmware. Diagnose, never repair it here. */
	dir = (subtype >= 0x10u && subtype <= 0x13u) ? (mode & 3u) : ((mode >> 4) & 7u);
	if (!eok || !mok || !sok || !(en & 0x80u) || (dir != 0u && dir != 2u)) {
		hakios_say("LAVENDER KEYS: %s not confirmed enabled as input; volume-up withheld\n",
		    KEYS_NAME);
		keys_gpio_apid = KEYS_NO_APID;
		keys_gpio_chan = 0;
	}
	if (!pok && !gok) {
		hakios_say("LAVENDER KEYS: no readable keys; polling retained for recovery\n");
	}

	kr = kernel_thread_start(lavender_keys_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		hakios_say("LAVENDER KEYS: kernel_thread_start failed %d\n", kr);
	}
}

/*
 * PM660L WLED4 hardware backlight over SPMI arbiter v3 (PPID 0x3d8 ctrl, 0x3d9 sink),
 * ported from lavender-ios16 patch 0336.
 */
static vm_offset_t wled_ctrl_rd, wled_ctrl_wr;
static vm_offset_t wled_sink_rd, wled_sink_wr;
static uint8_t wled_sink_mask = 0x0fu;
static bool wled_inited, wled_ok;

bool lavender_wled_init(void);
bool lavender_wled_set_brightness(uint32_t level);
bool lavender_wled_set_on(bool on);
bool lavender_spmi_boot_hook(void);

static vm_offset_t
keys_map_wr_chan(uint16_t apid)
{
	if (apid == KEYS_NO_APID) {
		return 0;
	}
	return ml_io_map(KEYS_CHNLS_PA + KEYS_OBS_STRIDE * apid, 0x1000);
}

static bool
keys_write(vm_offset_t chan, uint16_t addr, uint8_t val)
{
	if (chan == 0) {
		return false;
	}
	uint32_t cmd = (0u << 27) | ((uint32_t)(addr & 0xffu) << 4); /* EXT_WRITEL, 1 byte */
	*(volatile uint32_t *)(chan + 0x10u) = (uint32_t)val;        /* PMIC_ARB_WDATA0 */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)chan = cmd;
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000u; ++i) {
		uint32_t st = keys_rd(chan, 0x08u);
		if (st & 1u) {
			return (st & 0x0eu) == 0;
		}
		spin_us(1);
	}
	return false;
}

static bool
lavender_spmi_ensure(void)
{
	if (keys_core == 0) {
		keys_core = ml_io_map(KEYS_CORE_PA, KEYS_CORE_SIZE);
		keys_cnfg = ml_io_map(KEYS_CNFG_PA, 0x1000);
	}
	if (keys_core == 0 || keys_cnfg == 0) {
		return false;
	}
	uint32_t version = keys_rd(keys_core, 0);
	return version >= KEYS_ARB_MIN && version < KEYS_ARB_END;
}

bool
lavender_wled_init(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || strcmp(board->name, "lavender") != 0) {
		return false;
	}
	if (wled_inited) {
		return wled_ok;
	}
	wled_inited = true;
	if (!lavender_spmi_ensure()) {
		return false;
	}
	uint16_t capid = keys_find_apid(0x3d8u, KEYS_MAX_APIDS);
	uint16_t sapid = keys_find_apid(0x3d9u, KEYS_MAX_APIDS);
	if (capid == KEYS_NO_APID || sapid == KEYS_NO_APID) {
		hakios_say("LAVENDER WLED: APID not found (ctrl=%#x sink=%#x)\n", capid, sapid);
		return false;
	}
	wled_ctrl_rd = keys_map_chan(capid);
	wled_ctrl_wr = keys_map_wr_chan(capid);
	wled_sink_rd = keys_map_chan(sapid);
	wled_sink_wr = keys_map_wr_chan(sapid);
	if (!wled_ctrl_rd || !wled_ctrl_wr || !wled_sink_rd || !wled_sink_wr) {
		return false;
	}
	uint8_t en = 0, sink = 0;
	(void)keys_read(wled_ctrl_rd, 0x46u, &en);
	if (keys_read(wled_sink_rd, 0x46u, &sink) && (sink >> 4) != 0) {
		wled_sink_mask = (uint8_t)(sink >> 4);
	}
	hakios_say("LAVENDER WLED: PM660L ctrl apid=%u (en=%#x) sink apid=%u (curr=%#x mask=%#x)\n",
	    capid, en, sapid, sink, wled_sink_mask);
	wled_ok = true;
	return true;
}

bool
lavender_wled_set_brightness(uint32_t level)
{
	if (!wled_ok && !lavender_wled_init()) {
		return false;
	}
	if (level > 4095u) {
		level = 4095u;
	}
	if (level > 0u && level < 16u) {
		level = 16u;
	}
	bool ok = true;
	for (uint32_t s = 0; s < 4u; s++) {
		if (!(wled_sink_mask & (1u << s))) {
			continue;
		}
		uint16_t base = (uint16_t)(0x50u + s * 0x10u);
		ok = keys_write(wled_sink_wr, (uint16_t)(base + 7u), (uint8_t)(level & 0xffu)) && ok;
		ok = keys_write(wled_sink_wr, (uint16_t)(base + 8u), (uint8_t)((level >> 8) & 0x0fu)) && ok;
	}
	ok = keys_write(wled_sink_wr, 0x47u, wled_sink_mask) && ok;
	spin_us(100);
	ok = keys_write(wled_sink_wr, 0x47u, 0x00u) && ok;
	return ok;
}

bool
lavender_wled_set_on(bool on)
{
	if (!wled_ok && !lavender_wled_init()) {
		return false;
	}
	uint8_t en = 0;
	if (!keys_read(wled_ctrl_rd, 0x46u, &en)) {
		return false;
	}
	en = on ? (uint8_t)(en | 0x80u) : (uint8_t)(en & ~0x80u);
	return keys_write(wled_ctrl_wr, 0x46u, en);
}

/*
 * 0336/0337/0339: PM660 SMPS rail probe & safe voltage check for Gold PLL boost
 * (unlocks 1.75 GHz L=0x5b when Gold rail is already >= 860 mV or raised to 868 mV).
 */
bool
lavender_spmi_boot_hook(void)
{
	uint32_t spmi_dump = 1, cpuv = 868, cpupp = 0x117u; /* PM660 S2 = APC1 Gold rail */
	(void)PE_parse_boot_argn("sweetspmi", &spmi_dump, sizeof(spmi_dump));
	(void)PE_parse_boot_argn("sweetcpuv", &cpuv, sizeof(cpuv));
	(void)PE_parse_boot_argn("sweetcpupp", &cpupp, sizeof(cpupp));
	if (!lavender_spmi_ensure()) {
		hakios_say("LAVENDER SPMI: arbiter unavailable\n");
		return false;
	}
	(void)lavender_rtc_init_once();
	lavender_battery_poll(true);
	if (spmi_dump) {
		static const uint16_t ppids[] = { 0x114u, 0x117u, 0x11au, 0x11du, 0x120u, 0x123u, 0x3d8u, 0x3d9u };
		for (unsigned k = 0; k < sizeof(ppids) / sizeof(ppids[0]); k++) {
			uint16_t apid = keys_find_apid(ppids[k], KEYS_MAX_APIDS);
			if (apid == KEYS_NO_APID) {
				continue;
			}
			vm_offset_t ch = keys_map_chan(apid);
			uint8_t typ = 0, sub = 0, vlo = 0, vhi = 0, en = 0;
			(void)keys_read(ch, 0x04u, &typ);
			(void)keys_read(ch, 0x05u, &sub);
			(void)keys_read(ch, 0x40u, &vlo);
			(void)keys_read(ch, 0x41u, &vhi);
			(void)keys_read(ch, 0x46u, &en);
			uint32_t mv = (uint32_t)vlo | ((uint32_t)vhi << 8);
			hakios_say("LAVENDER SPMI: ppid=%#05x apid=%u type=%#04x/%#04x vset=%u mV en=%#04x\n",
			    ppids[k], apid, typ, sub, mv, en);
		}
	}
	if (cpuv >= 700u && cpuv <= 868u && cpupp >= 0x114u && cpupp <= 0x123u) {
		uint16_t apid = keys_find_apid((uint16_t)cpupp, KEYS_MAX_APIDS);
		if (apid != KEYS_NO_APID) {
			vm_offset_t rdch = keys_map_chan(apid);
			vm_offset_t wrch = keys_map_wr_chan(apid);
			uint8_t vlo = 0, vhi = 0;
			(void)keys_read(rdch, 0x40u, &vlo);
			(void)keys_read(rdch, 0x41u, &vhi);
			uint32_t old_mv = (uint32_t)vlo | ((uint32_t)vhi << 8);
			bool wok = false;
			uint32_t new_mv = old_mv;
			if (old_mv < cpuv - 8u) {
				wok = keys_write(wrch, 0x40u, (uint8_t)(cpuv & 0xffu)) &&
				    keys_write(wrch, 0x41u, (uint8_t)((cpuv >> 8) & 0xffu));
				spin_us(1000);
				uint8_t nlo = 0, nhi = 0;
				(void)keys_read(rdch, 0x40u, &nlo);
				(void)keys_read(rdch, 0x41u, &nhi);
				new_mv = (uint32_t)nlo | ((uint32_t)nhi << 8);
			}
			hakios_say("LAVENDER SPMI: cpu rail %#05x (apid=%u) %u -> %u mV (req %u, wr=%d)\n",
			    cpupp, apid, old_mv, new_mv, cpuv, wok ? 1 : 0);
			return new_mv >= cpuv - 8u;
		}
	}
	return false;
}

/*
 * PM660 RTC (PPID 0x060, RTC_RW @ 0x6000) + PM660 FG Gen3 / SMB2 Battery (read-only SPMI).
 * Publishes hw.rtc_seconds for init/clock_rtc() and kern.hakios.battery_* for SpringBoard.
 */
#define LAV_RTC_PPID        0x060u
#define LAV_RTC_CTRL        0x46u
#define LAV_RTC_ENABLE      0x80u
#define LAV_RTC_RDATA0      0x48u

static bool lav_rtc_tried, lav_rtc_ok;
static uint32_t lav_rtc_boot_sec;
static uint64_t lav_rtc_boot_abs;

static bool
lavender_rtc_init_once(void)
{
	if (lav_rtc_tried) {
		return lav_rtc_ok;
	}
	lav_rtc_tried = true;
	if (!lavender_spmi_ensure()) {
		return false;
	}
	uint16_t apid = keys_find_apid(LAV_RTC_PPID, KEYS_MAX_APIDS);
	vm_offset_t ch = keys_map_chan(apid);
	uint8_t ctrl = 0, typ = 0, sub = 0;
	if (ch == 0 || !keys_read(ch, 0x04u, &typ) || !keys_read(ch, 0x05u, &sub) || !keys_read(ch, LAV_RTC_CTRL, &ctrl)) {
		hakios_say("LAVENDER RTC: PM660 rtc@6000 unreadable (apid=%u)\n", apid);
		return false;
	}
	for (int attempt = 0; attempt < 3; attempt++) {
		uint8_t b[4], again = 0;
		bool ok = true;
		for (int i = 0; i < 4; i++) {
			ok = ok && keys_read(ch, (uint16_t)(LAV_RTC_RDATA0 + i), &b[i]);
		}
		ok = ok && keys_read(ch, LAV_RTC_RDATA0, &again);
		if (!ok) {
			return false;
		}
		if (again >= b[0] || attempt == 2) {
			lav_rtc_boot_sec = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
			    ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
			lav_rtc_boot_abs = mach_absolute_time();
			lav_rtc_ok = (ctrl & LAV_RTC_ENABLE) != 0;
			hakios_say("LAVENDER RTC: PM660 apid=%u type=%#x/%#x ctrl=%#x raw=%u s\n",
			    apid, typ, sub, ctrl, lav_rtc_boot_sec);
			return lav_rtc_ok;
		}
	}
	return false;
}

bool
lavender_rtc_boot_seconds(uint32_t *out)
{
	if (!lavender_rtc_init_once() || out == NULL) {
		return false;
	}
	*out = lav_rtc_boot_sec;
	return true;
}

#if !CONFIG_QCOM_RTC
static int
lavender_sysctl_rtc_seconds SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t since = 0, value;

	if (!lav_rtc_ok) {
		return ENOENT;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - lav_rtc_boot_abs, &since);
	value = (uint64_t)lav_rtc_boot_sec + since / NSEC_PER_SEC;
	return SYSCTL_OUT(req, &value, sizeof(value));
}

SYSCTL_PROC(_hw, OID_AUTO, rtc_seconds, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    lavender_sysctl_rtc_seconds, "Q", "PM660 real-time clock seconds counter");
#endif

#if !CONFIG_BATTERY_FROM_LOADER
static int lav_bat_soc = -1, lav_bat_mv = -1, lav_bat_ma = 0, lav_bat_temp_c = 25;
static int lav_bat_present = 1, lav_bat_usb = 0, lav_bat_charging = 0;
static int lav_bat_soc_est = 0, lav_bat_action = -1;

SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the values HakiOS' drivers keep");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_soc, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_ma, 0, "battery current in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_temp_c, 0, "battery temperature in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_present, 0, "1 if a battery is present");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_usb, 0, "1 if a USB charger is attached");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_charging, 0, "1 while charging");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_soc_est, 0, "1 if SOC was estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &lav_bat_action, 0, "charger status register");
#endif

static void
lavender_battery_poll(bool log_always)
{
#if !CONFIG_BATTERY_FROM_LOADER
	static bool mapped;
	static vm_offset_t ch_soc, ch_info, ch_chgr, ch_usbin;
	static int last_soc = -2, last_usb = -1, last_chg = -1;

	if (!lavender_spmi_ensure()) {
		return;
	}
	if (!mapped) {
		mapped = true;
		ch_soc = keys_map_chan(keys_find_apid(0x040u, KEYS_MAX_APIDS));   /* PM660 FG_BATT_SOC @ 0x4000 */
		ch_info = keys_map_chan(keys_find_apid(0x041u, KEYS_MAX_APIDS));  /* PM660 FG_BATT_INFO @ 0x4100 */
		ch_chgr = keys_map_chan(keys_find_apid(0x010u, KEYS_MAX_APIDS));  /* PM660 SCHG_CHGR @ 0x1000 */
		ch_usbin = keys_map_chan(keys_find_apid(0x013u, KEYS_MAX_APIDS)); /* PM660 SCHG_USBIN @ 0x1300 */
	}
	uint8_t raw_soc = 0, chg1 = 0, usbin_rt = 0;
	uint8_t v_lo = 0, v_hi = 0, i_lo = 0, i_hi = 0, t_lo = 0, t_hi = 0;
	int soc = lav_bat_soc, mv = lav_bat_mv, ma = lav_bat_ma, tc = lav_bat_temp_c;
	int usb = lav_bat_usb, chg = lav_bat_charging;

	if (ch_soc != 0 && keys_read(ch_soc, 0x09u, &raw_soc)) {
		soc = (int)(((uint32_t)raw_soc * 100u + 127u) / 255u);
		if (soc > 100) {
			soc = 100;
		}
	}
	if (ch_info != 0 && keys_read(ch_info, 0xa0u, &v_lo) && keys_read(ch_info, 0xa1u, &v_hi)) {
		uint32_t vraw = (uint32_t)v_lo | ((uint32_t)v_hi << 8);
		int v = (int)(((uint64_t)vraw * 122070ULL) / 1000000ULL);
		if (v >= 2500 && v <= 5000) {
			mv = v;
		}
	}
	if (ch_info != 0 && keys_read(ch_info, 0xa2u, &i_lo) && keys_read(ch_info, 0xa3u, &i_hi)) {
		int16_t iraw = (int16_t)((uint16_t)i_lo | ((uint16_t)i_hi << 8));
		ma = (int)(((int64_t)iraw * 488281LL) / 1000000LL);
	}
	if (ch_info != 0 && keys_read(ch_info, 0x50u, &t_lo) && keys_read(ch_info, 0x51u, &t_hi)) {
		uint32_t traw = (uint32_t)t_lo | ((uint32_t)t_hi << 8);
		int t = (int)(traw / 4u) - 273;
		if (t >= -20 && t <= 80) {
			tc = t;
		}
	}
	if (ch_usbin != 0 && keys_read(ch_usbin, 0x10u, &usbin_rt)) {
		usb = (usbin_rt & 0x10u) != 0 ? 1 : 0;
	}
	if (ch_chgr != 0 && keys_read(ch_chgr, 0x06u, &chg1)) {
		uint8_t st = chg1 & 0x07u;
		chg = (st >= 1u && st <= 4u) ? 1 : 0;
		lav_bat_action = (int)st;
	}
	lav_bat_soc = soc;
	lav_bat_mv = mv;
	lav_bat_ma = ma;
	lav_bat_temp_c = tc;
	lav_bat_present = 1;
	lav_bat_usb = usb;
	lav_bat_charging = chg;
	if (log_always || soc != last_soc || usb != last_usb || chg != last_chg) {
		last_soc = soc;
		last_usb = usb;
		last_chg = chg;
		hakios_say("LAVENDER BAT: soc=%d%% vbat=%dmV ibat=%dmA temp=%dC usb=%d chg=%d (raw soc=%#x chg1=%#x usbin=%#x)\n",
		    soc, mv, ma, tc, usb, chg, raw_soc, chg1, usbin_rt);
	}
#else
	(void)log_always;
#endif
}

#else

void
lavender_keys_init(void)
{
}

bool lavender_wled_init(void);
bool lavender_wled_set_brightness(uint32_t level);
bool lavender_wled_set_on(bool on);
bool lavender_spmi_boot_hook(void);
bool lavender_rtc_boot_seconds(uint32_t *out);

bool lavender_rtc_boot_seconds(__unused uint32_t *out) { return false; }

bool lavender_wled_init(void) { return false; }
bool lavender_wled_set_brightness(__unused uint32_t level) { return false; }
bool lavender_wled_set_on(__unused bool on) { return false; }
bool lavender_spmi_boot_hook(void) { return false; }

#endif /* ARM64_BOARD_CONFIG_BCM2837 */
