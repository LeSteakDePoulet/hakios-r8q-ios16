/*
 * Samsung Galaxy S20 FE 4G (r8q, SM8250) Linear Resonant Actuator (LINEAR_0832RC) haptic driver.
 *
 * Hardware (from r8q.dts & LineageOS samsung_sm8250 max77705_haptic.c + ss_vibrator.c):
 *   - Maxim MAX77705 PMIC haptic H-bridge at I2C 0x66 (GPIO 28/29 NORTH TLMM, shared with hakios.battery.c):
 *       MAINCTRL1 (0x02): BIASEN (bit 7 = 0x80)
 *       MCONFIG   (0x10): MOTOR_LRA (0x80) | MOTOR_EN (0x40) | EXT_PWM (0x00) | DIVIDER_128 (0x02)
 *   - SM8250 GCC_GP2 PWM at 0x00165000 (4 KB) -> gpio137 (WEST TLMM 0x0f189000, mux func 4 = gcc_gp2):
 *       M = 3, N = 137 (0x89), CXO 19.2 MHz / 16 / 128 * 3 / 137 ~= 164 Hz resonance.
 *
 * Boot-arg haptic=5 exposes /dev/hakios-haptic for iOS's CoreAudio "Actuator" device (audio_plugin.c).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios.audio.h>
#include <sys/systm.h>
#include <sys/uio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern bool hakios_max77705_update_reg(uint8_t addr, uint8_t reg, uint8_t val, uint8_t mask);
extern kern_return_t thread_terminate(thread_t thread);
extern bool qca6390_r8q_supply(const char *name, uint32_t mv, bool on);

#define MAX77705_PMIC_ADDR      0x66u
#define MAX77705_REG_MAINCTRL1  0x02u
#define MAX77705_REG_MCONFIG    0x10u
#define MAX77705_BIASEN         (1u << 7)
#define MAX77705_MOTOR_LRA      (1u << 7)
#define MAX77705_MOTOR_EN       (1u << 6)
#define MAX77705_DIVIDER_128    (1u << 1)

#define R8Q_GCC_GP2_PA          0x00165000ULL
#define R8Q_GPIO137_PA          0x0f189000ULL   /* WEST TLMM (0x0f100000) + 137 * 0x1000 */

#define GP2_CBCR                0x00u
#define GP2_CMD_RCGR            0x04u
#define GP2_CFG_RCGR            0x08u
#define GP2_M_REG               0x0cu
#define GP2_N_REG               0x10u
#define GP2_D_REG               0x14u

#define R8Q_LRA_M               3u
#define R8Q_LRA_N               137u            /* samsung,freq_0 = <0x03 0x89> */
#define R8Q_STRENGTH_DEFAULT    76u             /* samsung,strength_default = <0x4c> */

#define HAPTIC_ACTIVE_US        35000ULL        /* keep buzzing 35 ms past last non-zero sample */
#define HAPTIC_MAX_ON_US        1500000ULL      /* safety cap: 1.5 s continuous */
#define HAPTIC_REST_US          1000000ULL

static vm_offset_t gp2_va;
static vm_offset_t gpio137_va;
static bool haptic_ready;
static bool motor_on;
static uint32_t current_intensity;

static volatile uint64_t heard_us;
static volatile uint32_t heard_peak;
static volatile bool stopping;

static void
say(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("%s", buf);
	for (const char *p = buf; *p; p++) {
		loader_log_putc(*p);
	}
}

static uint64_t
now_us(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static inline uint32_t
mmio_rd(vm_offset_t addr)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t v = *(volatile uint32_t *)addr;
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}

static inline void
mmio_wr(vm_offset_t addr, uint32_t val)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)addr = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
gp2_set_intensity(uint32_t intensity)
{
	if (gp2_va == 0) {
		return;
	}
	if (intensity < 30u) {
		intensity = 30u;
	}
	if (intensity > 100u) {
		intensity = 100u;
	}
	uint32_t half_n = R8Q_LRA_N >> 1;
	uint32_t calc_n = (~(R8Q_LRA_N - R8Q_LRA_M)) & 0xffu;
	uint32_t calc_d = (half_n * R8Q_STRENGTH_DEFAULT) / 100u;
	calc_d = (calc_d * intensity) / 100u;
	calc_d = (calc_d < half_n) ? (half_n - calc_d) : 1u;
	calc_d = (~(calc_d << 1)) & 0xffu;
	if (calc_d == 0xffu) {
		calc_d = 0xfeu;
	}

	/* CFG_RCGR: MODE=2 (dual-edge MND), SRC_SEL=0 (CXO), SRC_DIV=31 (div 16) */
	mmio_wr(gp2_va + GP2_CFG_RCGR, (2u << 12) | (0u << 8) | 31u);
	mmio_wr(gp2_va + GP2_M_REG, R8Q_LRA_M);
	mmio_wr(gp2_va + GP2_D_REG, calc_d);
	mmio_wr(gp2_va + GP2_N_REG, calc_n);
	mmio_wr(gp2_va + GP2_CMD_RCGR, mmio_rd(gp2_va + GP2_CMD_RCGR) | 3u); /* ROOT_EN | UPDATE */
}

static void
motor_set(bool on, uint32_t intensity)
{
	if (!haptic_ready) {
		return;
	}
	if (on) {
		if (!motor_on || intensity != current_intensity) {
			gp2_set_intensity(intensity);
			current_intensity = intensity;
		}
		if (!motor_on) {
			/* Mux gpio137 to function 4 (gcc_gp2), 2mA drive, no pull */
			mmio_wr(gpio137_va + 0x0u, (4u << 2));
			mmio_wr(gp2_va + GP2_CBCR, mmio_rd(gp2_va + GP2_CBCR) | 1u);
			(void)hakios_max77705_update_reg(MAX77705_PMIC_ADDR, MAX77705_REG_MCONFIG,
			    MAX77705_MOTOR_LRA | MAX77705_MOTOR_EN | MAX77705_DIVIDER_128,
			    MAX77705_MOTOR_LRA | MAX77705_MOTOR_EN | MAX77705_DIVIDER_128);
			motor_on = true;
		}
	} else if (motor_on) {
		(void)hakios_max77705_update_reg(MAX77705_PMIC_ADDR, MAX77705_REG_MCONFIG,
		    MAX77705_MOTOR_LRA | MAX77705_DIVIDER_128,
		    MAX77705_MOTOR_LRA | MAX77705_MOTOR_EN | MAX77705_DIVIDER_128);
		mmio_wr(gp2_va + GP2_CBCR, mmio_rd(gp2_va + GP2_CBCR) & ~1u);
		mmio_wr(gp2_va + GP2_CMD_RCGR, mmio_rd(gp2_va + GP2_CMD_RCGR) & ~3u);
		/* gpio137 -> GPIO output low */
		mmio_wr(gpio137_va + 0x4u, 0u);
		mmio_wr(gpio137_va + 0x0u, (1u << 9));
		motor_on = false;
	}
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t buf[256];
	uint32_t peak = 0;

	while (uio_resid(uio) > 0) {
		size_t chunk = (size_t)uio_resid(uio);
		if (chunk > sizeof(buf)) {
			chunk = sizeof(buf);
		}
		chunk &= ~1u;
		if (chunk == 0) {
			break;
		}
		int err = uiomove((caddr_t)buf, (int)chunk, uio);
		if (err != 0) {
			return err;
		}
		for (size_t i = 0; i < chunk / 2; i++) {
			int32_t v = buf[i] < 0 ? -buf[i] : buf[i];
			if ((uint32_t)v > peak) {
				peak = (uint32_t)v;
			}
		}
	}
	if (peak >= 256u) {
		heard_peak = peak;
		heard_us = now_us();
	}
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static uint32_t
intensity_for_peak(uint32_t peak)
{
	if (peak >= 12000u) {
		return 100u;
	}
	if (peak <= 512u) {
		return 45u;
	}
	return 45u + ((peak - 512u) * 55u) / (12000u - 512u);
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	sleep_ms(500); /* wait for battery thread to map NORTH TLMM if needed */
	gp2_va = ml_io_map(R8Q_GCC_GP2_PA, 0x1000);
	gpio137_va = ml_io_map(R8Q_GPIO137_PA, 0x1000);
	if (gp2_va == 0 || gpio137_va == 0) {
		say("haptic: r8q: ml_io_map failed (gp2=%p gpio137=%p)\n", (void *)gp2_va, (void *)gpio137_va);
		thread_terminate(current_thread());
		return;
	}

	bool ldo_ok = qca6390_r8q_supply("ldoc10", 3200, true);
	say("haptic: r8q: pm8150a_l10 (ldoc10 3.2V) enable %s\n", ldo_ok ? "OK" : "FAIL");
	sleep_ms(5);
	bool ok = hakios_max77705_update_reg(MAX77705_PMIC_ADDR, MAX77705_REG_MAINCTRL1,
	    MAX77705_BIASEN, MAX77705_BIASEN) &&
	    hakios_max77705_update_reg(MAX77705_PMIC_ADDR, MAX77705_REG_MCONFIG,
	    MAX77705_MOTOR_LRA | MAX77705_DIVIDER_128,
	    MAX77705_MOTOR_LRA | MAX77705_MOTOR_EN | MAX77705_DIVIDER_128);
	if (!ok) {
		say("haptic: r8q: MAX77705 0x66 init failed\n");
		thread_terminate(current_thread());
		return;
	}

	haptic_ready = true;
	/* Crisp 60 ms boot tap to confirm LRA works */
	motor_set(true, 95);
	sleep_ms(60);
	say("haptic: r8q: tap CBCR=%#x CMD=%#x CFG=%#x GPIO137=%#x\n",
	    mmio_rd(gp2_va + GP2_CBCR), mmio_rd(gp2_va + GP2_CMD_RCGR),
	    mmio_rd(gp2_va + GP2_CFG_RCGR), mmio_rd(gpio137_va));
	motor_set(false, 0);

	int major = cdevsw_add(-1, &haptic_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: r8q: /dev/hakios-haptic cannot be made\n");
		thread_terminate(current_thread());
		return;
	}
	say("haptic: r8q: MAX77705 + GCC_GP2 (gpio137) ready on /dev/hakios-haptic\n");

	uint64_t on_since = 0, rest_until = 0;
	while (!stopping) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now >= heard_us && (now - heard_us) < HAPTIC_ACTIVE_US;
		if (now < rest_until) {
			active = false;
		}
		if (active) {
			if (!motor_on) {
				on_since = now;
			}
			if (now - on_since >= HAPTIC_MAX_ON_US) {
				motor_set(false, 0);
				rest_until = now + HAPTIC_REST_US;
			} else {
				motor_set(true, intensity_for_peak(heard_peak));
			}
		} else if (motor_on) {
			motor_set(false, 0);
		}
		sleep_ms(4);
	}
	motor_set(false, 0);
	thread_terminate(current_thread());
}

void
hakios_haptic_pretend(uint32_t peak)
{
	if (peak >= 256u) {
		heard_peak = peak;
		heard_us = now_us();
	}
}

void
hakios_haptic_quiesce(void)
{
	stopping = true;
	if (gp2_va != 0) {
		mmio_wr(gp2_va + GP2_CBCR, mmio_rd(gp2_va + GP2_CBCR) & ~1u);
		mmio_wr(gp2_va + GP2_CMD_RCGR, mmio_rd(gp2_va + GP2_CMD_RCGR) & ~3u);
	}
	if (gpio137_va != 0) {
		mmio_wr(gpio137_va + 0x4u, 0u);
		mmio_wr(gpio137_va + 0x0u, (1u << 9));
	}
}

void
hakios_haptic_init(void)
{
	uint32_t mode = 0;
	if (!PE_parse_boot_argn("haptic", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	thread_t t;
	if (kernel_thread_start(haptic_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}
