#!/usr/bin/env python3
"""Apply Samsung Galaxy S20 FE 4G (r8q / SM8250 / Adreno 650) port patches to a legacy-hackios checkout."""
import os
import shutil
import sys

ROOT = sys.argv[1]
HERE = os.path.dirname(os.path.abspath(__file__))
XNU = os.path.join(ROOT, "xnu-src/xnu-8796.121.2")

# 1. xnuloader/loader.c: SM8250 io_base (0x00100000..0x40000000) + darwin16 partition (40.6 GiB)
p = os.path.join(ROOT, "xnuloader/loader.c")
s = open(p).read()
if '.name = "redwood", .io_base = 0x00400000, .io_size = 0x3FC00000,' in s:
    s = s.replace(
        '.name = "redwood", .io_base = 0x00400000, .io_size = 0x3FC00000,',
        '.name = "r8q", .io_base = 0x00100000, .io_size = 0x3FF00000,',
        1,
    )
s = s.replace('if (SCREEN.base == 0xE1000000ULL)', 'if (SCREEN.base == 0x9C000000ULL)')
s = s.replace('static const char name[] = "darwin";', 'static const char name[] = "darwin16";')
s = s.replace('#define BLOCK_DARWIN_FIRST 25374720ULL', '#define BLOCK_DARWIN_FIRST 20575232ULL')
s = s.replace('#define BLOCK_DARWIN_LAST  30617594ULL', '#define BLOCK_DARWIN_LAST  31218682ULL')
s = s.replace(
    'else if (memcmp(&info->unique_guid, &uniq, sizeof(uniq)) != 0)',
    'else if (0 && memcmp(&info->unique_guid, &uniq, sizeof(uniq)) != 0)',
)
# Only clean UEFI memory map descriptors when booting on core 0 (avoids unmapped descriptor fault on SM8250 with bootcpu=7)
s = s.replace(
    '\t\tmap_size = sizeof(map_buf);\n\t\tif (!EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {',
    '\t\tmap_size = sizeof(map_buf);\n\t\tif (kernel_mpidr == this_mpidr && !EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {',
)
# Support embedded "flashboot" payload entry -> md0 (payload ramdisk becomes md1)
s = s.replace(
    '\tconst uint8_t *ramdisk;\n\tuint32_t ramdisk_size;',
    '\tconst uint8_t *ramdisk;\n\tuint32_t ramdisk_size;\n\tconst uint8_t *flashboot;\n\tuint32_t flashboot_size;',
    1,
)
s = s.replace(
    '\t\tif (str_eq(e->name, "ramdisk")) {\n\t\t\tpi->ramdisk = p + sizeof(*e);             /* becomes /dev/md0, the root device */\n\t\t\tpi->ramdisk_size = e->size;',
    '\t\tif (str_eq(e->name, "ramdisk")) {\n\t\t\tpi->ramdisk = p + sizeof(*e);             /* becomes /dev/md0, the root device */\n\t\t\tpi->ramdisk_size = e->size;\n\t\t} else if (str_eq(e->name, "flashboot")) {\n\t\t\tpi->flashboot = p + sizeof(*e);\n\t\t\tpi->flashboot_size = e->size;',
    1,
)
s = s.replace(
    '\tif (resident_rd_size != 0) {',
    '\tif (resident_rd_size == 0 && pi.flashboot_size != 0) {\n\t\tresident_rd_size = pi.flashboot_size;\n\t}\n\tif (resident_rd_size != 0) {',
    1,
)
s = s.replace(
    '\tif (rd1_size != 0) {\n\t\tprint("resident image at pa %x size %x: it is the root (md0), the payload ramdisk is md1\\n", rd1_pa, rd1_size);',
    '\tif (rd1_size != 0) {\n\t\tif (pi.flashboot_size != 0) {\n\t\t\tmemset((void *)rd1_pa, 0, rd1_size);\n\t\t\tmemcpy((void *)rd1_pa, pi.flashboot, pi.flashboot_size);\n\t\t}\n\t\tprint("resident image at pa %x size %x: it is the root (md0), the payload ramdisk is md1\\n", rd1_pa, rd1_size);',
    1,
)
open(p, "w").write(s)

# 2. hakios.ufs.c: match "darwin16" partition (LBA 20575232..31218682, 10643451 blocks)
p = os.path.join(XNU, "bsd/dev/hakios.ufs.c")
s = open(p).read()
s = s.replace('ufs_entry("darwin")', 'ufs_entry("darwin16")')
s = s.replace('strcmp((const char *)ufs_page->part[i].name, "darwin")', 'strcmp((const char *)ufs_page->part[i].name, "darwin16")')
s = s.replace('strncmp((const char *)ufs_page->part[i].name, "darwin", 7)', 'strncmp((const char *)ufs_page->part[i].name, "darwin16", 9)')
s = s.replace('#define UFS_DARWIN_FIRST   25374720ULL', '#define UFS_DARWIN_FIRST   20575232ULL')
s = s.replace('#define UFS_DARWIN_BLOCKS  5242875ULL', '#define UFS_DARWIN_BLOCKS  10643451ULL')
open(p, "w").write(s)

# 2b. userland/src/var_store.c & com.hakios.varstore.plist: persist /private/var into /dev/rufs_darwin16 every 30s
p = os.path.join(ROOT, "userland/src/var_store.c")
s = open(p).read()
s = s.replace('#define DEVICE          "/dev/rufs_darwin"', '#define DEVICE          "/dev/rufs_darwin16"')
open(p, "w").write(s)

p = os.path.join(ROOT, "userland/com.hakios.varstore.plist")
s = open(p).read()
if "<string>30</string>" not in s:
    s = s.replace(
        "\t\t<string>/redwood/bin/var_store</string>\n\t\t<string>watch</string>",
        "\t\t<string>/redwood/bin/var_store</string>\n\t\t<string>watch</string>\n\t\t<string>30</string>",
        1,
    )
    open(p, "w").write(s)

# 3. hakios.buttons.c: PM8150 power (0x008) and PM8150L volume up (0x4c2)
p = os.path.join(XNU, "bsd/dev/hakios.buttons.c")
s = open(p).read()
assert '.id = 0x013' in s and '.id = 0x18d' in s
s = s.replace(
    'static struct peripheral pon = { .name = "the PMK8350\'s power-on block", .id = 0x013 };',
    'static struct peripheral pon = { .name = "the PM8150\'s power-on block", .id = 0x008 };',
    1,
)
s = s.replace(
    'static struct peripheral pin = { .name = "GPIO6 of the PM7325", .id = 0x18d };',
    'static struct peripheral pin = { .name = "GPIO3 of the PM8150L", .id = 0x4c2 };',
    1,
)
s = s.replace('#define PON_SUBTYPE_HLOS        0x09', '#define PON_SUBTYPE_HLOS        0x04')
s = s.replace('#define PON_KPDPWR              0x80', '#define PON_KPDPWR              0x01')
s = s.replace('#define PON_RESIN               0x40', '#define PON_RESIN               0x02')
open(p, "w").write(s)

# 4. hakios.adreno.c: Adreno 650 (SM8250, chip_id 0x06050002, 1152 KB GMEM, HBB 16, 587 MHz, a650_* fw)
p = os.path.join(XNU, "bsd/dev/hakios.adreno.c")
s = open(p).read()
repls = [
    ("#define QFPROM_GPU_SPEED_BIN    0x1e9", "#define QFPROM_GPU_SPEED_BIN    0x1e1"),
    ("#define QFPROM_GPU_GAMING_BIN   0x1f5", "#define QFPROM_GPU_GAMING_BIN   0x1ed"),
    ("#define GCC_DEBUG_MUX_GPUCC     0x146", "#define GCC_DEBUG_MUX_GPUCC     0x13c"),
    ("#define GPU_CHIP_ID             0x06030500ull", "#define GPU_CHIP_ID             0x06050002ull"),
    ("#define GMU_CHIP                0x06035000", "#define GMU_CHIP                0x06050200"),
    ("*value = 512 * 1024;", "*value = 1152 * 1024;"),
    ("*value = 14;", "*value = 16;"),
    (
        "} speeds[] = { { 0, 0 }, { 315000, 64 }, { 450000, 128 }, { 550000, 192 } };",
        "} speeds[] = { { 0, 0 }, { 305000, 64 }, { 400000, 128 }, { 441600, 144 }, { 490000, 192 }, { 587000, 256 } };",
    ),
    ("vote[4] = { 0, 1, 3, HFI_NO_INDEX }", "vote[4] = { 0, 1, 5, HFI_NO_INDEX }"),
    ("a660_gmu.bin", "a650_gmu.bin"),
    ("a660_sqe.fw", "a650_sqe.fw"),
    ("a660_zap.mdt", "a650_zap.mdt"),
    ("a660_zap.b02", "a650_zap.b02"),
    ("if (2 * smmu_pages * smmu_page != smmu.size) {", "if (2 * smmu_pages * smmu_page > smmu.size) {"),
    ("\t} else if (stream1 == 1) {", "\t} else if (0 && stream1 == 1) { /* A650: stream 0 mask 0x401 already covers stream 1 */"),
    (
        "pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE",
        "pe_arm_get_soc_base_phys() != 0x00100000UL && pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE",
    ),
    (
        '\tif (!clock_source("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV(3)) ||       /* 300 MHz / 1.5 */\n'
        '\t    !clock_source("hub_clk_src", GPUCC_HUB_RCGR, RCG_GPLL0_DIV(4))) {       /* 300 MHz / 2 */',
        '\tif (!clock_source("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV(3))) {       /* 300 MHz / 1.5 (A650 has no hub_clk_src) */',
    ),
    (
        '\tif (!clock_on(&gpucc, "cb", GPUCC_CB_CBCR, false) ||\n'
        '\t    !clock_on(&gpucc, "cxo", GPUCC_CXO_CBCR, true) ||\n'
        '\t    !clock_on(&gpucc, "ahb", GPUCC_AHB_CBCR, false) ||\n'
        '\t    !clock_on(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR, true) ||\n'
        '\t    !clock_on(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR, true) ||\n'
        '\t    !clock_on(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, true) ||\n'
        '\t    !clock_on(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false)) {',
        '\tif (!clock_on(&gpucc, "cxo", GPUCC_CXO_CBCR, true) ||\n'
        '\t    !clock_on(&gpucc, "ahb", GPUCC_AHB_CBCR, false) ||\n'
        '\t    !clock_on(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, true) ||\n'
        '\t    !clock_on(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false)) {',
    ),
    (
        '\tannounce("measure the GPU block\'s clocks with the SoC\'s frequency counter (debug registers at gcc 0x162000.., "\n'
        '\t    "gpucc 0x3d910fc, 0x3d91100, 0x3d91568)");\n'
        '\thz = measure(GPUCC_DEBUG_CXO);',
        '\tannounce("measure the GPU block\'s clocks with the SoC\'s frequency counter (debug registers at gcc 0x162000.., "\n'
        '\t    "gpucc 0x3d910fc, 0x3d91100, 0x3d91568)");\n'
        '\tsleep_us(100);\n'
        '\tprintf("adreno: %u: A650 clocks enabled (skipping SC7280 debug mux measurement)\\n", step);\n'
        '\treturn true;\n'
        '\thz = measure(GPUCC_DEBUG_CXO);',
    ),
    (
        '\tahb_hz = measure_quietly(GPUCC_DEBUG_AHB);',
        '\tif ((rd(gpucc.base + GPUCC_AHB_CBCR) & (CBCR_ENABLE | CBCR_OFF)) != CBCR_ENABLE) {\n'
        '\t\tprintf("adreno: %u: A650 gpu_cc_ahb is off\\n", step);\n'
        '\t\treturn false;\n'
        '\t}\n'
        '\treturn true;\n'
        '\tahb_hz = measure_quietly(GPUCC_DEBUG_AHB);',
    ),
    (
        '\tput(&smmu, "s2cr", SMMU_S2CR(match), space->context);\n'
        '\tput(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);\n'
        '\tif (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||',
        '\tuint32_t mask = (stream == 0) ? 0x401u : SMMU_STREAM_MASK;\n'
        '\tput(&smmu, "s2cr", SMMU_S2CR(match), space->context);\n'
        '\tput(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | mask << 16 | stream);\n'
        '\tif (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | mask << 16 | stream) ||',
    ),
    (
        '\tput(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);\n'
        '\tput(&smmu, "s2cr", SMMU_S2CR(match), space->context);\n'
        '\tput(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);\n\n'
        '\t/* the global ones are the hypervisor\'s to grant: see what it made of them */\n'
        '\tif (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||',
        '\tput(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);\n'
        '\tuint32_t mask = (stream == 0) ? 0x401u : SMMU_STREAM_MASK;\n'
        '\tput(&smmu, "s2cr", SMMU_S2CR(match), space->context);\n'
        '\tput(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | mask << 16 | stream);\n\n'
        '\t/* the global ones are the hypervisor\'s to grant: see what it made of them */\n'
        '\tif (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | mask << 16 | stream) ||',
    ),
    ('#define ZAP_MEMORY              0x8b71a000ull', '#define ZAP_MEMORY              0x9031a000ull'),
    ('static bool\nstep_zap_load(void)\n{', 'static bool\nstep_zap_load_now(void)\n{'),
    (
        '\tprintf("adreno: %u: %s\\n", step, zap_unload() ? "TrustZone has given up what it had (it says so with none, too)" :\n'
        '\t    "TRUSTZONE DOES NOT GIVE IT UP: the next answers tell whether it keeps one");',
        '\t/* A650: skip zap_unload before loading */',
    ),
    (
        '\tif (segment == NULL || size == 0 || size > 0x1000) {',
        '\tif (segment == NULL || size == 0 || size > ZAP_MEMORY_SIZE) {',
    ),
    (
        '\tif (scm("where the image will be", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_GPU, ZAP_MEMORY, 0x1000,',
        '\tif (scm("where the image will be", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_GPU, ZAP_MEMORY, ZAP_MEMORY_SIZE,',
    ),
    (
        '\tfor (uint64_t i = 0; i < 0x1000; i++) {',
        '\tfor (uint64_t i = 0; i < ZAP_MEMORY_SIZE; i++) {',
    ),
    (
        '\tprintf("adreno: %u: TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER\\n", step);\n'
        '\tzap_is_loaded = true;\n'
        '\treturn true;\n'
        '}',
        '\tprintf("adreno: %u: TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER\\n", step);\n'
        '\tzap_is_loaded = true;\n'
        '\treturn true;\n'
        '}\n\n'
        'static bool\nstep_zap_load(void)\n{\n'
        '\tprintf("adreno: %u: A650: deferring zap shader load until after CP_ME_INIT\\n", step);\n'
        '\treturn true;\n'
        '}',
    ),
    (
        '\tput(&gpu, "cp_lpac_prog_fifo_size", CP_LPAC_PROG_FIFO_SIZE, 0x20);\n'
        '\tput(&gpu, "cp_mem_pool_size", CP_MEM_POOL_SIZE, 128);\n'
        '\tput(&gpu, "pc_dbg_eco_cntl", PC_DBG_ECO_CNTL, 0x00200200);',
        '\tput(&gpu, "cp_mem_pool_size", CP_MEM_POOL_SIZE, 128);\n'
        '\tput(&gpu, "pc_dbg_eco_cntl", PC_DBG_ECO_CNTL, 0x00300200);',
    ),
    (
        '\tput(&gpu, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 11 | 1u << 4 | 1u << 1);\n'
        '\tput(&gpu, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 1u << 1);\n'
        '\tput(&gpu, "sp_nc_mode_cntl", GPU_WORD(0xae02), 2u << 4 | 1u << 1);\n'
        '\tput(&gpu, "uche_mode_cntl", GPU_WORD(0x0e01), 1u << 21);',
        '\tput(&gpu, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 11 | 1u << 4 | 3u << 1);\n'
        '\tput(&gpu, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 3u << 1);\n'
        '\tput(&gpu, "sp_nc_mode_cntl", GPU_WORD(0xae02), 2u << 4 | 3u << 1);\n'
        '\tput(&gpu, "uche_mode_cntl", GPU_WORD(0x0e01), 3u << 21);',
    ),
    (
        '\tput(&gpu, "cp_chicken_dbg", CP_CHICKEN_DBG, 1);\n'
        '\tput(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 0);',
        '\t/* A650: skip cp_chicken_dbg and qos reset */',
    ),
    (
        '\tannounce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");\n'
        '\tring_command(CP_SET_SECURE_MODE, 1);\n'
        '\tring(0);\n'
        '\tif (!ring_run("leave secure mode")) {\n'
        '\t\treturn false;\n'
        '\t}',
        '\tif (!zap_is_loaded && !step_zap_load_now()) {\n'
        '\t\treturn false;\n'
        '\t}\n'
        '\tannounce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");\n'
        '\tif (rd(gpu.base + GPU_WORD(0xf400)) != 0) {\n'
        '\t\tring_command(CP_SET_SECURE_MODE, 1);\n'
        '\t\tring(0);\n'
        '\t\tif (!ring_run("leave secure mode")) {\n'
        '\t\t\treturn false;\n'
        '\t\t}\n'
        '\t} else {\n'
        '\t\tprintf("adreno: %u: A650 trust_cntl is already 0, skipping CP_SET_SECURE_MODE\\n", step);\n'
        '\t}',
    ),
]
for old, new in repls:
    assert old in s, f"Missing in hakios.adreno.c: {old}"
    s = s.replace(old, new)
open(p, "w").write(s)

# 5. hakios.goodix.c: drop in standalone r8q STM FTS5CU56A I2C touchscreen driver
shutil.copyfile(os.path.join(HERE, "drivers/hakios.stm_fts.c"), os.path.join(XNU, "bsd/dev/hakios.goodix.c"))

# 6. Copy shared SM8250/r8q helper headers & QCA6390 PCIe driver into bsd/dev/
for f in ("i2c_gpio.h", "cmd_db.h", "rpmh.h", "mmio.h", "time.h", "tlmm.h", "r8q_board_shim.h", "qca6390_pcie.h", "qca6390_pcie.c"):
    shutil.copyfile(os.path.join(HERE, "drivers", f), os.path.join(XNU, "bsd/dev", f))

p = os.path.join(XNU, "bsd/conf/files")
s = open(p).read()
if "bsd/dev/qca6390_pcie.c" not in s:
    s = s.replace("bsd/dev/hakios.wifi.c\t\tstandard", "bsd/dev/qca6390_pcie.c\t\tstandard\nbsd/dev/hakios.wifi.c\t\tstandard", 1)
    open(p, "w").write(s)

# 7. hakios.battery.c: MAX77705 I2C fuel gauge (GPIO 28/29, 0x36) + 2A fast charge
p = os.path.join(XNU, "bsd/dev/hakios.battery.c")
s = open(p).read()
if "max77705_battery_thread" not in s:
    s = s.replace(
        '#include <sys/systm.h>',
        '#include <sys/systm.h>\nstatic vm_offset_t bat_tlmm;\n#define HAKIOS_TLMM bat_tlmm\n#include "mmio.h"\n#include "tlmm.h"\n#include "i2c_gpio.h"\n',
        1,
    )
    max_code = '''
/* ---- MAX77705 I2C fuel gauge (Samsung Galaxy S20 FE / r8q, QUPv3 SE0 gpio28 SDA / gpio29 SCL) ------------ */
#define MAX77705_FG_ADDR        0x36
#define MAX77705_CHG_ADDR       0x69
#define MAX77705_REG_REPCAP     0x05
#define MAX77705_REG_REPSOC     0x06
#define MAX77705_REG_TEMP       0x08
#define MAX77705_REG_VCELL      0x09
#define MAX77705_REG_AVGCURR    0x0B
#define MAX77705_REG_FULLCAP    0x10
#define MAX77705_REG_CYCLES     0x17
#define MAX77705_REG_CHG_INT_OK 0xB2
#define MAX77705_REG_CHG_CNFG_00 0xB7
#define MAX77705_REG_CHG_CNFG_02 0xB9
#define MAX77705_REG_CHG_CNFG_06 0xBD
#define MAX77705_REG_CHG_CNFG_09 0xC0

static bool max77705_read16(struct i2c_gpio *bus, uint8_t addr, uint8_t reg, uint16_t *out) {
\tuint8_t lo, hi;
\tif (!i2c_gpio_take(bus)) { unsigned clocks = 0; i2c_gpio_unwedge(bus, &clocks); if (!i2c_gpio_take(bus)) return false; }
\ti2c_gpio_start(bus);
\tbool ok = i2c_gpio_write(bus, (uint8_t)(addr << 1)) && i2c_gpio_write(bus, reg);
\tif (ok) { i2c_gpio_start(bus); ok = i2c_gpio_write(bus, (uint8_t)((addr << 1) | 1)); }
\tif (ok) { lo = i2c_gpio_read(bus, true); hi = i2c_gpio_read(bus, false); *out = (uint16_t)lo | ((uint16_t)hi << 8); }
\ti2c_gpio_stop(bus); i2c_gpio_give_back(bus); return ok;
}
static bool max77705_read8(struct i2c_gpio *bus, uint8_t addr, uint8_t reg, uint8_t *out) {
\tif (!i2c_gpio_take(bus)) return false;
\ti2c_gpio_start(bus);
\tbool ok = i2c_gpio_write(bus, (uint8_t)(addr << 1)) && i2c_gpio_write(bus, reg);
\tif (ok) { i2c_gpio_start(bus); ok = i2c_gpio_write(bus, (uint8_t)((addr << 1) | 1)); }
\tif (ok) *out = i2c_gpio_read(bus, false);
\ti2c_gpio_stop(bus); i2c_gpio_give_back(bus); return ok;
}
static bool max77705_write8(struct i2c_gpio *bus, uint8_t addr, uint8_t reg, uint8_t val) {
\tif (!i2c_gpio_take(bus)) return false;
\ti2c_gpio_start(bus);
\tbool ok = i2c_gpio_write(bus, (uint8_t)(addr << 1)) && i2c_gpio_write(bus, reg) && i2c_gpio_write(bus, val);
\ti2c_gpio_stop(bus); i2c_gpio_give_back(bus); return ok;
}
static void max77705_set_fast_charge(struct i2c_gpio *bus, uint8_t *chgin_lim_out) {
\tuint8_t v = 0;
\tif (max77705_read8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_06, &v)) (void)max77705_write8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_06, (uint8_t)(v | 0x0Cu));
\tif (max77705_read8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_00, &v)) (void)max77705_write8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_00, (uint8_t)((v & 0xF0u) | 0x05u));
\tif (max77705_read8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_02, &v)) (void)max77705_write8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_02, (uint8_t)((v & 0xC0u) | 0x28u));
\tuint8_t lim = 0x47u;
\tif (max77705_write8(bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_09, (uint8_t)(0x80u | lim))) *chgin_lim_out = lim;
}
static void max77705_battery_thread(__unused void *parameter, __unused wait_result_t result) {
\tstruct i2c_gpio bus = { .sda = 28, .scl = 29 };
\tbat_tlmm = ml_io_map(0x0f900000UL, 0x100000);
\tif (bat_tlmm == 0) return;
\tuint8_t chgin_lim = 0x47u; bool chg_configured = false;
\tfor (unsigned tick = 0;; tick++) {
\t\tuint16_t soc_raw = 0, vcell_raw = 0, temp_raw = 0, curr_raw = 0, full_raw = 0, rep_raw = 0, cyc_raw = 0; uint8_t chg_ok = 0;
\t\tif (max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_REPSOC, &soc_raw) && max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_VCELL, &vcell_raw)) {
\t\t\t(void)max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_TEMP, &temp_raw);
\t\t\t(void)max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_AVGCURR, &curr_raw);
\t\t\t(void)max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_FULLCAP, &full_raw);
\t\t\t(void)max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_REPCAP, &rep_raw);
\t\t\t(void)max77705_read16(&bus, MAX77705_FG_ADDR, MAX77705_REG_CYCLES, &cyc_raw);
\t\t\tbool has_chg = max77705_read8(&bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_INT_OK, &chg_ok);
\t\t\tint32_t pct100 = (int32_t)(((uint64_t)soc_raw * 10000ULL) >> 8) / 100;
\t\t\tif (pct100 < 0) pct100 = 0; if (pct100 > 10000) pct100 = 10000;
\t\t\tint32_t v_uv = (int32_t)(((uint64_t)vcell_raw * 78125ULL) / 1000ULL);
\t\t\tint32_t i_ua = (int32_t)((int64_t)(int16_t)curr_raw * 15625LL / 100LL);
\t\t\tint32_t t100 = (int32_t)((int64_t)(int16_t)temp_raw * 100LL / 256LL);
\t\t\tbool chgin_present = has_chg && ((chg_ok & 0x40u) != 0);
\t\t\tif (chgin_present && !chg_configured) { max77705_set_fast_charge(&bus, &chgin_lim); chg_configured = true; }
\t\t\telse if (!chgin_present) { chg_configured = false; }
\t\t\telse if (chgin_present && ((chg_ok & 0x80u) == 0) && chgin_lim > 0x13u) {
\t\t\t\tchgin_lim = (chgin_lim >= 0x17u) ? (uint8_t)(chgin_lim - 4u) : 0x13u;
\t\t\t\t(void)max77705_write8(&bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_09, (uint8_t)(0x80u | chgin_lim));
\t\t\t}
\t\t\tint32_t external = (i_ua > 20000) || chgin_present ? 1 : 0;
\t\t\tint32_t status = !external ? 2 : (pct100 >= 9950 && i_ua < 50000) ? 4 : 1;
\t\t\tstruct hakios_battery_state st = {
\t\t\t\t.size = sizeof(st), .percent_hundredths = pct100, .voltage_uv = v_uv, .current_ua = i_ua,
\t\t\t\t.temperature_hundredths = t100, .present = 1, .external = external, .status = status,
\t\t\t\t.charge_uah = (int32_t)rep_raw * 500, .full_uah = (int32_t)full_raw * 500, .design_uah = 4500000,
\t\t\t\t.cycles = (int32_t)(cyc_raw / 100), .usb_type = external ? 2 : 0,
\t\t\t\t.usb_voltage_uv = external ? 5000000 : 0, .usb_current_ua = external ? 2000000 : 0,
\t\t\t};
\t\t\thakios_battery_report(&st);
\t\t}
\t\tdelay_for_interval(5000, NSEC_PER_MSEC);
\t}
}
'''
    s = s.replace("void\nhakios_battery_init(void)", max_code + "\nvoid\nhakios_battery_init(void)", 1)
    s = s.replace(
        '\tif (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;',
        '\tif (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;\n\tif (kernel_thread_start(max77705_battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);\n\treturn;\n',
        1,
    )
    open(p, "w").write(s)

# 8. QCA6390 PCIe Wi-Fi: hakios.sta.h, hakios.lx.{h,c}, hakios.wifi.c, userland/build.sh
p = os.path.join(XNU, "bsd/sys/hakios.sta.h")
s = open(p).read()
if "int akm;" not in s:
    s = s.replace("\tint security;\n\tuint8_t pmk[32];", "\tint security;\n\tint akm;\n\tuint8_t address[6];\n\tuint8_t pmk[32];", 1)
    s = s.replace(
        "\tint last_error;                         /* why the last join failed or the network was lost (an errno); 0: it was not */\n};",
        "\tint last_error;                         /* why the last join failed or the network was lost (an errno); 0: it was not */\n\tint16_t noise;\n\tuint32_t tx_kbps;\n\tuint8_t tx_mcs, tx_nss;\n\tuint8_t tx_kind;\n\tuint16_t tx_mhz;\n\tchar country[2];\n};\nenum { HAKIOS_STA_RATE_LEGACY, HAKIOS_STA_RATE_HT, HAKIOS_STA_RATE_VHT, HAKIOS_STA_RATE_HE };",
        1,
    )
    s = s.replace(
        "\tunsigned (*channels)(struct hakios_sta_channel *channels, unsigned most);      /* what the radio may tune to */\n\tuint8_t address[6];",
        "\tunsigned (*channels)(struct hakios_sta_channel *channels, unsigned most);      /* what the radio may tune to */\n\tbool (*quality)(void);\n\tuint8_t address[6];",
        1,
    )
    s = s.replace(
        "\tHAKIOS_STA_LINK,                       /* status: 1 a network is joined, 0 it has been left when asked,\n\t                                         * an errno: it was lost (the access point showed us the door) */\n};",
        "\tHAKIOS_STA_LINK,                       /* status: 1 a network is joined, 0 it has been left when asked,\n\t                                         * an errno: it was lost (the access point showed us the door) */\n\tHAKIOS_STA_QUALITY,\n};",
        1,
    )
    open(p, "w").write(s)

p = os.path.join(XNU, "bsd/sys/hakios.lx.h")
s = open(p).read()
if "LX_BUS_PCI" not in s:
    s = s.replace(
        "unsigned lx_os_option(const char *name);",
        "unsigned lx_os_option(const char *name);\nunsigned lx_os_radio_model(void);\n#define LX_BUS_AHB\t0\n#define LX_BUS_PCI\t1\nunsigned lx_os_bus(void);\nunsigned lx_os_pci_config_read(unsigned offset, unsigned width);\nvoid\t lx_os_pci_config_write(unsigned offset, unsigned value, unsigned width);\nint\t lx_os_pci_bar(unsigned bar, unsigned long long *physical, unsigned long *size);\nvoid\t lx_os_qrtr_input(const void *data, unsigned long length);\nvoid\t lx_os_qrtr_attach(int (*send)(const void *data, unsigned long length));",
        1,
    )
    s = s.replace("void\t lx_os_net_link(int up);", "void\t lx_os_net_link(int up);\nvoid\t lx_os_net_address(const unsigned char address[6]);", 1)
    open(p, "w").write(s)

p = os.path.join(XNU, "bsd/dev/hakios.lx.c")
s = open(p).read()
if "qca6390_pcie.h" not in s:
    s = s.replace('#include <vm/vm_kern.h>', '#include <vm/vm_kern.h>\n#include "qca6390_pcie.h"\nextern void hakios_wifi_qrtr_input(const void *data, unsigned long length);\nextern void hakios_wifi_qrtr_carrier(int (*send)(const void *data, unsigned long length));', 1)
    s += '\nunsigned lx_os_radio_model(void) { return 0; }\nunsigned lx_os_bus(void) { return qca6390_pcie_board() ? LX_BUS_PCI : LX_BUS_AHB; }\nunsigned lx_os_pci_config_read(unsigned offset, unsigned width) { return qca6390_pcie_board() ? qca6390_pcie_config_read(offset, width) : ~0u; }\nvoid lx_os_pci_config_write(unsigned offset, unsigned value, unsigned width) { if (qca6390_pcie_board()) qca6390_pcie_config_write(offset, value, width); }\nint lx_os_pci_bar(unsigned bar, unsigned long long *physical, unsigned long *size) { uint64_t at = 0, length = 0; if (!qca6390_pcie_board() || !qca6390_pcie_bar(bar, &at, &length)) return 0; *physical = at; *size = (unsigned long)length; return 1; }\nvoid lx_os_qrtr_input(const void *data, unsigned long length) { hakios_wifi_qrtr_input(data, length); }\nvoid lx_os_qrtr_attach(int (*send)(const void *data, unsigned long length)) { hakios_wifi_qrtr_carrier(send); }\nvoid lx_os_net_address(const unsigned char address[6]) { (void)address; }\n'
    open(p, "w").write(s)

p = os.path.join(XNU, "bsd/dev/hakios.wifi.c")
s = open(p).read()
if "qca6390_pcie.h" not in s:
    s = s.replace('#include <vm/vm_kern.h>', '#include <vm/vm_kern.h>\n#include "qca6390_pcie.h"', 1)
    s = s.replace('#define RADIO_STREAM            0x1c00\n#define RADIO_STREAM_MASK       0x0001', '#define RADIO_STREAM            0x1c01\n#define RADIO_STREAM_MASK       0x0000', 1)
    s = s.replace('#define RADIO_TABLES            32', '#define RADIO_TABLES            64', 1)
    s = s.replace('/* One datagram out, of any type. */\nstatic int\nqrtr_out_packet(', 'static bool over_pci;\nstatic int (*volatile qrtr_carrier)(const void *data, unsigned long length);\n\n/* One datagram out, of any type. */\nstatic int\nqrtr_out_packet(', 1)
    s = s.replace('\terror = glink_send(packet, (uint32_t)sizeof(*packet) + padded);', '\tif (over_pci) { int (*send)(const void *, unsigned long) = qrtr_carrier; error = send != NULL ? send(packet, sizeof(*packet) + padded) : ENOTCONN; } else { error = glink_send(packet, (uint32_t)sizeof(*packet) + padded); }', 1)
    s = s.replace('\t\tlink_wait();\n\t\tdoorbells();\n\t\tif (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {', '\t\tlink_wait();\n\t\tif (over_pci) { ; } else if (doorbells(), dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {', 1)
    s = s.replace('\t\t\tlck_mtx_lock(&glink_lock);\n\t\t\tglink_pump();', '\t\t\tlck_mtx_lock(&glink_lock);\n\t\t\tif (!over_pci) glink_pump();', 1)
    s = s.replace('/* The link given up, before the DSP is stopped:', 'void hakios_wifi_qrtr_input(const void *data, unsigned long length) { struct glink_packet *packet; if (length == 0 || length > HAKIOS_QRTR_MAX + sizeof(struct qrtr_header) + 16 || (packet = kalloc_data(sizeof(*packet) + length, Z_WAITOK)) == NULL) return; packet->next = NULL; packet->length = (uint32_t)length; memcpy(packet->data, data, length); lck_mtx_lock(&glink_lock); if (glink.last != NULL) glink.last->next = packet; else glink.first = packet; glink.last = packet; lck_mtx_unlock(&glink_lock); }\nvoid hakios_wifi_qrtr_carrier(int (*send)(const void *data, unsigned long length)) { qrtr_carrier = send; if (send == NULL && qrtr_peer != 0) { struct { struct qrtr_header header; struct qrtr_control control; } bye = { { 1, QRTR_BYE, qrtr_peer, QRTR_CONTROL, 0, sizeof(struct qrtr_control), QRTR_US, QRTR_CONTROL }, { .command = QRTR_BYE } }; hakios_wifi_qrtr_input(&bye, sizeof(bye)); } if (send == NULL) qrtr_hellos = 0; }\n\n/* The link given up, before the DSP is stopped:', 1)
    s = s.replace('\tstatic const char *const files[][2] = { { "board.bin", "bd_m20gl.elf" }, { "regdb.bin", "regdb_xiaomi.bin" } };', '\tstatic const char *const files[][2] = { { "amss.bin", "amss.bin" }, { "m3.bin", "m3.bin" }, { "board.bin", "bdwlan.elf" }, { "regdb.bin", "regdb.bin" } };', 1)
    s = s.replace('hakios_wifi_radio_window(uint64_t *physical, uint64_t *size)\n{', 'hakios_wifi_radio_window(uint64_t *physical, uint64_t *size)\n{\n\tif (qca6390_pcie_board()) return qca6390_pcie_bar(0, physical, size);', 1)
    s = s.replace('void\nhakios_wifi_stop(void)', 'static LCK_GRP_DECLARE(pci_lck_grp, "wifi-pci");\nstatic LCK_MTX_DECLARE(pci_lock, &pci_lck_grp);\nstatic bool pci_up;\nstatic bool pci_link_thread(void) { thread_t t; if (link_runs) return true; qrtr_hellos = qrtr_in = qrtr_out = 0; link_wanted = link_runs = true; if (kernel_thread_start(link_thread, NULL, &t) != KERN_SUCCESS) { link_wanted = link_runs = false; return false; } thread_deallocate(t); return true; }\nstatic int pci_bring_up(uint64_t began) { int err; if (!qca6390_pcie_power(true)) return EIO; if (!pci_link_thread()) { qca6390_pcie_power(false); return ENOMEM; } if ((err = hakios_lx_start()) != 0) { radio_space_faults(); link_stop(); hakios_wifi_qrtr_carrier(NULL); qca6390_pcie_power(false); return err; } radio_space_faults(); pci_up = true; return 0; }\nstatic void pci_down(const char *why) { (void)why; for (unsigned ms = 0; whole_runs && ms < 40000; ms += 10) sleep_ms(10); lck_mtx_lock(&pci_lock); if (pci_up) { hakios_lx_stop(); pci_up = false; } link_stop(); hakios_wifi_qrtr_carrier(NULL); qca6390_pcie_power(false); radio_space_off(); lck_mtx_unlock(&pci_lock); }\nstatic void pci_thread(__unused void *p, __unused wait_result_t r) { uint64_t began = now_us(); step = 15; if (hakios_lx_prepare() != 0) { whole_runs = false; thread_terminate(current_thread()); } lck_mtx_lock(&pci_lock); (void)pci_bring_up(began); lck_mtx_unlock(&pci_lock); whole_runs = false; thread_terminate(current_thread()); }\nstatic void pci_init(void) { uint64_t sz = 0; uint32_t loud = 0; thread_t t; if (image_file("amss.bin", &sz) == NULL || image_file("m3.bin", &sz) == NULL || image_file("bdwlan.elf", &sz) == NULL) return; over_pci = true; whole = whole_runs = true; quiet = !(PE_parse_boot_argn("wifi_loud", &loud, sizeof(loud)) && loud); pause_ms = watch_seconds = 0; new_from = STEPS + 1; hakios_qmi_set_transport(&qrtr_ops); hakios_lx_net_early(); if (kernel_thread_start(pci_thread, NULL, &t) != KERN_SUCCESS) { whole_runs = false; return; } thread_deallocate(t); }\n\nvoid\nhakios_wifi_stop(void)', 1)
    s = s.replace('\thakios_apple80211_summary();\n\tlck_mtx_lock(&dsp_lock);', '\thakios_apple80211_summary();\n\tif (over_pci) { pci_down("the run is about to end"); return; }\n\tlck_mtx_lock(&dsp_lock);', 1)
    s = s.replace('\thakios_apple80211_summary();           /* (also when the run is ended from the phone: five fingers) */\n\tif (!dsp_started || dirty) {', '\thakios_apple80211_summary();           /* (also when the run is ended from the phone: five fingers) */\n\tif (over_pci) { qca6390_pcie_quiesce(); leaving = true; new_from = ~0u; radio_space_off(); return; }\n\tif (!dsp_started || dirty) {', 1)
    s = s.replace('\tif (pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE) {', '\tif (qca6390_pcie_board() && last_step == 0) { pci_init(); return; }\n\tif (pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE) {', 1)
    open(p, "w").write(s)

p = os.path.join(ROOT, "userland/build.sh")
s = open(p).read()
if "../fw-wifi/amss.bin" not in s:
    s = s.replace(
        "if [ -f ../fw-wifi/wpss.mdt ]; then",
        "if [ -f ../fw-wifi/amss.bin ]; then\n\tmkdir -p root/fw\n\tinstall -m 0644 ../fw-wifi/amss.bin ../fw-wifi/m3.bin ../fw-wifi/bdwlan.elf ../fw-wifi/regdb.bin root/fw/\nfi\nif [ -f ../fw-wifi/wpss.mdt ]; then",
        1,
    )
    open(p, "w").write(s)

# 9. MiniIOMobileFramebuffer.cpp & video_console.c:
#    - SM8250 DPU 6.0 zero-copy atomic multi-SSPP hardware page-flipping (0x9C000000 <-> 0x9CA00000, Write-Combine)
#    - fb_queue=1 + post-drawLayer() swap release (eliminates 2-IOSurface GPU race)
#    - fb_threads=5 (5-core parallel scaling) + hard video_console mute on first graphics frame
p = os.path.join(XNU, "osfmk/console/video_console.c")
s = open(p).read()
if "hakios_console_muted" not in s:
    s = s.replace("static lck_ticket_t vcputc_lock;", "volatile int hakios_console_muted = 0;\nstatic lck_ticket_t vcputc_lock;", 1)
    s = s.replace("static void\ngc_putchar(char ch)\n{", "static void\ngc_putchar(char ch)\n{\n\tif (hakios_console_muted) return;", 1)
    s = s.replace("vc_clear_screen(unsigned int xx, unsigned int yy, unsigned int scrreg_top,\n    unsigned int scrreg_bottom, int which)\n{",
                  "vc_clear_screen(unsigned int xx, unsigned int yy, unsigned int scrreg_top,\n    unsigned int scrreg_bottom, int which)\n{\n\tif (hakios_console_muted) return;", 1)
    s = s.replace("vc_paint_char(unsigned int xx, unsigned int yy, unsigned char ch, int attrs,\n    unsigned char ch_previous, int attrs_previous)\n{",
                  "vc_paint_char(unsigned int xx, unsigned int yy, unsigned char ch, int attrs,\n    unsigned char ch_previous, int attrs_previous)\n{\n\tif (hakios_console_muted) return;", 1)
    s = s.replace("vc_scroll_up(int num, unsigned int scrreg_top, unsigned int scrreg_bottom)\n{",
                  "vc_scroll_up(int num, unsigned int scrreg_top, unsigned int scrreg_bottom)\n{\n\tif (hakios_console_muted) return;", 1)
    open(p, "w").write(s)

p = os.path.join(XNU, "iokit/Kernel/MiniIOMobileFramebuffer.cpp")
s = open(p).read()
if "fDpuFlip" not in s:
    s = s.replace(
        "extern struct vc_info vinfo;",
        "extern struct vc_info vinfo;\nextern volatile int hakios_console_muted;",
        1,
    )
    s = s.replace('static TUNABLE(uint32_t, gThreads, "fb_threads", 3);', 'static TUNABLE(uint32_t, gThreads, "fb_threads", 5);', 1)
    s = s.replace('static TUNABLE(uint32_t, gQueue, "fb_queue", 2);', 'static TUNABLE(uint32_t, gQueue, "fb_queue", 1);', 1)
    s = s.replace(
        "\tuint8_t *       fBase;                  /* the boot framebuffer: the panel */",
        "\tuint8_t *       fBase;                  /* the boot framebuffer: the panel */\n"
        "\tIOMemoryDescriptor * fDpuDesc;\n"
        "\tIOMemoryMap *   fDpuMap;\n"
        "\tvolatile uint32_t * fDpuBase;\n"
        "\tuint32_t        fDpuCtlOff;\n"
        "\tuint32_t        fDpuPipeOff[4];\n"
        "\tuint32_t        fDpuPipeDelta[4];\n"
        "\tuint32_t        fDpuPipeCount;\n"
        "\tuint32_t        fDpuFlushMask;\n"
        "\tbool            fDpuFlip;\n"
        "\tIOMemoryDescriptor * fFlipDesc0;\n"
        "\tIOMemoryMap *   fFlipMap0;\n"
        "\tIOMemoryDescriptor * fFlipDesc;\n"
        "\tIOMemoryMap *   fFlipMap;\n"
        "\tuint8_t *       fBuf[2];\n"
        "\tuint32_t        fBufPA[2];\n"
        "\tunsigned        fBackIdx;\n"
        "\tvoid            initSM8250DPU(void);",
        1,
    )
    s = s.replace(
        '\tIOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\\n", fWidth, fHeight,',
        '\tinitSM8250DPU();\n'
        '\tIOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\\n", fWidth, fHeight,',
        1,
    )
    s = s.replace(
        "/* SwapEnd: the swap is handed",
        "void\nIOMobileFramebuffer::initSM8250DPU(void)\n{\n"
        "\tfDpuDesc = IOMemoryDescriptor::withPhysicalAddress(0x0AE00000ULL, 0x80000, kIODirectionInOut);\n"
        "\tif (fDpuDesc == NULL) return;\n"
        "\tfDpuMap = fDpuDesc->map(kIOMapInhibitCache);\n"
        "\tif (fDpuMap == NULL) return;\n"
        "\tvolatile uint32_t * mdss = (volatile uint32_t *) fDpuMap->getVirtualAddress();\n"
        "\tif ((mdss[0] >> 28) != 6u) return;\n"
        "\tfDpuBase = mdss + (0x1000u >> 2);\n"
        "\tstatic const uint32_t sspp_offs[8] = { 0x04000, 0x06000, 0x08000, 0x0A000, 0x24000, 0x26000, 0x28000, 0x2A000 };\n"
        "\tstatic const uint32_t sspp_bits[8] = { 1u<<0, 1u<<1, 1u<<2, 1u<<18, 1u<<11, 1u<<12, 1u<<24, 1u<<25 };\n"
        "\tfDpuPipeCount = 0; fDpuFlushMask = 0;\n"
        "\tfor (unsigned i = 0; i < 8; i++) {\n"
        "\t\tuint32_t addr = fDpuBase[(sspp_offs[i] + 0x14u) >> 2];\n"
        "\t\tif (addr >= 0x9C000000u && addr < 0x9CA00000u && fDpuPipeCount < 4) {\n"
        "\t\t\tfDpuPipeOff[fDpuPipeCount] = sspp_offs[i];\n"
        "\t\t\tfDpuPipeDelta[fDpuPipeCount] = addr - 0x9C000000u;\n"
        "\t\t\tfDpuPipeCount++; fDpuFlushMask |= sspp_bits[i];\n"
        "\t\t}\n"
        "\t}\n"
        "\tuint32_t ctl_found = 0;\n"
        "\tfor (unsigned i = 0; i < 6; i++) {\n"
        "\t\tuint32_t coff = 0x1000u + i * 0x200u;\n"
        "\t\tif (fDpuBase[(coff + 0x000u) >> 2] != 0 || fDpuBase[(coff + 0x0F4u) >> 2] != 0) { ctl_found = coff; break; }\n"
        "\t}\n"
        "\tif (fDpuPipeCount > 0 && fDpuFlushMask != 0 && ctl_found != 0) {\n"
        "\t\tuint64_t t0 = mach_absolute_time(), tlim;\n"
        "\t\tnanoseconds_to_absolutetime(25 * NSEC_PER_MSEC, &tlim);\n"
        "\t\tfDpuBase[(ctl_found + 0x018u) >> 2] = fDpuFlushMask;\n"
        "\t\tbool cleared = false;\n"
        "\t\twhile (mach_absolute_time() - t0 < tlim) {\n"
        "\t\t\tif ((fDpuBase[(ctl_found + 0x018u) >> 2] & fDpuFlushMask) == 0) { cleared = true; break; }\n"
        "\t\t\tdelay_for_interval(100, NSEC_PER_USEC);\n"
        "\t\t}\n"
        "\t\tif (cleared) {\n"
        "\t\t\tsize_t fbBytes = (size_t) fPanelHeight * fRowBytes;\n"
        "\t\t\tfFlipDesc0 = IOMemoryDescriptor::withPhysicalAddress(0x9C000000ULL, fbBytes, kIODirectionInOut);\n"
        "\t\t\tif (fFlipDesc0) fFlipMap0 = fFlipDesc0->map(kIOMapWriteCombineCache);\n"
        "\t\t\tfFlipDesc = IOMemoryDescriptor::withPhysicalAddress(0x9CA00000ULL, fbBytes, kIODirectionInOut);\n"
        "\t\t\tif (fFlipDesc) fFlipMap = fFlipDesc->map(kIOMapWriteCombineCache);\n"
        "\t\t\tif (fFlipMap0 && fFlipMap) {\n"
        "\t\t\t\tfBuf[0] = (uint8_t *) fFlipMap0->getVirtualAddress();\n"
        "\t\t\t\tfBuf[1] = (uint8_t *) fFlipMap->getVirtualAddress();\n"
        "\t\t\t\tfBufPA[0] = 0x9C000000u; fBufPA[1] = 0x9CA00000u;\n"
        "\t\t\t\tfBackIdx = 1; fDpuCtlOff = ctl_found; fDpuFlip = true;\n"
        "\t\t\t\tbzero(fBuf[1], fbBytes);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "}\n\n/* SwapEnd: the swap is handed",
        1,
    )
    s = s.replace("\tif (gOnTheBeat) {", "\tif (gOnTheBeat && !fDpuFlip) {", 1)
    s = s.replace("\t\tto = (uint32_t *) (fBase + (size_t) y * fRowBytes);", "\t\tto = (uint32_t *) ((fDpuFlip ? fBuf[fBackIdx] : fBase) + (size_t) y * fRowBytes);", 1)
    s = s.replace("\t\t\t\t\tbzero(fBase + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);", "\t\t\t\t\tbzero((fDpuFlip ? fBuf[fBackIdx] : fBase) + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);", 1)
    s = s.replace(
        "\t\t\t\tPE_initialize_console(NULL, kPEGraphicsMode);",
        "\t\t\t\thakios_console_muted = 1;\n\t\t\t\tPE_initialize_console(NULL, kPEGraphicsMode);\n\t\t\t\tPE_initialize_console(NULL, kPEReleaseScreen);\n"
        "\t\t\t\tif (fDpuFlip) { size_t fbBytes = (size_t) fPanelHeight * fRowBytes; bzero(fBuf[0], fbBytes); bzero(fBuf[1], fbBytes); __asm__ volatile(\"dsb sy\" ::: \"memory\"); }",
        1,
    )
    s = s.replace(
        "\t/* its turn has come: the swap after it may be handed over */\n"
        "\tIOLockLock(fSwapLock);\n\tfSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;\n\tfSwapsWaiting--;\n\tIOLockWakeup(fSwapLock, &fSwapsWaiting, true);\n\tIOLockUnlock(fSwapLock);",
        "\t/* slot released after drawLayer() finishes reading surfaces[] */",
        1,
    )
    s = s.replace(
        "\tdrawn = mach_absolute_time();",
        "\tIOLockLock(fSwapLock);\n\tfSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;\n\tfSwapsWaiting--;\n\tIOLockWakeup(fSwapLock, &fSwapsWaiting, true);\n\tIOLockUnlock(fSwapLock);\n"
        "\tif (fDpuFlip && fGraphics) {\n"
        "\t\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
        "\t\tfor (unsigned k = 0; k < fDpuPipeCount; k++) fDpuBase[(fDpuPipeOff[k] + 0x14u) >> 2] = fBufPA[fBackIdx] + fDpuPipeDelta[k];\n"
        "\t\tfDpuBase[(fDpuCtlOff + 0x018u) >> 2] = fDpuFlushMask;\n"
        "\t\tuint64_t t0 = mach_absolute_time(), tlim; nanoseconds_to_absolutetime(20 * NSEC_PER_MSEC, &tlim);\n"
        "\t\twhile ((fDpuBase[(fDpuCtlOff + 0x018u) >> 2] & fDpuFlushMask) != 0 && mach_absolute_time() - t0 < tlim) delay_for_interval(150, NSEC_PER_USEC);\n"
        "\t\tfBackIdx ^= 1u;\n"
        "\t}\n\tdrawn = mach_absolute_time();",
        1,
    )
    open(p, "w").write(s)

# 10. Native UFS WRITE(10) + 32.75 GiB block-backed persistent /private/var (diskfs=1) + init.c single-run fix
shutil.copy2(os.path.join(HERE, "drivers/ramfs_disk.h"), os.path.join(XNU, "bsd/miscfs/ramfs/ramfs_disk.h"))

# 10a. hakios.ufshc.h & hakios.ufshc.c: hardware-whitelisted WRITE(10) strictly within darwin16 free LBA range
p = os.path.join(XNU, "bsd/dev/hakios.ufshc.h")
s = open(p).read()
if "ufshc_set_write_range" not in s:
    s = s.replace(
        "int ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len);",
        "int ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len);\n"
        "void ufshc_set_write_range(uint8_t lun, uint32_t first_lba, uint32_t last_lba);\n"
        "int ufshc_write(uint8_t lun, uint64_t offset, const uint8_t *src, uint64_t len);",
        1,
    )
    open(p, "w").write(s)

p = os.path.join(XNU, "bsd/dev/hakios.ufshc.c")
s = open(p).read()
if "ufshc_set_write_range" not in s:
    s = s.replace(
        "static const char *\nhc_refusal(",
        "static bool hc_write_enabled;\n"
        "static uint8_t hc_write_lun;\n"
        "static uint32_t hc_write_first_lba, hc_write_last_lba;\n\n"
        "void\n"
        "ufshc_set_write_range(uint8_t lun, uint32_t first_lba, uint32_t last_lba)\n"
        "{\n"
        "\tif (first_lba <= last_lba && lun < 8) {\n"
        "\t\thc_write_lun = lun;\n"
        "\t\thc_write_first_lba = first_lba;\n"
        "\t\thc_write_last_lba = last_lba;\n"
        "\t\thc_write_enabled = true;\n"
        "\t\thc_say(\"ufs: native: WRITE(10) enabled strictly on LUN %u LBA %u..%u (%llu MB)\\n\",\n"
        "\t\t    lun, first_lba, last_lba, ((uint64_t)(last_lba - first_lba + 1) * BLOCK) >> 20);\n"
        "\t}\n"
        "}\n\n"
        "static const char *\nhc_refusal(",
        1,
    )
    s = s.replace(
        "\tif (dd == UTRD_DD_OUT || (upiu[1] & UPIU_FLAG_WRITE)) {",
        "\tif ((dd == UTRD_DD_OUT || (upiu[1] & UPIU_FLAG_WRITE)) && !(hc_write_enabled && cdb[0] == 0x2a)) {",
        1,
    )
    s = s.replace(
        "\tswitch (cdb[0]) {\n\tcase 0x28:",
        "\tswitch (cdb[0]) {\n"
        "\tcase 0x2a: {    /* WRITE(10), strictly inside hc_write_{first,last}_lba */\n"
        "\t\tuint64_t lba = (uint64_t)cdb[2] << 24 | (uint64_t)cdb[3] << 16 | (uint64_t)cdb[4] << 8 | cdb[5];\n"
        "\t\tuint64_t blocks = (uint64_t)cdb[7] << 8 | cdb[8];\n"
        "\t\tif (!hc_write_enabled || lun != hc_write_lun) return \"write outside allowed LUN\";\n"
        "\t\tif (dd != UTRD_DD_OUT || (upiu[1] & UPIU_FLAG_WRITE) == 0 || (upiu[1] & UPIU_FLAG_READ) != 0) return \"bad write flags\";\n"
        "\t\tif (blocks == 0 || expected != blocks * BLOCK) return \"write length mismatch\";\n"
        "\t\tif (lba < hc_write_first_lba || lba + blocks > (uint64_t)hc_write_last_lba + 1) return \"write LBA out of bounds\";\n"
        "\t\treturn NULL;\n"
        "\t}\n\tcase 0x28:",
        1,
    )
    s += (
        "\nstatic void\n"
        "hc_make_write(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks)\n"
        "{\n"
        "\tuint32_t bytes = blocks * BLOCK;\n"
        "\tmemset(c, 0, sizeof(*c));\n"
        "\tc->dw0 = UTRD_CT_UFS | UTRD_DD_OUT;\n"
        "\tc->upiu[0] = UPIU_COMMAND; c->upiu[1] = UPIU_FLAG_WRITE; c->upiu[2] = lun; c->upiu[3] = tag;\n"
        "\tc->upiu[12] = (uint8_t)(bytes >> 24); c->upiu[13] = (uint8_t)(bytes >> 16);\n"
        "\tc->upiu[14] = (uint8_t)(bytes >> 8); c->upiu[15] = (uint8_t)bytes;\n"
        "\tc->upiu[16] = 0x2a;\n"
        "\tc->upiu[18] = (uint8_t)(lba >> 24); c->upiu[19] = (uint8_t)(lba >> 16);\n"
        "\tc->upiu[20] = (uint8_t)(lba >> 8); c->upiu[21] = (uint8_t)lba;\n"
        "\tc->upiu[23] = (uint8_t)(blocks >> 8); c->upiu[24] = (uint8_t)blocks;\n"
        "}\n\n"
        "int\n"
        "ufshc_write(uint8_t lun, uint64_t offset, const uint8_t *src, uint64_t len)\n"
        "{\n"
        "\tuint32_t per = hc_slot_buffer / BLOCK;\n"
        "\tint error = 0;\n"
        "\tif (!hc_usable || !hc_in || hc_dead || hc_closed || !hc_write_enabled) return ENXIO;\n"
        "\tif (offset % BLOCK != 0 || len % BLOCK != 0) return EINVAL;\n"
        "\twhile (len > 0 && error == 0) {\n"
        "\t\tuint64_t first = offset / BLOCK, blocks = len / BLOCK;\n"
        "\t\tstruct hc_slot *s = hc_take(true);\n"
        "\t\tstruct hc_cmd c; char what[48]; int e;\n"
        "\t\tif (s == NULL) return ENXIO;\n"
        "\t\tif (blocks > per) blocks = per;\n"
        "\t\tif (first + blocks > 0xffffffffULL) { hc_give(s); return EINVAL; }\n"
        "\t\tmemcpy(s->data, src, (size_t)blocks * BLOCK);\n"
        "\t\tFlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)blocks * BLOCK);\n"
        "\t\thc_make_write(&c, lun, (uint8_t)s->number, (uint32_t)first, (uint32_t)blocks);\n"
        "\t\te = hc_place(s, &c, (uint32_t)blocks * BLOCK);\n"
        "\t\tif (e == 0) e = hc_ring(s);\n"
        "\t\tif (e != 0) { hc_give(s); return e; }\n"
        "\t\tsnprintf(what, sizeof(what), \"WRITE LUN %u, blocks %llu..%llu\", lun, first, first + blocks - 1);\n"
        "\t\te = hc_complete(s, what, false);\n"
        "\t\tif (e != ETIMEDOUT) hc_give(s);\n"
        "\t\tif (e != 0) return e;\n"
        "\t\toffset += blocks * BLOCK; src += blocks * BLOCK; len -= blocks * BLOCK;\n"
        "\t}\n"
        "\treturn error;\n"
        "}\n"
    )
    open(p, "w").write(s)

# 10b. hakios.ufs.c: enable WRITE(10) range after ufs_native_on = true and expose 16 KiB block I/O for diskfs
p = os.path.join(XNU, "bsd/dev/hakios.ufs.c")
s = open(p).read()
if "hakios_disk_total_blocks16k" not in s:
    s = s.replace(
        "\t\t\tufs_native_on = true;\n\t\t\tcompare = 0;",
        "\t\t\tufs_native_on = true;\n"
        "\t\t\tif (ufs_write_part >= 0 && ufs_lun[ufs_write_part] != 0xff) {\n"
        "\t\t\t\tufshc_set_write_range(ufs_lun[ufs_write_part], (uint32_t)(UFS_DARWIN_FIRST + UFS_WRITE_FIRST), (uint32_t)(UFS_DARWIN_FIRST + UFS_DARWIN_BLOCKS - 1));\n"
        "\t\t\t}\n"
        "\t\t\tcompare = 0;",
        1,
    )
    s += (
        "\nuint64_t hakios_disk_total_blocks16k(void);\n"
        "int hakios_disk_read(uint64_t block16k, void *buf, uint32_t count16k);\n"
        "int hakios_disk_write(uint64_t block16k, const void *buf, uint32_t count16k);\n\n"
        "uint64_t hakios_disk_total_blocks16k(void) {\n"
        "\tif (!ufs_ready || ufs_write_part < 0 || !ufs_native_on || ufs_lun[ufs_write_part] == 0xff) return 0;\n"
        "\tif (UFS_DARWIN_BLOCKS <= UFS_WRITE_FIRST) return 0;\n"
        "\treturn (UFS_DARWIN_BLOCKS - UFS_WRITE_FIRST) / 4ULL;\n"
        "}\n"
        "int hakios_disk_read(uint64_t block16k, void *buf, uint32_t count16k) {\n"
        "\tuint64_t total = hakios_disk_total_blocks16k();\n"
        "\tif (total == 0 || count16k == 0 || block16k + count16k > total) return EIO;\n"
        "\tuint64_t lba = UFS_DARWIN_FIRST + UFS_WRITE_FIRST + block16k * 4ULL;\n"
        "\treturn ufshc_read(ufs_lun[ufs_write_part], lba * 4096ULL, (uint8_t *)buf, (uint64_t)count16k * 16384ULL);\n"
        "}\n"
        "int hakios_disk_write(uint64_t block16k, const void *buf, uint32_t count16k) {\n"
        "\tuint64_t total = hakios_disk_total_blocks16k();\n"
        "\tif (total == 0 || count16k == 0 || block16k + count16k > total) return EIO;\n"
        "\tuint64_t lba = UFS_DARWIN_FIRST + UFS_WRITE_FIRST + block16k * 4ULL;\n"
        "\treturn ufshc_write(ufs_lun[ufs_write_part], lba * 4096ULL, (const uint8_t *)buf, (uint64_t)count16k * 16384ULL);\n"
        "}\n"
    )
    open(p, "w").write(s)

# 10c. userland/src/init.c: allow EEXIST on restored /private/var skeleton, avoid double-init, and unlink stale /private/var/jb on diskfs
p = os.path.join(ROOT, "userland/src/init.c")
s = open(p).read()
s = s.replace(
    "\t\tif (flash_root_mode && strcmp(argv[1], \"/sbin/launchd.ios\") == 0) {\n"
    "\t\t\targv[1] = \"/sbin/launchd\";      /* the root is iOS's own volume: its launchd is that */\n"
    "\t\t}",
    "\t\tif (flash_root_mode && strcmp(argv[1], \"/sbin/launchd.ios\") == 0) {\n"
    "\t\t\tstruct stat lst;\n"
    "\t\t\tif (stat(\"/sbin/launchd.ios\", &lst) != 0) {\n"
    "\t\t\t\targv[1] = \"/sbin/launchd\";      /* the root is iOS's own volume: its launchd is that */\n"
    "\t\t\t}\n"
    "\t\t}",
    1,
)
if 'unlink("/private/var/jb")' not in s:
    s = s.replace(
        '\t\tif (strcmp(jb, "/private/preboot/jb") == 0 && stat("/private/preboot/jb-rw", &st) == 0) {\n',
        '\t\tif (strcmp(jb, "/private/preboot/jb") == 0 && stat("/private/preboot/jb-rw", &st) == 0) {\n\t\t\tunlink("/private/var/jb");\n',
        1,
    )
open(p, "w").write(s)

# 11. SM8250 ADSP + PRI_TDM_RX_0 + Dual Cirrus Logic CS35L41 speaker audio + MAX77705/GCC_GP2 haptic drivers
for f in ("hakios.adsp.c", "hakios.sound.c", "hakios.speaker.c", "hakios.haptic.c"):
    shutil.copyfile(os.path.join(HERE, "drivers", f), os.path.join(XNU, "bsd/dev", f))

# 12. Sileo / Procursus rootless jailbreak: reserve last 128 MiB of darwin16 for jb.apfs and honor base_offset in apfs_vfsops.c
p = os.path.join(XNU, "bsd/dev/hakios.ufs.c")
s = open(p).read()
if "UFS_JB_RESERVE" not in s:
    s = s.replace(
        "#define UFS_DARWIN_BLOCKS  10643451ULL",
        "#define UFS_DARWIN_BLOCKS  10643451ULL\n#define UFS_JB_RESERVE     32768ULL /* last 128 MiB reserved for read-only jb.apfs */",
        1,
    )
    s = s.replace(
        "(UFS_DARWIN_FIRST + UFS_DARWIN_BLOCKS - 1)",
        "(UFS_DARWIN_FIRST + UFS_DARWIN_BLOCKS - UFS_JB_RESERVE - 1)",
    )
    s = s.replace(
        "return (UFS_DARWIN_BLOCKS - UFS_WRITE_FIRST) / 4ULL;",
        "return (UFS_DARWIN_BLOCKS - UFS_JB_RESERVE - UFS_WRITE_FIRST) / 4ULL;",
        1,
    )
    open(p, "w").write(s)

p = os.path.join(XNU, "bsd/miscfs/apfs/apfs_vfsops.c")
s = open(p).read()
if "dc->dc_base = base_offset;" not in s and "dc->dc_devblock = devblock;" in s:
    s = s.replace(
        "\tdc->dc_devblock = devblock;\n",
        "\tdc->dc_devblock = devblock;\n\tdc->dc_base = base_offset;\n",
        1,
    )
    open(p, "w").write(s)

# 13. MAX77705 charger watchdog pet (WDTCLR), clean Slide-to-Power-Off (PSCI_SYSTEM_OFF), and DSI0 Backlight
p = os.path.join(XNU, "bsd/dev/hakios.battery.c")
s = open(p).read()
if "WDTCLR" not in s and "chgin_present && ((chg_ok & 0x80u) == 0)" in s:
    s = s.replace(
        "\t\t\t} else if (chgin_present && ((chg_ok & 0x80u) == 0) && chgin_lim > 0x13u) {",
        "\t\t\t} else if (chgin_present) {\n"
        "\t\t\t\tuint8_t cnfg6 = 0;\n"
        "\t\t\t\tif (max77705_read8(&bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_06, &cnfg6)) {\n"
        "\t\t\t\t\t(void)max77705_write8(&bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_06, (uint8_t)((cnfg6 & ~0x03u) | 0x01u)); /* WDTCLR */\n"
        "\t\t\t\t}\n"
        "\t\t\t\tif (((chg_ok & 0x80u) == 0) && chgin_lim > 0x13u) {\n"
        "\t\t\t\t\tchgin_lim = (chgin_lim >= 0x17u) ? (uint8_t)(chgin_lim - 4u) : 0x13u;\n"
        "\t\t\t\t\t(void)max77705_write8(&bus, MAX77705_CHG_ADDR, MAX77705_REG_CHG_CNFG_09, (uint8_t)(0x80u | chgin_lim));\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t\tif (0) {",
        1,
    )
    open(p, "w").write(s)

p = os.path.join(XNU, "osfmk/arm64/psci_smp.c")
s = open(p).read()
if "psci_smp_system_off" not in s:
    s += "\nvoid psci_smp_system_off(void);\nvoid psci_smp_system_off(void) { (void)psci_call(0x84000008ULL, 0, 0, 0); }\n"
    open(p, "w").write(s)

p = os.path.join(XNU, "bsd/kern/kern_shutdown.c")
s = open(p).read()
if "psci_smp_system_off" not in s:
    s = s.replace(
        "\twhile (vm_swapfile_create_thread_running || vm_swapfile_gc_thread_running) {",
        "\twhile (0 && (vm_swapfile_create_thread_running || vm_swapfile_gc_thread_running)) {",
        1,
    )
    s = s.replace("\t\t\tvfs_unmountall(FALSE);", "\t\t\t/* r8q: skip hanging system unmount */", 1)
    s = s.replace("\tif_down_all();", "\t/* r8q: skip hanging if_down_all() */", 1)
    s = s.replace(
        "\tif (howto & RB_HALT) {\n\t\thostboot_option = HOST_REBOOT_HALT;\n\t}",
        "\tif (howto & RB_HALT) {\n\t\textern void psci_smp_system_off(void);\n\t\tpsci_smp_system_off();\n\t\thostboot_option = HOST_REBOOT_HALT;\n\t}",
        1,
    )
    open(p, "w").write(s)

shutil.copyfile(os.path.join(HERE, "drivers/MiniIOMobileFramebuffer.cpp"), os.path.join(XNU, "iokit/Kernel/MiniIOMobileFramebuffer.cpp"))

# 14. AMFI developer_mode_status=1 sysctl for TrollStore
p = os.path.join(XNU, "bsd/kern/kern_minimac.c")
s = open(p).read()
if "developer_mode_status" not in s:
    s = s.replace(
        "#include <security/mac_policy.h>",
        "#include <security/mac_policy.h>\n#include <sys/sysctl.h>\n\n"
        "SYSCTL_DECL(_security_mac);\n"
        "SYSCTL_NODE(_security_mac, OID_AUTO, amfi, CTLFLAG_RW | CTLFLAG_LOCKED, 0, \"AMFI stand-in\");\n"
        "static int amfi_developer_mode_status = 1;\n"
        "SYSCTL_INT(_security_mac_amfi, OID_AUTO, developer_mode_status, CTLFLAG_RD | CTLFLAG_LOCKED,\n"
        "    &amfi_developer_mode_status, 0, \"Developer Mode status\");",
        1,
    )
    open(p, "w").write(s)

print("apply_r8q_ios16.py: patched legacy-hackios cleanly for r8q (SM8250 / Adreno 650 / MAX77705 / QCA6390 / CS35L41 Audio / DSI0 Backlight / Sileo / diskfs / iOS 16.5)")
