# ADR 0003 - RK3562 EDK II chainload and slot B safety

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

Unit A (DOOGEE U10, Rockchip RK3562) boots via BootROM -> `MiniLoaderAll` -> Rockchip ATF BL31
(`0x00040000`) + OP-TEE (`0x08400000`) + U-Boot (`0x00200000`). Stock `u-boot.bin` does not include
`CONFIG_CMD_BOOTEFI` (`E00`), so it cannot directly launch a UEFI application. At the same time,
replacing BootROM/SPL/DRAM init is high-risk and unnecessary: stock ATF + U-Boot already initialize
DRAM, clocks, PMIC RK817, eMMC, USB, and the `800x1280` MIPI-DSI panel (`drm-logo`).

## Decision

Follow the same chainload strategy proven by `Renegade Project` and `NarYuki/PS4-EDK2`:

1. Keep stock `MiniLoaderAll`, ATF BL31 (`PSCI 1.0`), and slot A Android partitions untouched.
2. Package a minimal TianoCore **EDK II ARM64** firmware image with an AArch64 Linux `Image` header
   (magic `ARMd`) so stock U-Boot `booti` launches it cleanly from RAM or slot B (`boot_b`).
3. Inherit the already-active `drm-logo` framebuffer from the FDT passed in `x0` and expose it as
   UEFI GOP (`EFI_GRAPHICS_OUTPUT_PROTOCOL`).
4. Install minimal RAM-only ACPI tables (`MADT` GIC-400, `GTDT`, `FADT` PSCI, `DSDT` for `snps,dwc3`
   xHCI, `dwcmshc` SDHCI, and `arm,mali-bifrost`), leaving NVRAM/flash untouched.

## Consequences

- Zero brick risk to BootROM or slot A Android; recovery is a single slot switch or RKDevTool restore.
- Early Windows 11 ARM64 WinPE bring-up immediately gains display (GOP) and USB input/storage/network
  (`usbxhci.sys`) without writing a MIPI-DSI panel driver first.
- A live check (`E01`) must confirm `CurrentEL` (EL1 vs EL2) and `rockchip-otp` bits before flashing
  slot B.
