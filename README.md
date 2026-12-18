# HakiOS iOS 16.5 for Samsung Galaxy S20 FE 4G (`r8q`)

Port of [HakiOS `legacy-hackios`](https://github.com/oosexgang/hakios-xnu-kernel/tree/legacy-hackios) (**iOS 16.5**, `xnu-8796.121.2`) to the **Samsung Galaxy S20 FE 4G (`r8q`, Qualcomm Snapdragon 865 `SM8250`, Adreno 650 `0x06050002`, 6 GB RAM)**.

No Apple or Qualcomm proprietary files (IPSWs, firmware, DeviceTree binaries) are stored in this repository.

## Hardware Target (`r8q` / `SM8250`)
- **SoC**: Qualcomm Snapdragon 865 (`SM8250` / `kona`)
- **GPU**: Adreno 650 (`0x06050002`, 1152 KB GMEM, up to 587 MHz) + Mesa `freedreno` OpenGL ES (`EAGL`)
- **Display**: Samsung `S6E3FC3` 1080×2400 AMOLED (`cont_splash_region@9c000000`) with SM8250 DPU 6.0 atomic multi-SSPP zero-copy hardware page-flipping (`0x9C000000` ↔ `0x9CA00000`, Write-Combine, 0% tearing), SM8250 DSI0 CMD DMA (`0x0ae94000`) brightness (`DCS 0x51` + `AppleARMBacklight` + `backlight-calibration-parameters` `2..500` nits), and AMOLED sleep/wake (`DCS 0x28`/`0x29`)
- **Touchscreen**: STMicroelectronics `FTS5CU56A` (`stm,fts_touch`, I2C `0x49`, SDA=GPIO12, SCL=GPIO13, INT=GPIO15, LDO=GPIO92)
- **Buttons & Power**: PM8150 Power (`0x008`), PM8150L Volume Up (`0x4c2`), clean Slide-to-Power-Off (`PSCI_SYSTEM_OFF` `0x84000008` after flushing `/private/var`)
- **Storage**: UFS `ufshc@1d84000` (dedicated `darwin16` APFS partition + 32.75 GiB native UFS `WRITE(10)` block-backed persistent `/private/var` via `diskfs=1`, leaving iOS 27.2 on `darwin` untouched)
- **Wi-Fi**: Qualcomm QCA6390 (`ath11k` PCIe)
- **Battery**: Maxim `MAX77705` fuel gauge (`0x36`) & 2A fast charger (`0x69`) with periodic `WDTCLR` watchdog pet over bit-banged I2C (GPIO 28/29)
- **Haptics**: Samsung `LINEAR_0832RC` LRA driven by `MAX77705` haptic H-bridge (`0x66`, `pm8150a_l10` / `ldoc10` 3.2V via RPMh VRM) + SM8250 `GCC_GP2` PWM (`0x00165000` → `gpio137`, `M=3`, `N=137` ≈ 164 Hz) via `/dev/hakios-haptic` (`haptic=5`)
- **Audio**: SM8250 ADSP (`pil_adsp_region@8a700000`, 44 MB) + APR + SMMU + `PRI_TDM_RX_0` (`gpio138` BCLK / `gpio141` FSYNC / `gpio140` DOUT, 4×32-bit 6.144 MHz) + Dual Cirrus Logic `CS35L41` Rev A0 smart amplifiers (`0x40` bottom/right, `0x41` top/left, bit-banged I2C GPIO 60/61, resets GPIO 69/75)
- **Jailbreak / Package Manager**: Procursus rootless bootstrap + Sileo 2.5.1 (stored in read-only 128 MiB `jb.apfs` tail of `darwin16`, symlinked at `/private/var/jb` across persistent `diskfs`)
