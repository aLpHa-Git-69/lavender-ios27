/*
 * Redmi Note 7 (lavender, SDM660) Novatek NT36xxx touchscreen driver.
 *
 * Ported from lavender-ios16 (drivers/touch/santoni_touch.c, patches through 0338)
 * and wired into HakiOS /dev/hakios-touch via hakios_touch_post().
 *
 * Hardware (SDM660 TLMM @ 0x03000000):
 *   SOUTH tile (+0x100000): SDA = GPIO 2, SCL = GPIO 3 (blsp_i2c1, bit-banged)
 *   NORTH tile (+0x900000): RST = GPIO 66, IRQ = GPIO 67 (active-low)
 *
 * Novatek NT36672A answers at 0x01 when running firmware or at 0x62 in
 * bootloader mode (booted into firmware with command 0x00 0x69). Unrelated
 * devices on the same bus (e.g. 0x30 on replacement panels) are skipped.
 *
 * Coordinates from NVT FWINFO (xdata 0x21C00 + 0x78, typically 1080x2340) are
 * normalized to 0..65535 and posted as HAKIOS_TOUCH_DOWN / MOVE / UP events.
 *
 * Runs automatically on board "lavender" unless disabled via sweetouchi2c=0 or
 * touchscreen=0.
 *
 * Boot-args:
 *   sweetouchi2c=0    disable lavender touch driver
 *   touchscreen=0     disable touch driver
 *   sweetouchreset=1  pulse GPIO 66 reset low 20 ms, high 250 ms before scan
 *   sweetouchwait=N   optional post-probe diagnostic hold in seconds (default 0)
 *   sweetouchidle=N   idle poll interval in ms when irq_gate=0 (default 25)
 *   sweetouchirq=0/1  gate idle I2C reads on IRQ GPIO 67 low (default 1)
 *   sweetouchpp=0/1   push-pull SCL on Novatek (default 1 for 0x01/0x62)
 *   sweetouchus=N     bit-bang half-bit time in us (default 10, ~50 kHz)
 *   sweetouchdelay=N  re-pulse reset and reinit N seconds after boot
 *   touch_flip=N      bit 0 flips X, bit 1 flips Y (default 0)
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
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/pmap.h>

#include "board.h"
#include "kconfig.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

#define LAVENDER_TLMM_BASE	0x03000000ULL	/* vendor DTS: pinctrl@03000000 */
#define LAVENDER_TLMM_SOUTH	0x00100000u	/* GPIO 0..15 */
#define LAVENDER_TLMM_NORTH	0x00900000u	/* GPIO 66..67 */

#define TLMM_REG_SIZE		0x1000u
#define TLMM_CTRL		0x000u
#define TLMM_IO			0x004u
#define TLMM_OE			(1u << 9)

#define LAVENDER_SDA		2u
#define LAVENDER_SCL		3u
#define LAVENDER_RST		66u
#define LAVENDER_IRQ		67u

#define TOUCH_I2C_DELAY_US	10u	/* half a bit, ~50 kHz */
#define TOUCH_LINE_WAIT_US	2000

#define NVT_XDATA_BUF		0x21C00u
#define NVT_XDATA_FWINFO	0x78u

#define DSX_ADDR		0x20u

static inline uint32_t
tlmm_rd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;

	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void
tlmm_wr(vm_offset_t addr, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)addr = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

struct touch_pin {
	vm_offset_t cfg;
	vm_offset_t io;
	uint32_t idle;		/* CTRL with mux=gpio, pull-up, OE=0 */
};

static struct touch_pin touch_sda, touch_scl, touch_irq;
static int touch_irq_ready;
static int touch_probe_done;
static int touch_thread_started;
static vm_offset_t touch_north;
static uint8_t touch_fw_addr;
static uint32_t touch_max_x, touch_max_y;
static uint32_t touch_flip;

static uint64_t touch_abs_per_us;
static uint32_t touch_half_bit_us = TOUCH_I2C_DELAY_US;
static int touch_scl_pushpull;
static uint32_t touch_rise_us, touch_rise_n;

static uint32_t
pin_gpio(vm_offset_t ctl)
{
	uint32_t v = tlmm_rd(ctl);

	v &= ~(0xfu << 2);	/* mux 0: plain GPIO, not blsp_i2c1 */
	v &= ~(3u << 0);
	v |= (3u << 0);		/* internal pull-up */
	v &= ~(7u << 6);
	v |= (3u << 6);		/* drive strength 3 (8 mA) */
	v &= ~TLMM_OE;		/* start as input */
	tlmm_wr(ctl, v);
	return v;
}

static void
pin_setup(struct touch_pin *p, vm_offset_t tile, unsigned pin)
{
	p->cfg = tile + TLMM_REG_SIZE * pin;
	p->io = p->cfg + (TLMM_IO - TLMM_CTRL);
	p->idle = pin_gpio(p->cfg);
}

static void
pin_out(struct touch_pin *p, int value)
{
	uint32_t io = tlmm_rd(p->io);

	/* Value first, then output enable: no glitch on the bus. */
	io = (io & ~(1u << 1)) | (value ? (1u << 1) : 0u);
	tlmm_wr(p->io, io);
	tlmm_wr(p->cfg, p->idle | TLMM_OE);
}

static void
pin_in(struct touch_pin *p)
{
	tlmm_wr(p->cfg, p->idle);
}

static int
pin_read(struct touch_pin *p)
{
	return (tlmm_rd(p->io) & 1u) != 0;
}

static void
touch_timebase_init(void)
{
	if (touch_abs_per_us == 0) {
		uint64_t t = 0;

		nanoseconds_to_absolutetime(1000, &t);
		touch_abs_per_us = t ? t : 1;
	}
}

static void
touch_spin_us(uint32_t us)
{
	uint64_t end;

	touch_timebase_init();
	end = mach_absolute_time() + touch_abs_per_us * us;
	while (mach_absolute_time() < end) {
		__asm__ volatile("yield");
	}
}

static uint64_t
touch_abs_to_us(uint64_t abs)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / 1000;
}

static void
bb_delay(void)
{
	touch_spin_us(touch_half_bit_us);
}

static void
sda_low(void)
{
	pin_out(&touch_sda, 0);
}

static void
scl_low(void)
{
	pin_out(&touch_scl, 0);
}

static int
sda_release(void)
{
	int i;

	pin_in(&touch_sda);
	touch_rise_n++;
	for (i = 0; i < TOUCH_LINE_WAIT_US; i++) {
		if (pin_read(&touch_sda)) {
			return 1;
		}
		touch_spin_us(1);
		touch_rise_us++;
	}
	return 0;
}

static int
scl_release(void)
{
	int i;

	if (touch_scl_pushpull) {
		pin_out(&touch_scl, 1);
		return 1;
	}
	pin_in(&touch_scl);
	touch_rise_n++;
	for (i = 0; i < TOUCH_LINE_WAIT_US; i++) {
		if (pin_read(&touch_scl)) {
			return 1;
		}
		touch_spin_us(1);
		touch_rise_us++;
	}
	return 0;
}

static void
i2c_start(void)
{
	sda_release();
	bb_delay();
	scl_release();
	bb_delay();
	sda_low();
	bb_delay();
	scl_low();
	bb_delay();
}

static void
i2c_stop(void)
{
	sda_low();
	bb_delay();
	scl_release();
	bb_delay();
	sda_release();
	bb_delay();
}

static int
i2c_write(uint8_t byte)
{
	int bit, ack;

	for (bit = 7; bit >= 0; bit--) {
		if ((byte >> bit) & 1) {
			sda_release();
		} else {
			sda_low();
		}
		bb_delay();
		scl_release();
		bb_delay();
		scl_low();
		bb_delay();
	}
	sda_release();
	bb_delay();
	scl_release();
	bb_delay();
	ack = !pin_read(&touch_sda);
	scl_low();
	bb_delay();
	return ack;
}

static uint8_t
i2c_read(int ack)
{
	uint8_t value = 0;
	int bit;

	sda_release();
	bb_delay();
	for (bit = 0; bit < 8; bit++) {
		scl_release();
		bb_delay();
		value = (uint8_t)((value << 1) | (pin_read(&touch_sda) ? 1 : 0));
		scl_low();
		bb_delay();
	}
	if (ack) {
		sda_low();
	}
	bb_delay();
	scl_release();
	bb_delay();
	scl_low();
	bb_delay();
	sda_release();
	return value;
}

static int
i2c_clear_bus(void)
{
	int i, pulsed = 0;

	sda_release();
	for (i = 0; i < 9 && !pin_read(&touch_sda); i++) {
		scl_release();
		bb_delay();
		scl_low();
		bb_delay();
		pulsed++;
	}
	if (pulsed) {
		i2c_stop();
	}
	return pulsed;
}

static int
i2c_ack(uint8_t addr)
{
	int ack;

	i2c_start();
	ack = i2c_write((uint8_t)(addr << 1));
	i2c_stop();
	return ack;
}

static int
nvt_read(uint8_t addr, uint8_t page, uint8_t reg, uint8_t *buf, int len)
{
	int i, ok = 1;

	i2c_start();
	ok &= i2c_write((uint8_t)(addr << 1));
	ok &= i2c_write(0xff);
	ok &= i2c_write(0x00);
	ok &= i2c_write(page);
	i2c_stop();
	if (!ok) {
		return EIO;
	}
	i2c_start();
	ok &= i2c_write((uint8_t)(addr << 1));
	ok &= i2c_write(reg);
	if (!ok) {
		i2c_stop();
		return EIO;
	}
	i2c_start();
	ok &= i2c_write((uint8_t)((addr << 1) | 1));
	if (!ok) {
		i2c_stop();
		return EIO;
	}
	for (i = 0; i < len; i++) {
		buf[i] = i2c_read(i + 1 < len);
	}
	i2c_stop();
	return 0;
}

static int
nvt_write_cmd(uint8_t addr, uint8_t reg, uint8_t value)
{
	int ok = 1;

	i2c_start();
	ok &= i2c_write((uint8_t)(addr << 1));
	ok &= i2c_write(reg);
	ok &= i2c_write(value);
	i2c_stop();
	return ok ? 0 : EIO;
}

static int
nvt_set_xdata(uint8_t addr, uint32_t xaddr)
{
	int ok = 1;

	i2c_start();
	ok &= i2c_write((uint8_t)(addr << 1));
	ok &= i2c_write(0xff);
	ok &= i2c_write((uint8_t)((xaddr >> 16) & 0xff));
	ok &= i2c_write((uint8_t)((xaddr >> 8) & 0xff));
	i2c_stop();
	return ok ? 0 : EIO;
}

static int
nvt_read_fw(uint8_t addr, uint8_t reg, uint8_t *buf, int len)
{
	int i, ok = 1;

	i2c_start();
	ok &= i2c_write((uint8_t)(addr << 1));
	ok &= i2c_write(reg);
	if (!ok) {
		i2c_stop();
		return EIO;
	}
	i2c_start();
	ok &= i2c_write((uint8_t)((addr << 1) | 1));
	if (!ok) {
		i2c_stop();
		return EIO;
	}
	for (i = 0; i < len; i++) {
		buf[i] = i2c_read(i + 1 < len);
	}
	i2c_stop();
	return 0;
}

static int
nvt_read_xdata(uint8_t addr, uint32_t xaddr, uint8_t reg, uint8_t *buf, int len)
{
	int err = nvt_set_xdata(addr, xaddr);

	if (err) {
		return err;
	}
	return nvt_read_fw(addr, reg, buf, len);
}

static int
nvt_params(uint8_t addr, uint8_t p[17], unsigned *max, uint32_t *w, uint32_t *h)
{
	unsigned i;
	int err;

	for (i = 0; i < 17u; i++) {
		p[i] = 0;
	}
	err = nvt_read_xdata(addr, NVT_XDATA_BUF, NVT_XDATA_FWINFO, p, 17);
	hakios_say("LAVENDER TOUCH: nvt fwinfo err=%d: ver=%02x/%02x xnum=%u ynum=%u w=%u h=%u buttons=%u\n",
	    err, p[0], p[1], p[2], p[3],
	    ((unsigned)p[4] << 8) | p[5], ((unsigned)p[6] << 8) | p[7], p[10]);
	if (err) {
		return err;
	}
	if ((unsigned)p[0] + p[1] != 0xffu) {
		hakios_say("LAVENDER TOUCH: nvt fwinfo invalid\n");
		return EIO;
	}
	*w = ((uint32_t)p[4] << 8) | p[5];
	*h = ((uint32_t)p[6] << 8) | p[7];
	*max = 10u;
	if (*w == 0u || *h == 0u || *w > 4096u || *h > 4096u) {
		return EIO;
	}
	return 0;
}

static void
touch_irq_setup(vm_offset_t north)
{
	if (!touch_irq_ready) {
		pin_setup(&touch_irq, north, LAVENDER_IRQ);
		pin_in(&touch_irq);
		touch_irq_ready = 1;
	}
}

static uint32_t
scale_coord(unsigned v, uint32_t max)
{
	uint32_t denom = max > 1u ? max - 1u : 1u;
	uint32_t s = (uint32_t)(((uint64_t)v * 65535ull) / denom);

	return s > 65535u ? 65535u : s;
}

static int
lavender_touch_reinit(void)
{
	struct touch_pin rst;
	uint8_t p[17];
	unsigned max = 0;
	uint32_t w = 0, h = 0;
	uint8_t addr = 0;
	int i;

	if (touch_north == 0) {
		return ENXIO;
	}
	pin_setup(&rst, touch_north, LAVENDER_RST);
	pin_out(&rst, 0);
	sleep_ms(20);
	pin_out(&rst, 1);
	sleep_ms(250);
	if (i2c_ack(0x62)) {
		addr = 0x62;
		if (nvt_write_cmd(addr, 0x00, 0x69) == 0) {
			sleep_ms(35);
			for (i = 0; i < 100; i++) {
				if (i2c_ack(0x01)) {
					addr = 0x01;
					break;
				}
				sleep_ms(10);
			}
		}
	} else if (i2c_ack(0x01)) {
		addr = 0x01;
	}
	if (addr == 0) {
		hakios_say("LAVENDER TOUCH: reinit no ack\n");
		return ENXIO;
	}
	if (nvt_params(addr, p, &max, &w, &h) != 0) {
		hakios_say("LAVENDER TOUCH: reinit params failed at 0x%02x\n", addr);
		return EIO;
	}
	if (nvt_set_xdata(addr, NVT_XDATA_BUF) != 0) {
		hakios_say("LAVENDER TOUCH: reinit xdata failed\n");
		return EIO;
	}
	touch_fw_addr = addr;
	touch_max_x = w;
	touch_max_y = h;
	hakios_say("LAVENDER TOUCH: reinit ok at 0x%02x, %ux%u\n", addr, w, h);
	return 0;
}

static void
lavender_touch_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint8_t buf[65];
	int active[10];
	uint32_t last_x[10], last_y[10];
	int irq_level;
	unsigned i;
	uint64_t st_start = 0, st_sum = 0, st_max = 0;
	unsigned st_frames = 0, st_full = 0, st_err = 0, st_events = 0, st_quiet = 0;
	unsigned contacts = 0;
	unsigned top_slot = 0;
	uint32_t idle_ms = 25;
	uint32_t irq_gate = 1;
	uint32_t pp = (touch_fw_addr == 0x01u || touch_fw_addr == 0x62u) ? 1u : 0u;
	uint32_t us = 0;
	uint32_t reinit_s = 0;
	uint64_t last_idle_read = 0;
	unsigned consec_err = 0;

	thread_set_thread_name(current_thread(), "lavender-touch");
	touch_timebase_init();

	(void)PE_parse_boot_argn("sweetouchidle", &idle_ms, sizeof(idle_ms));
	if (idle_ms < 1u || idle_ms > 200u) {
		idle_ms = 25;
	}
	(void)PE_parse_boot_argn("sweetouchirq", &irq_gate, sizeof(irq_gate));
	(void)PE_parse_boot_argn("sweetouchpp", &pp, sizeof(pp));
	(void)PE_parse_boot_argn("touch_flip", &touch_flip, sizeof(touch_flip));
	touch_scl_pushpull = pp ? 1 : 0;

	if (PE_parse_boot_argn("sweetouchus", &us, sizeof(us)) && us >= 1u && us <= 100u) {
		touch_half_bit_us = us;
	}

	{
		uint64_t t0 = mach_absolute_time();

		for (i = 0; i < 50u; i++) {
			touch_spin_us(1);
		}
		uint64_t t1 = mach_absolute_time();

		hakios_say("LAVENDER TOUCH: timing: 50x spin(1) = %llu us; half bit %u us; flip=%u\n",
		    (unsigned long long)touch_abs_to_us(t1 - t0),
		    touch_half_bit_us, touch_flip);
		st_start = mach_absolute_time();
	}

	for (i = 0; i < 10u; i++) {
		active[i] = 0;
		last_x[i] = 0;
		last_y[i] = 0;
	}

	(void)PE_parse_boot_argn("sweetouchdelay", &reinit_s, sizeof(reinit_s));
	if (reinit_s) {
		if (reinit_s > 600u) {
			reinit_s = 600u;
		}
		hakios_say("LAVENDER TOUCH: waiting %u s for panel init\n", reinit_s);
		sleep_ms(reinit_s * 1000u);
		hakios_say("LAVENDER TOUCH: reinit after panel init\n");
		(void)lavender_touch_reinit();
	}

	if (nvt_set_xdata(touch_fw_addr, NVT_XDATA_BUF) != 0) {
		hakios_say("LAVENDER TOUCH: poll xdata select failed\n");
	}
	irq_level = touch_irq_ready ? pin_read(&touch_irq) : 1;
	hakios_say("LAVENDER TOUCH: poll thread ready at 0x%02x (%ux%u, irq=%d pp=%d irq_gate=%u idle=%u ms)\n",
	    touch_fw_addr, touch_max_x, touch_max_y, irq_level,
	    touch_scl_pushpull, irq_gate, idle_ms);

	for (;;) {
		uint32_t mask = 0;
		int err;
		int cur_irq = 1;
		int len;
		uint64_t f0, fdt;

		if (touch_irq_ready) {
			cur_irq = pin_read(&touch_irq);
			if (cur_irq != irq_level) {
				irq_level = cur_irq;
			}
			if (irq_gate && contacts == 0 && cur_irq != 0) {
				uint64_t now = mach_absolute_time();

				if (last_idle_read != 0 &&
				    (now - last_idle_read) < touch_abs_per_us * 500000ull) {
					sleep_us(2000);
					continue;
				}
				last_idle_read = now;
			} else {
				last_idle_read = 0;
			}
		}

		/*
		 * Read up to the highest active slot plus one extra slot for a
		 * newly landing finger (minimum 12 bytes = slots 1..2).
		 */
		len = 6 * (int)(top_slot + 1u);
		if (len < 12) {
			len = 12;
		}
		if (len > (int)sizeof(buf)) {
			len = (int)sizeof(buf);
		}

		f0 = mach_absolute_time();
		err = nvt_read_fw(touch_fw_addr, 0x00, buf, len);
		fdt = mach_absolute_time() - f0;

		st_frames++;
		st_full += (len == (int)sizeof(buf)) ? 1u : 0u;
		st_sum += fdt;
		if (fdt > st_max) {
			st_max = fdt;
		}
		if (err) {
			st_err++;
			if (++consec_err == 5u) {
				(void)i2c_clear_bus();
				(void)nvt_set_xdata(touch_fw_addr, NVT_XDATA_BUF);
				consec_err = 0;
			}
		} else {
			consec_err = 0;
		}

		if (err == 0) {
			for (i = 0; i < (unsigned)len / 6u; i++) {
				const uint8_t *p = buf + 6 * i;
				unsigned slot = p[0] >> 3;
				unsigned type = p[0] & 7u;
				unsigned px, py, idx;
				uint32_t nx, ny;

				if (slot < 1u || slot > 10u) {
					continue;
				}
				if (type != 1u && type != 2u) {
					continue;
				}
				px = ((unsigned)p[1] << 4) | (p[3] >> 4);
				py = ((unsigned)p[2] << 4) | (p[3] & 15u);
				if (px >= touch_max_x || py >= touch_max_y) {
					continue;
				}
				idx = slot - 1u;
				mask |= 1u << idx;
				nx = scale_coord(px, touch_max_x);
				ny = scale_coord(py, touch_max_y);
				if (touch_flip & 1u) {
					nx = 65535u - nx;
				}
				if (touch_flip & 2u) {
					ny = 65535u - ny;
				}
				if (!active[idx]) {
					st_events++;
					hakios_touch_post(HAKIOS_TOUCH_DOWN, idx, nx, ny);
					active[idx] = 1;
					last_x[idx] = nx;
					last_y[idx] = ny;
				} else if (last_x[idx] != nx || last_y[idx] != ny) {
					st_events++;
					hakios_touch_post(HAKIOS_TOUCH_MOVE, idx, nx, ny);
					last_x[idx] = nx;
					last_y[idx] = ny;
				}
			}
			for (i = 0; i < 10u; i++) {
				if (active[i] && !(mask & (1u << i))) {
					st_events++;
					hakios_touch_post(HAKIOS_TOUCH_UP, i, last_x[i], last_y[i]);
					active[i] = 0;
				}
			}
			contacts = 0;
			top_slot = 0;
			for (i = 0; i < 10u; i++) {
				if (active[i]) {
					contacts++;
					top_slot = i + 1u;
				}
			}
		}

		if (mach_absolute_time() - st_start >= touch_abs_per_us * 10000000ull) {
			if (st_events || st_err || st_quiet < 6u) {
				hakios_say("LAVENDER TOUCH: 10s frames %u (full %u) err %u avg %llu us max %llu us "
				    "events %u contacts %u; line rise %u us per release\n",
				    st_frames, st_full, st_err,
				    st_frames ? (unsigned long long)touch_abs_to_us(st_sum / st_frames) : 0ull,
				    (unsigned long long)touch_abs_to_us(st_max),
				    st_events, contacts,
				    touch_rise_n ? touch_rise_us / touch_rise_n : 0u);
			}
			st_quiet = st_events ? 0u : st_quiet + 1u;
			st_frames = st_full = st_err = st_events = 0;
			st_sum = st_max = 0;
			touch_rise_us = touch_rise_n = 0;
			st_start = mach_absolute_time();
		}

		sleep_us((contacts || (touch_irq_ready && pin_read(&touch_irq) == 0)) ? 1000u :
		    (irq_gate && touch_irq_ready) ? 2000u : (idle_ms * 1000u));
	}
}

static void
lavender_touch_start_thread(void)
{
	thread_t thread;
	kern_return_t kr;

	if (touch_thread_started) {
		return;
	}
	kr = kernel_thread_start(lavender_touch_thread, NULL, &thread);
	if (kr != KERN_SUCCESS) {
		hakios_say("LAVENDER TOUCH: poll thread failed %d\n", kr);
		return;
	}
	touch_thread_started = 1;
	thread_deallocate(thread);
}

void
lavender_touch_init(void)
{
	const struct hakios_board *board = hakios_board();
	vm_offset_t south, north;
	uint32_t on = 1, ts = 1, pulse = 0, wait = 0;
	uint8_t id[3] = { 0, 0, 0 };
	uint8_t nvt_addr = 0;
	int addr, acks = 0, pulsed, nvt_ok = 0;
	uint32_t rst_cfg, rst_io, irq_cfg, irq_io;

	if (board == NULL || strcmp(board->name, "lavender") != 0) {
		return;
	}
	if (touch_probe_done) {
		return;
	}
	if (PE_parse_boot_argn("sweetouchi2c", &on, sizeof(on)) && !on) {
		hakios_say("LAVENDER TOUCH: disabled by sweetouchi2c=0\n");
		return;
	}
	if (PE_parse_boot_argn("touchscreen", &ts, sizeof(ts)) && !ts) {
		hakios_say("LAVENDER TOUCH: disabled by touchscreen=0\n");
		return;
	}
	touch_probe_done = 1;
	touch_timebase_init();

	south = ml_io_map_unmappable(LAVENDER_TLMM_BASE + LAVENDER_TLMM_SOUTH,
	    0x10000, VM_WIMG_IO);
	north = ml_io_map_unmappable(LAVENDER_TLMM_BASE + LAVENDER_TLMM_NORTH,
	    0x50000, VM_WIMG_IO);
	if (south == 0 || north == 0) {
		hakios_say("LAVENDER TOUCH: TLMM map failed (south %p north %p)\n",
		    (void *)south, (void *)north);
		return;
	}
	touch_north = north;

	rst_cfg = tlmm_rd(north + TLMM_REG_SIZE * LAVENDER_RST + TLMM_CTRL);
	rst_io = tlmm_rd(north + TLMM_REG_SIZE * LAVENDER_RST + TLMM_IO);
	irq_cfg = tlmm_rd(north + TLMM_REG_SIZE * LAVENDER_IRQ + TLMM_CTRL);
	irq_io = tlmm_rd(north + TLMM_REG_SIZE * LAVENDER_IRQ + TLMM_IO);
	hakios_say("LAVENDER TOUCH: tlmm south %p north %p; rst cfg %08x io %08x; irq cfg %08x io %08x\n",
	    (void *)south, (void *)north, rst_cfg, rst_io, irq_cfg, irq_io);

	pin_setup(&touch_sda, south, LAVENDER_SDA);
	pin_setup(&touch_scl, south, LAVENDER_SCL);
	hakios_say("LAVENDER TOUCH: sda%u ctl %08x scl%u ctl %08x; idle sda %d scl %d\n",
	    LAVENDER_SDA, touch_sda.idle, LAVENDER_SCL, touch_scl.idle,
	    pin_read(&touch_sda), pin_read(&touch_scl));

	pulsed = i2c_clear_bus();
	if (pulsed) {
		hakios_say("LAVENDER TOUCH: bus was stuck low, %d clocks\n", pulsed);
	}

	if (PE_parse_boot_argn("sweetouchreset", &pulse, sizeof(pulse)) && pulse) {
		struct touch_pin rst;

		pin_setup(&rst, north, LAVENDER_RST);
		pin_out(&rst, 0);
		delay(20000);
		pin_out(&rst, 1);
		delay(250000);
		hakios_say("LAVENDER TOUCH: reset pulse low 20 ms, high 250 ms\n");
	}

	/* Firmware may already be running and need no bootloader reset. */
	if (i2c_ack(0x01)) {
		acks++;
		nvt_addr = 0x01;
		hakios_say("LAVENDER TOUCH: ack 0x01 (Novatek firmware)\n");
	}

	for (addr = 0x08; addr <= 0x77; addr++) {
		if (!i2c_ack((uint8_t)addr)) {
			continue;
		}
		acks++;
		hakios_say("LAVENDER TOUCH: ack 0x%02x\n", addr);
		if (addr == 0x62 && nvt_addr == 0) {
			nvt_addr = 0x62;
		}
		if (addr == (int)DSX_ADDR) {
			hakios_say("LAVENDER TOUCH: Synaptics DSX at 0x20 detected (unsupported by Novatek poller)\n");
			continue;
		}
		if (addr != 0x62) {
			hakios_say("LAVENDER TOUCH: skip non-Novatek register access at 0x%02x\n", addr);
			continue;
		}
		if (nvt_read((uint8_t)addr, 0x00, 0x00, id, sizeof(id)) == 0) {
			hakios_say("LAVENDER TOUCH: id 0x%02x %02x %02x %02x\n",
			    addr, id[0], id[1], id[2]);
		} else {
			hakios_say("LAVENDER TOUCH: id 0x%02x read failed\n", addr);
		}
	}

	hakios_say("LAVENDER TOUCH: scan done, %d address(es) acknowledged; sda %d scl %d\n",
	    acks, pin_read(&touch_sda), pin_read(&touch_scl));

	if (nvt_addr == 0x62) {
		int i;

		if (nvt_write_cmd(nvt_addr, 0x00, 0x69) == 0) {
			delay(35000);
			for (i = 0; i < 100; i++) {
				if (i2c_ack(0x01)) {
					nvt_addr = 0x01;
					break;
				}
				delay(10000);
			}
			hakios_say("LAVENDER TOUCH: nvt boot 0x69 -> addr 0x%02x (%d ms)\n",
			    nvt_addr, i * 10);
		} else {
			hakios_say("LAVENDER TOUCH: nvt boot cmd failed\n");
		}
	}

	if (nvt_addr != 0) {
		uint8_t nvt_p[17];
		unsigned nvt_max = 0;
		uint32_t nvt_w = 0, nvt_h = 0;

		touch_irq_setup(north);
		if (nvt_params(nvt_addr, nvt_p, &nvt_max, &nvt_w, &nvt_h) == 0) {
			nvt_ok = 1;
			touch_fw_addr = nvt_addr;
			touch_max_x = nvt_w;
			touch_max_y = nvt_h;
		}
	}

	(void)PE_parse_boot_argn("sweetouchwait", &wait, sizeof(wait));
	if (wait) {
		if (wait > 60u) {
			wait = 60u;
		}
		hakios_say("LAVENDER TOUCH: holding boot %u s\n", wait);
		delay((int)(wait * 1000000u));
	}

	if (nvt_ok) {
		lavender_touch_start_thread();
	} else {
		hakios_say("LAVENDER TOUCH: no Novatek touch controller ready (acks=%d)\n", acks);
	}
}

#else

void
lavender_touch_init(void)
{
}

#endif /* ARM64_BOARD_CONFIG_BCM2837 */
