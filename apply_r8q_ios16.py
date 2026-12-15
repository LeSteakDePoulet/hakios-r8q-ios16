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

print("apply_r8q_ios16.py: patched legacy-hackios cleanly for r8q (SM8250 / Adreno 650 / iOS 16.5)")
