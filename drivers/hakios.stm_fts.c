/* SPDX-License-Identifier: MIT */
/*
 * Standalone STMicroelectronics FingerTip S (FTS5CU56A) I2C touchscreen driver for
 * Samsung Galaxy S20 FE 4G (r8q / SM8250) on HakiOS legacy-hackios (xnu-8796.121.2).
 * Exposes hakios_goodix_init() so it drops straight into bsd/dev/hakios.goodix.c.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/* SM8250 TLMM NORTH tile (GPIOs 12, 13, 15, 92) */
#define TLMM_PHYS               0x0f900000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)

#define PIN_SDA                 12
#define PIN_SCL                 13
#define PIN_INT                 15
#define PIN_AVDD                92
#define FTS_ADDR                0x49
#define PANEL_X                 4095u
#define PANEL_Y                 4095u
#define CONTACTS                10u

#define STM_FTS_EVENT_SIZE      16
#define STM_FTS_FIFO_MAX        31
#define STM_FTS_CMD_SENSE_ON    0x10
#define STM_FTS_CMD_TOUCHTYPE   0x30
#define STM_FTS_READ_DEVICE_ID  0x22
#define STM_FTS_READ_ONE_EVENT  0x60
#define STM_FTS_READ_ALL_EVENT  0x61
#define STM_FTS_CMD_CLEAR_ALL   0x62
#define STM_FTS_CMD_SCANMODE    0xA0

static vm_offset_t tlmm;
static uint32_t flip;

static inline uint32_t rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
static inline void wr(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static uint64_t
micros_now(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static void
spin_us(uint32_t us)
{
	uint64_t until = micros_now() + us;
	while (micros_now() < until) {
		__asm__ volatile ("yield");
	}
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, 1000);
}

static inline int gpio_in(unsigned p) { return (int)(rd(GPIO_IO(p)) & 1u); }
static inline void gpio_as_in(unsigned p) { wr(GPIO_CFG(p), (rd(GPIO_CFG(p)) & ~(0x3fu | (1u << 9))) | 3u); }
static inline void gpio_as_out(unsigned p, int v) {
	wr(GPIO_IO(p), v ? 2u : 0u);
	wr(GPIO_CFG(p), (rd(GPIO_CFG(p)) & ~0x3fu) | (1u << 9) | (2u << 6));
}

/* Open-drain bit-banged I2C (~100 kHz) */
static inline void sda_hi(void) { gpio_as_in(PIN_SDA); }
static inline void sda_lo(void) { gpio_as_out(PIN_SDA, 0); }
static inline void scl_hi(void) {
	gpio_as_in(PIN_SCL);
	for (unsigned i = 0; i < 200 && !gpio_in(PIN_SCL); i++) spin_us(1);
}
static inline void scl_lo(void) { gpio_as_out(PIN_SCL, 0); }

static void i2c_start(void) { sda_hi(); scl_hi(); spin_us(4); sda_lo(); spin_us(4); scl_lo(); spin_us(2); }
static void i2c_stop(void)  { sda_lo(); spin_us(2); scl_hi(); spin_us(4); sda_hi(); spin_us(4); }

static bool
i2c_write_byte(uint8_t b)
{
	for (int i = 7; i >= 0; i--) {
		if (b & (1u << i)) sda_hi(); else sda_lo();
		spin_us(2);
		scl_hi(); spin_us(4);
		scl_lo(); spin_us(2);
	}
	sda_hi();
	spin_us(2);
	scl_hi(); spin_us(4);
	bool ack = (gpio_in(PIN_SDA) == 0);
	scl_lo(); spin_us(2);
	return ack;
}

static uint8_t
i2c_read_byte(bool ack)
{
	uint8_t b = 0;
	sda_hi();
	for (int i = 7; i >= 0; i--) {
		spin_us(2);
		scl_hi(); spin_us(4);
		if (gpio_in(PIN_SDA)) b |= (uint8_t)(1u << i);
		scl_lo(); spin_us(2);
	}
	if (ack) sda_lo(); else sda_hi();
	spin_us(2);
	scl_hi(); spin_us(4);
	scl_lo(); spin_us(2);
	sda_hi();
	return b;
}

static bool
i2c_write(const uint8_t *buf, unsigned len)
{
	bool ok = true;
	i2c_start();
	if (!i2c_write_byte((uint8_t)(FTS_ADDR << 1))) ok = false;
	for (unsigned i = 0; ok && i < len; i++) {
		if (!i2c_write_byte(buf[i])) ok = false;
	}
	i2c_stop();
	return ok;
}

static bool
i2c_read_reg(uint8_t reg, uint8_t *buf, unsigned len)
{
	bool ok = false;
	i2c_start();
	if (i2c_write_byte((uint8_t)(FTS_ADDR << 1)) && i2c_write_byte(reg)) {
		i2c_start();
		if (i2c_write_byte((uint8_t)((FTS_ADDR << 1) | 1))) {
			ok = true;
			for (unsigned i = 0; i < len; i++) {
				buf[i] = i2c_read_byte(i + 1 < len);
			}
		}
	}
	i2c_stop();
	return ok;
}

static struct { bool down; uint32_t x, y; } contact[CONTACTS];

static void
handle_event(const uint8_t ev[STM_FTS_EVENT_SIZE])
{
	if ((ev[0] == 0 && ev[1] == 0 && ev[2] == 0 && ev[3] == 0 && ev[7] == 0) ||
	    (ev[0] == 0xff && ev[1] == 0xff && ev[2] == 0xff && ev[3] == 0xff)) {
		return;
	}
	uint8_t eid = ev[0] & 0x03;
	uint8_t tid = (ev[0] >> 2) & 0x0f;
	uint8_t action = (ev[0] >> 6) & 0x03;
	if (eid != 0 || tid >= CONTACTS || action == 0) return;

	if (action == 3) {
		if (contact[tid].down) {
			hakios_touch_post(HAKIOS_TOUCH_UP, tid, contact[tid].x, contact[tid].y);
			contact[tid].down = false;
		}
		return;
	}
	uint16_t rx = (uint16_t)(((uint16_t)ev[1] << 4) | (ev[3] >> 4));
	uint16_t ry = (uint16_t)(((uint16_t)ev[2] << 4) | (ev[3] & 0x0f));
	if (rx > PANEL_X || ry > PANEL_Y) return;

	uint32_t x = (uint32_t)rx * 65535u / PANEL_X;
	uint32_t y = (uint32_t)ry * 65535u / PANEL_Y;
	if (flip & 1) x = 65535u - x;
	if (flip & 2) y = 65535u - y;

	if (!contact[tid].down) {
		hakios_touch_post(HAKIOS_TOUCH_DOWN, tid, x, y);
	} else if (contact[tid].x != x || contact[tid].y != y) {
		hakios_touch_post(HAKIOS_TOUCH_MOVE, tid, x, y);
	}
	contact[tid].down = true;
	contact[tid].x = x;
	contact[tid].y = y;
}

static void
stm_fts_thread(void *arg __unused, wait_result_t wr_res __unused)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (!tlmm) {
		printf("stm_fts: failed to map TLMM\n");
		return;
	}
	gpio_as_out(PIN_AVDD, 1);
	gpio_as_in(PIN_INT);
	sda_hi();
	scl_hi();
	sleep_us(40000);

	uint8_t id[5] = { 0 };
	if (i2c_read_reg(STM_FTS_READ_DEVICE_ID, id, sizeof(id))) {
		printf("stm_fts: r8q touch ID %02x %02x %02x %02x %02x\n", id[0], id[1], id[2], id[3], id[4]);
	} else {
		printf("stm_fts: r8q touch I2C probe at 0x%x failed\n", FTS_ADDR);
	}

	const uint8_t cmd_clear[1] = { STM_FTS_CMD_CLEAR_ALL };
	const uint8_t cmd_ttype[3] = { STM_FTS_CMD_TOUCHTYPE, 0x01, 0x00 };
	const uint8_t cmd_scan[3]  = { STM_FTS_CMD_SCANMODE, 0x00, 0x01 };
	const uint8_t cmd_on[1]    = { STM_FTS_CMD_SENSE_ON };
	i2c_write(cmd_clear, sizeof(cmd_clear));
	i2c_write(cmd_ttype, sizeof(cmd_ttype));
	i2c_write(cmd_scan, sizeof(cmd_scan));
	i2c_write(cmd_on, sizeof(cmd_on));

	uint8_t ev[STM_FTS_EVENT_SIZE];
	uint8_t rest[STM_FTS_FIFO_MAX * STM_FTS_EVENT_SIZE];
	unsigned idle = 0;

	for (;;) {
		if (!gpio_in(PIN_INT) || ++idle >= 15) {
			idle = 0;
			if (i2c_read_reg(STM_FTS_READ_ONE_EVENT, ev, sizeof(ev))) {
				handle_event(ev);
				uint8_t left = ev[7] & 0x1f;
				if (left >= STM_FTS_FIFO_MAX) left = STM_FTS_FIFO_MAX - 1;
				if (left > 0 && i2c_read_reg(STM_FTS_READ_ALL_EVENT, rest, left * STM_FTS_EVENT_SIZE)) {
					for (uint8_t i = 0; i < left; i++) {
						handle_event(rest + i * STM_FTS_EVENT_SIZE);
					}
				}
			}
		}
		sleep_us(8000);
	}
}

void
hakios_goodix_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	if (kernel_thread_start(stm_fts_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
