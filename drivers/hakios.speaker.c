/*
 * Dual Cirrus Logic CS35L41 speaker amplifiers for Samsung Galaxy S20 FE 4G (r8q, SM8250).
 *
 * Hardware from r8q.dtb:
 *   - I2C bus: i2c@a8c000 (qup11), TLMM SOUTH tile (0x0F500000), GPIO 60 (SDA) & GPIO 61 (SCL)
 *   - Bottom/Right amp: I2C 0x40, reset GPIO 69 (SOUTH tile), TDM slot 1
 *   - Top/Earpiece/Left amp: I2C 0x41, reset GPIO 75 (SOUTH tile), TDM slot 0
 *   - TDM interface: PRI_TDM_RX_0 (0x9000), 48 kHz, 2x 32-bit slots, 3.072 MHz BCLK, DSP_A
 *
 * Uses pure hardware ASP -> DAC -> Class-D path (CS35L41_DAC_PCM1_SRC = ASPRX1 = 0x08),
 * requiring no Halo DSP firmware.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/hakios.audio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);

#define TLMM_SOUTH_BASE_PIN     60u
#define TLMM_SOUTH_PHYS         (0x0f500000UL + 0x1000UL * TLMM_SOUTH_BASE_PIN)
#define TLMM_SOUTH_SIZE         0x00010000UL /* 64 KB: covers GPIOs 60..75 */
#define GPIO_CFG(n)             (0x1000u * ((n) - TLMM_SOUTH_BASE_PIN))
#define GPIO_IO(n)              (0x1000u * ((n) - TLMM_SOUTH_BASE_PIN) + 4)

#define PIN_SDA                 60u
#define PIN_SCL                 61u
#define PIN_RST_BOT             69u     /* 0x40 right/bottom */
#define PIN_RST_TOP             75u     /* 0x41 left/top */

#define CFG_GPIO_IN             (3u << 6 | 3u)          /* 8 mA, pull-up, input */
#define CFG_GPIO_OUT            (1u << 9 | 3u << 6)     /* 8 mA, no pull, output */

/* CS35L41 register addresses (32-bit big-endian addr, 32-bit big-endian data) */
#define CS35L41_DEVID                   0x00000000u
#define CS35L41_REVID                   0x00000004u
#define CS35L41_SFT_RESET               0x00000020u
#define CS35L41_TEST_KEY_CTL            0x00000040u
#define CS35L41_PWR_CTRL1               0x00002014u
#define CS35L41_PWR_CTRL2               0x00002018u
#define CS35L41_PWR_CTRL3               0x0000201cu
#define CS35L41_PLL_CLK_CTRL            0x00002c04u
#define CS35L41_GLOBAL_CLK_CTRL         0x00002c0cu
#define CS35L41_BSTCVRT_VCTRL1          0x00003800u
#define CS35L41_BSTCVRT_PEAK_CUR        0x00003808u
#define CS35L41_SP_ENABLES              0x00004800u
#define CS35L41_SP_FORMAT               0x00004808u
#define CS35L41_SP_HIZ_CTRL             0x0000480cu
#define CS35L41_SP_FRAME_RX_SLOT        0x00004820u
#define CS35L41_SP_RX_WL                0x00004840u
#define CS35L41_DAC_PCM1_SRC            0x00004c00u
#define CS35L41_AMP_DIG_VOL_CTRL        0x00006000u
#define CS35L41_AMP_GAIN_CTRL           0x00006c04u
#define CS35L41_IRQ1_STATUS1            0x00010010u

#define CS35L41_VOL_MUTE                (0x4cfu << 3)   /* digital mute */

struct cs35_amp {
	uint8_t addr;
	uint8_t slot;
	unsigned rst_pin;
	const char *name;
	bool present;
	bool running;
};

static struct cs35_amp amps[2] = {
	{ 0x40, 1, PIN_RST_BOT, "bottom/right (0x40)", false, false },
	{ 0x41, 0, PIN_RST_TOP, "top/left (0x41)",     false, false },
};

static vm_offset_t tlmm_south;
static bool leaving;
static uint32_t current_below = 816;

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (!leaving) {
		printf("%s", line);
	}
	return length;
}

static uint32_t
rd32(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;
	__asm__ volatile ("dsb ld" ::: "memory");
	return v;
}

static void
wr32(vm_offset_t addr, uint32_t v)
{
	__asm__ volatile ("dsb st" ::: "memory");
	*(volatile uint32_t *)addr = v;
	__asm__ volatile ("dsb st" ::: "memory");
}

static void
wait_us(uint32_t us)
{
	uint64_t t0, t1, freq;
	__asm__ volatile ("mrs %0, cntpct_el0" : "=r"(t0));
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(freq));
	uint64_t ticks = (freq * (uint64_t)us) / 1000000ULL;
	do {
		__asm__ volatile ("mrs %0, cntpct_el0" : "=r"(t1));
	} while (t1 - t0 < ticks);
}

static void
sleep_ms(uint32_t ms)
{
	if (leaving) {
		wait_us(ms * 1000u);
		return;
	}
	delay_for_interval(ms, 1000 * 1000);
}

/* ---- Bit-banged open-drain I2C on TLMM SOUTH GPIO 60 (SDA) / GPIO 61 (SCL) ---- */

static uint32_t saved_sda_cfg, saved_scl_cfg;

static void
sda_low(void)
{
	wr32(tlmm_south + GPIO_IO(PIN_SDA), 0);
	wr32(tlmm_south + GPIO_CFG(PIN_SDA), CFG_GPIO_OUT);
}

static void
sda_high(void)
{
	wr32(tlmm_south + GPIO_CFG(PIN_SDA), CFG_GPIO_IN);
}

static int
sda_read(void)
{
	return (int)(rd32(tlmm_south + GPIO_IO(PIN_SDA)) & 1u);
}

static void
scl_low(void)
{
	wr32(tlmm_south + GPIO_IO(PIN_SCL), 0);
	wr32(tlmm_south + GPIO_CFG(PIN_SCL), CFG_GPIO_OUT);
}

static void
scl_high(void)
{
	wr32(tlmm_south + GPIO_CFG(PIN_SCL), CFG_GPIO_IN);
	/* clock stretching wait up to 200 us */
	for (int i = 0; i < 40; i++) {
		if (rd32(tlmm_south + GPIO_IO(PIN_SCL)) & 1u) {
			break;
		}
		wait_us(5);
	}
}

static void
i2c_take(void)
{
	saved_sda_cfg = rd32(tlmm_south + GPIO_CFG(PIN_SDA));
	saved_scl_cfg = rd32(tlmm_south + GPIO_CFG(PIN_SCL));
	sda_high();
	scl_high();
	wait_us(10);
}

static void
i2c_give(void)
{
	sda_high();
	scl_high();
	wait_us(5);
	wr32(tlmm_south + GPIO_CFG(PIN_SDA), saved_sda_cfg);
	wr32(tlmm_south + GPIO_CFG(PIN_SCL), saved_scl_cfg);
}

static void
i2c_start(void)
{
	sda_high();
	scl_high();
	wait_us(5);
	sda_low();
	wait_us(5);
	scl_low();
	wait_us(5);
}

static void
i2c_stop(void)
{
	sda_low();
	wait_us(5);
	scl_high();
	wait_us(5);
	sda_high();
	wait_us(10);
}

static bool
i2c_write_byte(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		if ((byte >> bit) & 1u) {
			sda_high();
		} else {
			sda_low();
		}
		wait_us(3);
		scl_high();
		wait_us(5);
		scl_low();
		wait_us(2);
	}
	sda_high();
	wait_us(3);
	scl_high();
	wait_us(5);
	int nack = sda_read();
	scl_low();
	wait_us(3);
	return nack == 0;
}

static uint8_t
i2c_read_byte(bool ack)
{
	uint8_t byte = 0;
	sda_high();
	for (int bit = 7; bit >= 0; bit--) {
		wait_us(3);
		scl_high();
		wait_us(5);
		if (sda_read()) {
			byte |= (uint8_t)(1u << bit);
		}
		scl_low();
		wait_us(2);
	}
	if (ack) {
		sda_low();
	} else {
		sda_high();
	}
	wait_us(3);
	scl_high();
	wait_us(5);
	scl_low();
	sda_high();
	wait_us(3);
	return byte;
}

static bool
cs35_write(uint8_t addr, uint32_t reg, uint32_t val)
{
	bool ok;
	i2c_take();
	i2c_start();
	ok = i2c_write_byte((uint8_t)(addr << 1)) &&
	     i2c_write_byte((uint8_t)(reg >> 24)) &&
	     i2c_write_byte((uint8_t)(reg >> 16)) &&
	     i2c_write_byte((uint8_t)(reg >> 8)) &&
	     i2c_write_byte((uint8_t)reg) &&
	     i2c_write_byte((uint8_t)(val >> 24)) &&
	     i2c_write_byte((uint8_t)(val >> 16)) &&
	     i2c_write_byte((uint8_t)(val >> 8)) &&
	     i2c_write_byte((uint8_t)val);
	i2c_stop();
	i2c_give();
	return ok;
}

static bool
cs35_read(uint8_t addr, uint32_t reg, uint32_t *out)
{
	bool ok;
	uint32_t v = 0;
	i2c_take();
	i2c_start();
	ok = i2c_write_byte((uint8_t)(addr << 1)) &&
	     i2c_write_byte((uint8_t)(reg >> 24)) &&
	     i2c_write_byte((uint8_t)(reg >> 16)) &&
	     i2c_write_byte((uint8_t)(reg >> 8)) &&
	     i2c_write_byte((uint8_t)reg);
	if (ok) {
		i2c_start(); /* repeated start */
		ok = i2c_write_byte((uint8_t)((addr << 1) | 1u));
		if (ok) {
			v  = (uint32_t)i2c_read_byte(true)  << 24;
			v |= (uint32_t)i2c_read_byte(true)  << 16;
			v |= (uint32_t)i2c_read_byte(true)  << 8;
			v |= (uint32_t)i2c_read_byte(false);
		}
	}
	i2c_stop();
	i2c_give();
	if (ok && out != NULL) {
		*out = v;
	}
	return ok;
}


struct cs35l41_otp_packed_element_t {
	uint32_t reg;
	uint8_t shift;
	uint8_t size;
};

static const struct cs35l41_otp_packed_element_t otp_map_1[] = {
	/* addr         shift   size */
	{ 0x00002030,	0,	4 }, /*TRIM_OSC_FREQ_TRIM*/
	{ 0x00002030,	7,	1 }, /*TRIM_OSC_TRIM_DONE*/
	{ 0x0000208c,	24,	6 }, /*TST_DIGREG_VREF_TRIM*/
	{ 0x00002090,	14,	4 }, /*TST_REF_TRIM*/
	{ 0x00002090,	10,	4 }, /*TST_REF_TEMPCO_TRIM*/
	{ 0x0000300C,	11,	4 }, /*PLL_LDOA_TST_VREF_TRIM*/
	{ 0x0000394C,	23,	2 }, /*BST_ATEST_CM_VOFF*/
	{ 0x00003950,	0,	7 }, /*BST_ATRIM_IADC_OFFSET*/
	{ 0x00003950,	8,	7 }, /*BST_ATRIM_IADC_GAIN1*/
	{ 0x00003950,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET1*/
	{ 0x00003950,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN1*/
	{ 0x00003954,	0,	7 }, /*BST_ATRIM_IADC_OFFSET2*/
	{ 0x00003954,	8,	7 }, /*BST_ATRIM_IADC_GAIN2*/
	{ 0x00003954,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET2*/
	{ 0x00003954,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN2*/
	{ 0x00003958,	0,	7 }, /*BST_ATRIM_IADC_OFFSET3*/
	{ 0x00003958,	8,	7 }, /*BST_ATRIM_IADC_GAIN3*/
	{ 0x00003958,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET3*/
	{ 0x00003958,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN3*/
	{ 0x0000395C,	0,	7 }, /*BST_ATRIM_IADC_OFFSET4*/
	{ 0x0000395C,	8,	7 }, /*BST_ATRIM_IADC_GAIN4*/
	{ 0x0000395C,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET4*/
	{ 0x0000395C,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN4*/
	{ 0x0000416C,	0,	8 }, /*VMON_GAIN_OTP_VAL*/
	{ 0x00004160,	0,	7 }, /*VMON_OFFSET_OTP_VAL*/
	{ 0x0000416C,	8,	8 }, /*IMON_GAIN_OTP_VAL*/
	{ 0x00004160,	16,	10 }, /*IMON_OFFSET_OTP_VAL*/
	{ 0x0000416C,	16,	12 }, /*VMON_CM_GAIN_OTP_VAL*/
	{ 0x0000416C,	28,	1 }, /*VMON_CM_GAIN_SIGN_OTP_VAL*/
	{ 0x00004170,	0,	6 }, /*IMON_CAL_TEMPCO_OTP_VAL*/
	{ 0x00004170,	6,	1 }, /*IMON_CAL_TEMPCO_SIGN_OTP*/
	{ 0x00004170,	8,	6 }, /*IMON_CAL_TEMPCO2_OTP_VAL*/
	{ 0x00004170,	14,	1 }, /*IMON_CAL_TEMPCO2_DN_UPB_OTP_VAL*/
	{ 0x00004170,	16,	9 }, /*IMON_CAL_TEMPCO_TBASE_OTP_VAL*/
	{ 0x00004360,	0,	5 }, /*TEMP_GAIN_OTP_VAL*/
	{ 0x00004360,	6,	9 }, /*TEMP_OFFSET_OTP_VAL*/
	{ 0x00004448,	0,	8 }, /*VP_SARADC_OFFSET*/
	{ 0x00004448,	8,	8 }, /*VP_GAIN_INDEX*/
	{ 0x00004448,	16,	8 }, /*VBST_SARADC_OFFSET*/
	{ 0x00004448,	24,	8 }, /*VBST_GAIN_INDEX*/
	{ 0x0000444C,	0,	3 }, /*ANA_SELINVREF*/
	{ 0x00006E30,	0,	5 }, /*GAIN_ERR_COEFF_0*/
	{ 0x00006E30,	8,	5 }, /*GAIN_ERR_COEFF_1*/
	{ 0x00006E30,	16,	5 }, /*GAIN_ERR_COEFF_2*/
	{ 0x00006E30,	24,	5 }, /*GAIN_ERR_COEFF_3*/
	{ 0x00006E34,	0,	5 }, /*GAIN_ERR_COEFF_4*/
	{ 0x00006E34,	8,	5 }, /*GAIN_ERR_COEFF_5*/
	{ 0x00006E34,	16,	5 }, /*GAIN_ERR_COEFF_6*/
	{ 0x00006E34,	24,	5 }, /*GAIN_ERR_COEFF_7*/
	{ 0x00006E38,	0,	5 }, /*GAIN_ERR_COEFF_8*/
	{ 0x00006E38,	8,	5 }, /*GAIN_ERR_COEFF_9*/
	{ 0x00006E38,	16,	5 }, /*GAIN_ERR_COEFF_10*/
	{ 0x00006E38,	24,	5 }, /*GAIN_ERR_COEFF_11*/
	{ 0x00006E3C,	0,	5 }, /*GAIN_ERR_COEFF_12*/
	{ 0x00006E3C,	8,	5 }, /*GAIN_ERR_COEFF_13*/
	{ 0x00006E3C,	16,	5 }, /*GAIN_ERR_COEFF_14*/
	{ 0x00006E3C,	24,	5 }, /*GAIN_ERR_COEFF_15*/
	{ 0x00006E40,	0,	5 }, /*GAIN_ERR_COEFF_16*/
	{ 0x00006E40,	8,	5 }, /*GAIN_ERR_COEFF_17*/
	{ 0x00006E40,	16,	5 }, /*GAIN_ERR_COEFF_18*/
	{ 0x00006E40,	24,	5 }, /*GAIN_ERR_COEFF_19*/
	{ 0x00006E44,	0,	5 }, /*GAIN_ERR_COEFF_20*/
	{ 0x00006E48,	0,	10 }, /*VOFF_GAIN_0*/
	{ 0x00006E48,	10,	10 }, /*VOFF_GAIN_1*/
	{ 0x00006E48,	20,	10 }, /*VOFF_GAIN_2*/
	{ 0x00006E4C,	0,	10 }, /*VOFF_GAIN_3*/
	{ 0x00006E4C,	10,	10 }, /*VOFF_GAIN_4*/
	{ 0x00006E4C,	20,	10 }, /*VOFF_GAIN_5*/
	{ 0x00006E50,	0,	10 }, /*VOFF_GAIN_6*/
	{ 0x00006E50,	10,	10 }, /*VOFF_GAIN_7*/
	{ 0x00006E50,	20,	10 }, /*VOFF_GAIN_8*/
	{ 0x00006E54,	0,	10 }, /*VOFF_GAIN_9*/
	{ 0x00006E54,	10,	10 }, /*VOFF_GAIN_10*/
	{ 0x00006E54,	20,	10 }, /*VOFF_GAIN_11*/
	{ 0x00006E58,	0,	10 }, /*VOFF_GAIN_12*/
	{ 0x00006E58,	10,	10 }, /*VOFF_GAIN_13*/
	{ 0x00006E58,	20,	10 }, /*VOFF_GAIN_14*/
	{ 0x00006E5C,	0,	10 }, /*VOFF_GAIN_15*/
	{ 0x00006E5C,	10,	10 }, /*VOFF_GAIN_16*/
	{ 0x00006E5C,	20,	10 }, /*VOFF_GAIN_17*/
	{ 0x00006E60,	0,	10 }, /*VOFF_GAIN_18*/
	{ 0x00006E60,	10,	10 }, /*VOFF_GAIN_19*/
	{ 0x00006E60,	20,	10 }, /*VOFF_GAIN_20*/
	{ 0x00006E64,	0,	10 }, /*VOFF_INT1*/
	{ 0x00007418,	7,	5 }, /*DS_SPK_INT1_CAP_TRIM*/
	{ 0x0000741C,	0,	5 }, /*DS_SPK_INT2_CAP_TRIM*/
	{ 0x0000741C,	11,	4 }, /*DS_SPK_LPF_CAP_TRIM*/
	{ 0x0000741C,	19,	4 }, /*DS_SPK_QUAN_CAP_TRIM*/
	{ 0x00007434,	17,	1 }, /*FORCE_CAL*/
	{ 0x00007434,	18,	7 }, /*CAL_OVERRIDE*/
	{ 0x00007068,	0,	9 }, /*MODIX*/
	{ 0x0000410C,	7,	1 }, /*VIMON_DLY_NOT_COMB*/
	{ 0x0000400C,	0,	7 }, /*VIMON_DLY*/
	{ 0x00000000,	0,	1 }, /*extra bit*/
	{ 0x00017040,	0,	8 }, /*X_COORDINATE*/
	{ 0x00017040,	8,	8 }, /*Y_COORDINATE*/
	{ 0x00017040,	16,	8 }, /*WAFER_ID*/
	{ 0x00017040,	24,	8 }, /*DVS*/
	{ 0x00017044,	0,	24 }, /*LOT_NUMBER*/
};

static const struct cs35l41_otp_packed_element_t otp_map_2[] = {
	/* addr         shift   size */
	{ 0x00002030,	0,	4 }, /*TRIM_OSC_FREQ_TRIM*/
	{ 0x00002030,	7,	1 }, /*TRIM_OSC_TRIM_DONE*/
	{ 0x0000208c,	24,	6 }, /*TST_DIGREG_VREF_TRIM*/
	{ 0x00002090,	14,	4 }, /*TST_REF_TRIM*/
	{ 0x00002090,	10,	4 }, /*TST_REF_TEMPCO_TRIM*/
	{ 0x0000300C,	11,	4 }, /*PLL_LDOA_TST_VREF_TRIM*/
	{ 0x0000394C,	23,	2 }, /*BST_ATEST_CM_VOFF*/
	{ 0x00003950,	0,	7 }, /*BST_ATRIM_IADC_OFFSET*/
	{ 0x00003950,	8,	7 }, /*BST_ATRIM_IADC_GAIN1*/
	{ 0x00003950,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET1*/
	{ 0x00003950,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN1*/
	{ 0x00003954,	0,	7 }, /*BST_ATRIM_IADC_OFFSET2*/
	{ 0x00003954,	8,	7 }, /*BST_ATRIM_IADC_GAIN2*/
	{ 0x00003954,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET2*/
	{ 0x00003954,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN2*/
	{ 0x00003958,	0,	7 }, /*BST_ATRIM_IADC_OFFSET3*/
	{ 0x00003958,	8,	7 }, /*BST_ATRIM_IADC_GAIN3*/
	{ 0x00003958,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET3*/
	{ 0x00003958,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN3*/
	{ 0x0000395C,	0,	7 }, /*BST_ATRIM_IADC_OFFSET4*/
	{ 0x0000395C,	8,	7 }, /*BST_ATRIM_IADC_GAIN4*/
	{ 0x0000395C,	16,	8 }, /*BST_ATRIM_IPKCOMP_OFFSET4*/
	{ 0x0000395C,	24,	8 }, /*BST_ATRIM_IPKCOMP_GAIN4*/
	{ 0x0000416C,	0,	8 }, /*VMON_GAIN_OTP_VAL*/
	{ 0x00004160,	0,	7 }, /*VMON_OFFSET_OTP_VAL*/
	{ 0x0000416C,	8,	8 }, /*IMON_GAIN_OTP_VAL*/
	{ 0x00004160,	16,	10 }, /*IMON_OFFSET_OTP_VAL*/
	{ 0x0000416C,	16,	12 }, /*VMON_CM_GAIN_OTP_VAL*/
	{ 0x0000416C,	28,	1 }, /*VMON_CM_GAIN_SIGN_OTP_VAL*/
	{ 0x00004170,	0,	6 }, /*IMON_CAL_TEMPCO_OTP_VAL*/
	{ 0x00004170,	6,	1 }, /*IMON_CAL_TEMPCO_SIGN_OTP*/
	{ 0x00004170,	8,	6 }, /*IMON_CAL_TEMPCO2_OTP_VAL*/
	{ 0x00004170,	14,	1 }, /*IMON_CAL_TEMPCO2_DN_UPB_OTP_VAL*/
	{ 0x00004170,	16,	9 }, /*IMON_CAL_TEMPCO_TBASE_OTP_VAL*/
	{ 0x00004360,	0,	5 }, /*TEMP_GAIN_OTP_VAL*/
	{ 0x00004360,	6,	9 }, /*TEMP_OFFSET_OTP_VAL*/
	{ 0x00004448,	0,	8 }, /*VP_SARADC_OFFSET*/
	{ 0x00004448,	8,	8 }, /*VP_GAIN_INDEX*/
	{ 0x00004448,	16,	8 }, /*VBST_SARADC_OFFSET*/
	{ 0x00004448,	24,	8 }, /*VBST_GAIN_INDEX*/
	{ 0x0000444C,	0,	3 }, /*ANA_SELINVREF*/
	{ 0x00006E30,	0,	5 }, /*GAIN_ERR_COEFF_0*/
	{ 0x00006E30,	8,	5 }, /*GAIN_ERR_COEFF_1*/
	{ 0x00006E30,	16,	5 }, /*GAIN_ERR_COEFF_2*/
	{ 0x00006E30,	24,	5 }, /*GAIN_ERR_COEFF_3*/
	{ 0x00006E34,	0,	5 }, /*GAIN_ERR_COEFF_4*/
	{ 0x00006E34,	8,	5 }, /*GAIN_ERR_COEFF_5*/
	{ 0x00006E34,	16,	5 }, /*GAIN_ERR_COEFF_6*/
	{ 0x00006E34,	24,	5 }, /*GAIN_ERR_COEFF_7*/
	{ 0x00006E38,	0,	5 }, /*GAIN_ERR_COEFF_8*/
	{ 0x00006E38,	8,	5 }, /*GAIN_ERR_COEFF_9*/
	{ 0x00006E38,	16,	5 }, /*GAIN_ERR_COEFF_10*/
	{ 0x00006E38,	24,	5 }, /*GAIN_ERR_COEFF_11*/
	{ 0x00006E3C,	0,	5 }, /*GAIN_ERR_COEFF_12*/
	{ 0x00006E3C,	8,	5 }, /*GAIN_ERR_COEFF_13*/
	{ 0x00006E3C,	16,	5 }, /*GAIN_ERR_COEFF_14*/
	{ 0x00006E3C,	24,	5 }, /*GAIN_ERR_COEFF_15*/
	{ 0x00006E40,	0,	5 }, /*GAIN_ERR_COEFF_16*/
	{ 0x00006E40,	8,	5 }, /*GAIN_ERR_COEFF_17*/
	{ 0x00006E40,	16,	5 }, /*GAIN_ERR_COEFF_18*/
	{ 0x00006E40,	24,	5 }, /*GAIN_ERR_COEFF_19*/
	{ 0x00006E44,	0,	5 }, /*GAIN_ERR_COEFF_20*/
	{ 0x00006E48,	0,	10 }, /*VOFF_GAIN_0*/
	{ 0x00006E48,	10,	10 }, /*VOFF_GAIN_1*/
	{ 0x00006E48,	20,	10 }, /*VOFF_GAIN_2*/
	{ 0x00006E4C,	0,	10 }, /*VOFF_GAIN_3*/
	{ 0x00006E4C,	10,	10 }, /*VOFF_GAIN_4*/
	{ 0x00006E4C,	20,	10 }, /*VOFF_GAIN_5*/
	{ 0x00006E50,	0,	10 }, /*VOFF_GAIN_6*/
	{ 0x00006E50,	10,	10 }, /*VOFF_GAIN_7*/
	{ 0x00006E50,	20,	10 }, /*VOFF_GAIN_8*/
	{ 0x00006E54,	0,	10 }, /*VOFF_GAIN_9*/
	{ 0x00006E54,	10,	10 }, /*VOFF_GAIN_10*/
	{ 0x00006E54,	20,	10 }, /*VOFF_GAIN_11*/
	{ 0x00006E58,	0,	10 }, /*VOFF_GAIN_12*/
	{ 0x00006E58,	10,	10 }, /*VOFF_GAIN_13*/
	{ 0x00006E58,	20,	10 }, /*VOFF_GAIN_14*/
	{ 0x00006E5C,	0,	10 }, /*VOFF_GAIN_15*/
	{ 0x00006E5C,	10,	10 }, /*VOFF_GAIN_16*/
	{ 0x00006E5C,	20,	10 }, /*VOFF_GAIN_17*/
	{ 0x00006E60,	0,	10 }, /*VOFF_GAIN_18*/
	{ 0x00006E60,	10,	10 }, /*VOFF_GAIN_19*/
	{ 0x00006E60,	20,	10 }, /*VOFF_GAIN_20*/
	{ 0x00006E64,	0,	10 }, /*VOFF_INT1*/
	{ 0x00007418,	7,	5 }, /*DS_SPK_INT1_CAP_TRIM*/
	{ 0x0000741C,	0,	5 }, /*DS_SPK_INT2_CAP_TRIM*/
	{ 0x0000741C,	11,	4 }, /*DS_SPK_LPF_CAP_TRIM*/
	{ 0x0000741C,	19,	4 }, /*DS_SPK_QUAN_CAP_TRIM*/
	{ 0x00007434,	17,	1 }, /*FORCE_CAL*/
	{ 0x00007434,	18,	7 }, /*CAL_OVERRIDE*/
	{ 0x00007068,	0,	9 }, /*MODIX*/
	{ 0x0000410C,	7,	1 }, /*VIMON_DLY_NOT_COMB*/
	{ 0x0000400C,	0,	7 }, /*VIMON_DLY*/
	{ 0x00004000,	11,	1 }, /*VMON_POL*/
	{ 0x00017040,	0,	8 }, /*X_COORDINATE*/
	{ 0x00017040,	8,	8 }, /*Y_COORDINATE*/
	{ 0x00017040,	16,	8 }, /*WAFER_ID*/
	{ 0x00017040,	24,	8 }, /*DVS*/
	{ 0x00017044,	0,	24 }, /*LOT_NUMBER*/
};

static void
cs35_update_bits(uint8_t addr, uint32_t reg, uint32_t mask, uint32_t val)
{
	uint32_t cur = 0;
	if (!cs35_read(addr, reg, &cur)) return;
	cur = (cur & ~mask) | (val & mask);
	(void)cs35_write(addr, reg, cur);
}

static void
cs35_otp_unpack(uint8_t addr)
{
	uint32_t otpid = 0, otp_mem[32];
	if (!cs35_read(addr, 0x00000010u, &otpid)) return;
	const struct cs35l41_otp_packed_element_t *map = NULL;
	size_t count = 0;
	int bit_offset = 16, word_offset = 2;
	if (otpid == 1 || otpid == 2) {
		map = otp_map_1; count = sizeof(otp_map_1) / sizeof(otp_map_1[0]);
		bit_offset = 16; word_offset = 2;
	} else if (otpid == 3 || otpid == 15 || otpid == 22 || otpid == 30) {
		map = otp_map_2; count = sizeof(otp_map_2) / sizeof(otp_map_2[0]);
		bit_offset = 16; word_offset = 2;
	} else {
		say("speaker: cs35l41 0x%x: unknown OTPID=%u (skipping unpack)\n", addr, otpid);
		return;
	}
	for (int w = 0; w < 32; w++) {
		otp_mem[w] = 0;
		(void)cs35_read(addr, 0x00000400u + 4u * (uint32_t)w, &otp_mem[w]);
	}
	for (size_t i = 0; i < count; i++) {
		uint32_t sz = map[i].size;
		uint32_t otp_val = 0;
		if (bit_offset + (int)sz - 1 >= 32) {
			uint32_t lo_bits = 32u - (uint32_t)bit_offset;
			uint32_t hi_bits = sz - lo_bits;
			otp_val = (otp_mem[word_offset] >> bit_offset) & ((lo_bits == 32) ? 0xffffffffu : ((1u << lo_bits) - 1u));
			word_offset++;
			otp_val |= (otp_mem[word_offset] & ((1u << hi_bits) - 1u)) << lo_bits;
			bit_offset = (int)hi_bits;
		} else if (sz > 0) {
			uint32_t m = (sz == 32) ? 0xffffffffu : ((1u << sz) - 1u);
			otp_val = (otp_mem[word_offset] >> bit_offset) & m;
			bit_offset += (int)sz;
		}
		if (bit_offset == 32) { bit_offset = 0; word_offset++; }
		if (map[i].reg != 0 && sz > 0) {
			uint32_t m = ((sz == 32) ? 0xffffffffu : ((1u << sz) - 1u)) << map[i].shift;
			cs35_update_bits(addr, map[i].reg, m, otp_val << map[i].shift);
		}
	}
	say("speaker: cs35l41 0x%x: unpacked OTPID=%u (%zu trims)\n", addr, otpid, count);
}

static bool
cs35_pup_patch(uint8_t addr)
{
	return cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x00000055u) &&
	       cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x000000AAu) &&
	       cs35_write(addr, 0x00002084u,          0x002F1AA0u) &&
	       cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x000000CCu) &&
	       cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x00000033u);
}

static void
cs35_pdn_patch(uint8_t addr)
{
	(void)cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x00000055u);
	(void)cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x000000AAu);
	(void)cs35_write(addr, 0x00002084u,          0x002F1AA3u);
	(void)cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x000000CCu);
	(void)cs35_write(addr, CS35L41_TEST_KEY_CTL, 0x00000033u);
}

static void
ensure_tlmm(void)
{
	if (tlmm_south == 0) {
		tlmm_south = ml_io_map(TLMM_SOUTH_PHYS, TLMM_SOUTH_SIZE);
	}
}

static void
reset_amp_gpio(unsigned pin, bool high)
{
	wr32(tlmm_south + GPIO_CFG(pin), CFG_GPIO_OUT);
	wr32(tlmm_south + GPIO_IO(pin), high ? 2u : 0u);
}

/* ---- Public hakios.audio.h speaker interface ---- */

bool
hakios_speaker_prepare(const uint8_t *acf __unused, uint64_t size __unused)
{
	int found = 0;

	ensure_tlmm();
	if (tlmm_south == 0) {
		say("speaker: cs35l41: cannot map TLMM SOUTH\n");
		return false;
	}

	/* Hardware reset both CS35L41 chips */
	for (unsigned i = 0; i < 2; i++) {
		amps[i].present = false;
		amps[i].running = false;
		reset_amp_gpio(amps[i].rst_pin, false);
	}
	sleep_ms(3);
	for (unsigned i = 0; i < 2; i++) {
		reset_amp_gpio(amps[i].rst_pin, true);
	}
	sleep_ms(5);

	for (unsigned i = 0; i < 2; i++) {
		uint32_t devid = 0, revid = 0;
		uint8_t a = amps[i].addr;

		if (!cs35_read(a, CS35L41_DEVID, &devid) || !cs35_read(a, CS35L41_REVID, &revid)) {
			say("speaker: cs35l41 %s: no I2C response\n", amps[i].name);
			continue;
		}
		say("speaker: cs35l41 %s: DEVID=%#x REVID=%#x (slot %u)\n", amps[i].name, devid, revid, amps[i].slot);

		/* 1. Rev A0 errata + OTP unpack + Samsung fsync errata under 16-bit test key (0x5555/0xAAAA) */
		(void)cs35_write(a, CS35L41_TEST_KEY_CTL, 0x00005555u);
		(void)cs35_write(a, CS35L41_TEST_KEY_CTL, 0x0000AAAAu);
		(void)cs35_write(a, 0x00003854u, 0x05180240u);
		(void)cs35_write(a, 0x00004100u, 0x00000000u); /* VIMON_SPKMON_RESYNC */
		(void)cs35_write(a, 0x00004310u, 0x00000000u);
		(void)cs35_write(a, 0x00004400u, 0x00000000u); /* VPVBST_FS_SEL */
		(void)cs35_write(a, 0x00007418u, 0x9091A1C8u); /* OTP_TRIM_30 */
		(void)cs35_write(a, 0x00003014u, 0x0200EE0Eu);
		(void)cs35_write(a, 0x0000381Cu, 0x00000051u); /* BSTCVRT_DCM_CTRL */
		(void)cs35_write(a, 0x00000054u, 0x00000004u);
		(void)cs35_write(a, 0x00004854u, 0x01010000u); /* CS35L41_ASP_CONTROL4 (fsync errata) */
		(void)cs35_write(a, 0x02BC1000u, 0x00000000u); /* DSP1_CCM_CORE_CTRL = 0 */
		cs35_otp_unpack(a);
		/* FS monitor for 6.144 MHz SCLK (written while test key unlocked!) */
		(void)cs35_write(a, 0x00002d10u, 16u | (36u << 12));
		(void)cs35_write(a, CS35L41_TEST_KEY_CTL, 0x0000CCCCu);
		(void)cs35_write(a, CS35L41_TEST_KEY_CTL, 0x00003333u);

		/* 2. Boost config (1.0 uH, 4.1 A peak current) */
		cs35_update_bits(a, 0x00003810u, 0xffffu, 0x24u | (0x24u << 8));      /* BSTCVRT_COEFF */
		cs35_update_bits(a, 0x00003814u, 0xff03u, (0x75u << 8) | 0u);         /* BSTCVRT_SLOPE_LBST */
		cs35_update_bits(a, CS35L41_BSTCVRT_PEAK_CUR, 0x7fu, 0x42u);          /* 4100 mA */
		cs35_update_bits(a, CS35L41_SP_HIZ_CTRL, 0x3u, 3u);

		/* 3. DAI: DSP_A (0), slave, IB_NF (SCLK_INV = 0x40), 32-bit slot width, 32-bit WL, 48 kHz (GLOBAL_FS = 0x03!) */
		cs35_update_bits(a, CS35L41_SP_FORMAT, 0x0700u | 0x10u | 0x01u | 0x40u | 0x04u | 0xff000000u,
		    (32u << 24) | 0x40u);
		cs35_update_bits(a, CS35L41_SP_RX_WL, 0x3fu, 32u);
		cs35_update_bits(a, CS35L41_GLOBAL_CLK_CTRL, 0x1fu, 0x03u);           /* 0x03 = 48 kHz! */

		/* 4. Slot & ASP bypass routing (ASPRX1 -> DAC) */
		cs35_update_bits(a, CS35L41_SP_FRAME_RX_SLOT, 0x3f3fu, (uint32_t)amps[i].slot | ((uint32_t)amps[i].slot << 8));
		cs35_update_bits(a, CS35L41_DAC_PCM1_SRC, 0x7fu, 0x08u);              /* ASPRX1 -> DAC */

		/* 5. PLL from SCLK 6.144 MHz (cfg 0x28) */
		cs35_update_bits(a, 0x00004804u, 0x3fu, 0x28u);                       /* SP_RATE_CTRL = 6.144 MHz */
		cs35_update_bits(a, CS35L41_PLL_CLK_CTRL, 0x0800u, 0x0800u);
		cs35_update_bits(a, CS35L41_PLL_CLK_CTRL, 0x07e0u, 0x28u << 5);
		cs35_update_bits(a, CS35L41_PLL_CLK_CTRL, 0x10u, 0u);
		cs35_update_bits(a, CS35L41_PLL_CLK_CTRL, 0x07u, 0u);
		cs35_update_bits(a, CS35L41_PLL_CLK_CTRL, 0x0800u, 0u);
		cs35_update_bits(a, CS35L41_PLL_CLK_CTRL, 0x10u, 0x10u);

		/* 6. Gain 17, muted, DRE + Class-H on, ASP RX1 enabled */
		cs35_update_bits(a, CS35L41_AMP_GAIN_CTRL, 0x1fu << 5, 17u << 5);
		cs35_update_bits(a, CS35L41_AMP_DIG_VOL_CTRL, 0x7ffu << 3, CS35L41_VOL_MUTE);
		cs35_update_bits(a, 0x00002024u, 0x10u, 0x10u);                       /* AMP_OUT_MUTE = 1 until start */
		cs35_update_bits(a, CS35L41_PWR_CTRL3, (1u << 20) | (1u << 4), (1u << 20) | (1u << 4));
		cs35_update_bits(a, CS35L41_SP_ENABLES, 1u << 16, 1u << 16);          /* ASP_RX1_EN */

		amps[i].present = true;
		found++;
	}

	current_below = 816;
	say("speaker: cs35l41: %d of 2 amplifiers prepared (48kHz=0x03, 6.144MHz, ASP bypass)\n", found);
	return found > 0;
}

bool
hakios_speaker_start(void)
{
	int started = 0;

	for (unsigned i = 0; i < 2; i++) {
		if (!amps[i].present) {
			continue;
		}
		uint8_t a = amps[i].addr;
		uint32_t irq1 = 0, pwr2 = 0, clk = 0;

		/* Exact sweet_cs35l41.c start: PWR_CTRL2 (AMP_EN + BST_EN=2), pup_patch, GLOBAL_EN=1, unmute */
		cs35_update_bits(a, CS35L41_PWR_CTRL2, 0x31u, 0x21u);
		(void)cs35_pup_patch(a);
		cs35_update_bits(a, CS35L41_PWR_CTRL1, 1u, 1u);
		sleep_ms(3);
		cs35_update_bits(a, 0x00002024u, 0x10u, 0u); /* AMP_OUT_MUTE off! */

		amps[i].running = true;
		started++;
		(void)cs35_read(a, CS35L41_IRQ1_STATUS1, &irq1);
		(void)cs35_read(a, CS35L41_PWR_CTRL2, &pwr2);
		(void)cs35_read(a, CS35L41_GLOBAL_CLK_CTRL, &clk);
		say("speaker: cs35l41 %s: ON (IRQ1=%#x PWR2=%#x GCLK=%#x)\n", amps[i].name, irq1, pwr2, clk);
	}
	return started > 0;
}

bool
hakios_speaker_volume(uint32_t below, uint32_t step_ms __unused)
{
	if (below > 816) {
		below = 816;
	}
	uint32_t code = (below >= 816) ? 0x4cfu : ((0x800u - below) & 0x7ffu);

	for (unsigned i = 0; i < 2; i++) {
		if (!amps[i].present) {
			continue;
		}
		cs35_update_bits(amps[i].addr, CS35L41_AMP_DIG_VOL_CTRL, 0x7ffu << 3, code << 3);
	}
	current_below = below;
	return true;
}

bool
hakios_speaker_healthy(void)
{
	return amps[0].present || amps[1].present;
}

uint32_t
hakios_speaker_monitor(bool tell __unused)
{
	return 0;
}

void
hakios_speaker_stop(void)
{
	for (unsigned i = 0; i < 2; i++) {
		if (!amps[i].running) {
			continue;
		}
		uint8_t a = amps[i].addr;
		cs35_update_bits(a, 0x00002024u, 0x10u, 0x10u);
		cs35_update_bits(a, CS35L41_PWR_CTRL1, 1u, 0u);
		sleep_ms(5);
		cs35_pdn_patch(a);
		cs35_update_bits(a, CS35L41_PWR_CTRL2, 0x01u, 0u);
		amps[i].running = false;
	}
}

void
hakios_speaker_quiesce(void)
{
	leaving = true;
	hakios_speaker_stop();
}

void
hakios_speaker_init(void)
{
	uint32_t probe = 0;
	if (PE_parse_boot_argn("speaker_probe", &probe, sizeof(probe)) && probe > 0) {
		(void)hakios_speaker_prepare(NULL, 0);
	}
}
