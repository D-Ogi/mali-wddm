# E00 - DOOGEE U10 (RK3562) Stock Firmware Dump Recon

## Hypothesis

Stock firmware images from `DOOGEE_RK1_EEA_rk3562_A16_D4-user_20260708.1515.zip` contain enough
hardware and bootloader metadata (FIT header, `MiniLoaderAll.bin`, `u-boot.bin`, `rk-kernel.dtb`) to
determine:

1. Whether `uboot_a.bin` carries an RSA signature or is an unsigned SDK build.
2. Whether stock `u-boot.bin` includes `EFI_LOADER` (`bootefi`).
3. Exact MMIO base addresses for GIC, GPU, display, eMMC, USB, OTP, touch, and PMIC.

## Procedure

Inspect unpacked stock firmware binaries read-only with a Python FDT/header parser and record SHA-256
digests, FIT signature nodes, `RSAK` block contents, `u-boot.bin` capability strings, and
`rk-kernel.dtb` hardware nodes into `evidence/firmware/2026-12-22-E00-doogee-u10-stock-dump/dump-recon.txt`.

## Expected result

- If hardware BootROM Secure Boot were enforced in stock firmware, `uboot_a.bin` FIT would carry a
  populated 256-byte RSA-2048 `value` property and `MiniLoaderAll.bin` would embed a non-zero public
  key in `RSAK`.
- If stock `u-boot.bin` lacks `bootefi`, EDK II must be chainloaded via `booti` (AArch64 Linux
  `Image` header).

## Result

Completed 2026-12-22. Raw evidence:
[dump-recon.txt](../../evidence/firmware/2026-12-22-E00-doogee-u10-stock-dump/dump-recon.txt).

- `uboot_a.bin` `/configurations/conf/signature` specifies `algo = sha256,rsa2048` and
  `key-name-hint = dev`, with **no `value` property** (hashes are plain `sha256`).
- `MiniLoaderAll.bin` `RSAK` block (`0xee2a`) has only 7 non-zero bytes in its 512-byte key area.
- Stock `u-boot.bin` contains `booti` and `drm-logo`, and does **not** contain `bootefi` or
  `efi_bootmgr`.
- `rk-kernel.dtb` identifies `arm,gic-400` (`0xfe901000`/`0xfe902000`), `arm,mali-bifrost`
  (`0xff320000`, `0x4000`), `arm,psci-1.0`, `snps,dwc3` (`0xfe500000`), `rockchip,rk3562-dwcmshc`
  (`0xff870000`), `vop@ff400000` + `dsi@ffb10000` (`800x1280`), `GSL,GSL3673_800X1280` (`i2c@ffa10000`
  `0x40`), `rockchip,rk817` (`i2c@ff200000` `0x20`), and `otp@ff930000`.

## Facts updated

Added `M1`-`M11` in `docs/facts/data/hardware.yaml` and `docs/facts/data/firmware.yaml`. Live OTP
and `CurrentEL` verification stays `HYPOTHESIS` (`M8`) until `E01` runs on Unit A.
