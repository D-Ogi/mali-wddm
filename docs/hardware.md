# Hardware inventory

## Unit A - DOOGEE U10 (Rockchip RK3562)

All addresses below come from the immutable stock firmware dump capture in
[E00](../evidence/firmware/2026-12-22-E00-doogee-u10-stock-dump/dump-recon.txt) (archive
`DOOGEE_RK1_EEA_rk3562_A16_D4-user_20260708.1515.zip`). Live silicon verification of OTP bits,
`CurrentEL`, and `GPU_ID` is queued in [E01](../experiments/E01-live-otp-and-currentel/README.md).

| Subsystem | DTB node / compatible | Base address / details | Windows ARM64 path |
|---|---|---|---|
| SoC / Board | `rockchip,rk3562-rk817-tablet` | 4x Arm Cortex-A53 | ACPI `MADT` + `PPTT` |
| Interrupt controller | `/interrupt-controller@fe901000` (`arm,gic-400`) | GICD `0xfe901000` (4 KB), GICC `0xfe902000` (8 KB) | ACPI `MADT` (GICv2) |
| PSCI / Secure monitor | `/psci` (`arm,psci-1.0`) | ATF BL31 loaded at `0x00040000`, OP-TEE at `0x08400000` | ACPI `FADT` PSCI flags |
| GPU | `/gpu@ff320000` (`arm,mali-bifrost`) | `0xff320000`, size `0x4000`, power domain `pd_gpu@8` (`0xff258000`) | `magikmd.sys` (Magi WDDM) |
| Display engine | `/vop@ff400000` + `/dsi@ffb10000` | Panel `aoly,sl008pa21y1285-b00`, `800x1280` | Inherited `drm-logo` GOP first |
| Storage (eMMC) | `/mmc@ff870000` (`rockchip,rk3562-dwcmshc`) | `0xff870000` (64 KB), Synopsys SDHCI | Built-in `sdbus.sys` / `sdstor.sys` |
| USB (DRD / xHCI) | `/usbdrd/usb@fe500000` (`snps,dwc3`) | `0xfe500000` (4 MB), Synopsys DWC3 | Built-in `usbxhci.sys` |
| Touchscreen | `/i2c@ffa10000/ts@40` (`GSL,GSL3673_800X1280`) | Silead GSL3673 over I2C (`0x40`) | Silead I2C driver (later milestone) |
| PMIC / Charger | `/i2c@ff200000/pmic@20` (`rockchip,rk817`) | I2C `0x20` + Type-C `hynetek,husb320` (`0x21`) | Read-only in early bring-up |
| OTP / eFuse | `/otp@ff930000` (`rockchip,rk3562-otp`) | `0xff930000` (16 KB) | Strictly read-only |
| Bootloader | `uboot_a.bin` FIT (`rk3562-evb`) | U-Boot @ `0x00200000`, FIT `signature` node has no RSA `value`, no `bootefi` | Chainload EDK II via `boot_b` |

## Safety envelopes

- **OTP (`0xff930000`):** never write.
- **RK817 PMIC (`0x20`):** never modify charge termination voltage or thermal cutoffs from
  experimental firmware or Windows bring-up code.
- **Slot A Android:** keep `uboot_a`, `boot_a`, `system_a`, and `vbmeta_a` backed up and untouched
  during EDK II bring-up; test from RAM or slot B (`boot_b`).
