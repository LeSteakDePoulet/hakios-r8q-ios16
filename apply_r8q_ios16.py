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

# 2b. userland/src/var_store.c: persist /private/var into /dev/rufs_darwin16
p = os.path.join(ROOT, "userland/src/var_store.c")
s = open(p).read()
s = s.replace('#define DEVICE          "/dev/rufs_darwin"', '#define DEVICE          "/dev/rufs_darwin16"')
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
s = s.replace('identify(&pon, 0x01, 0x09, 0x09)', 'identify(&pon, 0x01, 0x04, 0x09)')
open(p, "w").write(s)

# 4. hakios.adreno.c: Adreno 650 (SM8250, chip_id 0x06050002, 1152 KB GMEM, HBB 16, 587 MHz, a650_* fw)
p = os.path.join(XNU, "bsd/dev/hakios.adreno.c")
s = open(p).read()
repls = [
    ("#define QFPROM_GPU_SPEED_BIN    0x1e9", "#define QFPROM_GPU_SPEED_BIN    0x1e1"),
    ("#define QFPROM_GPU_GAMING_BIN   0x1f5", "#define QFPROM_GPU_GAMING_BIN   0x1ed"),
    ("#define GCC_DEBUG_MUX_GPUCC     0x146", "#define GCC_DEBUG_MUX_GPUCC     0x13c"),
    ("#define GPU_CHIP_ID             0x06030500ull", "#define GPU_CHIP_ID             0x06050002ull"),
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
    (
        "pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE",
        "pe_arm_get_soc_base_phys() != 0x00100000UL && pe_arm_get_soc_base_phys() != HAKIOS_SOC_BASE",
    ),
]
for old, new in repls:
    assert old in s, f"Missing in hakios.adreno.c: {old}"
    s = s.replace(old, new)
open(p, "w").write(s)

# 5. hakios.goodix.c: drop in standalone r8q STM FTS5CU56A I2C touchscreen driver
shutil.copyfile(os.path.join(HERE, "drivers/hakios.stm_fts.c"), os.path.join(XNU, "bsd/dev/hakios.goodix.c"))

print("apply_r8q_ios16.py: patched legacy-hackios cleanly for r8q (SM8250 / Adreno 650 / iOS 16.5)")
