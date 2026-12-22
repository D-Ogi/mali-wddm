# E06 - Live Physical DOOGEE U10 Boot of Windows 11 24H2 ARM64 from Internal eMMC

- **Date:** 2026-12-22
- **Hardware:** Unit A - DOOGEE U10 tablet (Rockchip RK3562, 4x Arm Cortex-A53 ARMv8.0 `MIDR=0x410FD034`, GIC-400 GICv2, 4 GB RAM, 800x1280 MIPI-DSI panel, 128 GB internal eMMC on Synopsys DWCMSHC `0xFF870000`).
- **Firmware:** `Rk3562Pkg` TianoCore EDK II UEFI v2.70 (`RK3562_EFI.fd`, 3,145,728 B) packed into `rk3562_uefi_boot.img` (3,309,568 B) and RAM-booted via `fastboot boot` (zero writes to BootROM, `uboot_a`, `trust_a`, `resource_a`, `boot_a`, `super`, or `userdata`).
- **Target OS:** Official Microsoft Windows 11 24H2 ARM64 WinPE (`10.1.26100.9457`), staged with `magikmd.sys` (ARM64 WDDM KMD), `magikmd.inf`, 6 ACPICA-verified RK3562 ACPI 6.5 tables, `MagiArmv8CompatDxe.efi`, and `MagiChainBootApp.efi`.

## Deployment & Boot Sequence

1. **Internal eMMC ESP provisioning (`cache` partition only):**
   - `fastboot getvar partition-size:cache` -> `0x18000000` (384 MiB / 402,653,184 B), `max-download-size: 0x04000000` (64 MiB).
   - Packed the 368 MiB (`385,875,968 B`) FAT32 ESP (`magi_win11_24h2_a53.fat32`, SHA-256 prefix `fb9f39583da21150`) into a 6-transfer Android sparse image (`353,886,708 B`, 35 sparse chunks, verified byte-for-byte SHA-256 identical on unpack) using `tools/boot-kit/pack_sparse_img.py`.
   - `fastboot flash cache magi_win11_24h2_a53.simg` succeeded 6/6 chunks in `12.926 s`, leaving Android slot `_a` and `userdata` completely untouched.
2. **Live UEFI -> Windows 11 24H2 handoff (`fastboot boot rk3562_uefi_boot.img`):**
   - `Rk3562HighMemDxe` published 3.89 GiB DRAM while excluding OP-TEE (`0x08400000..0x08E00000`), ATF BL31 (`< 0x00200000`), and OTP (`0xFF930000`), and reserved `drm-logo@0` (`0xF9E00000..0xFA5D0000`) as `EfiReservedMemoryType` (`EFI_MEMORY_WC`).
   - `Rk3562AcpiDxe` installed 6 ACPICA-verified ACPI 6.5 tables (`FADT`, `MADT` GIC-400, `GTDT` 24 MHz, `SPCR`, `PPTT`, `DSDT` with `ACPI\MALI0052`).
   - `Rk3562DevicesDxe` configured RK3562 `PERI_CRU 0xFF130148` (`400 KHz` -> `24 MHz`) + DWCMSHC DLL bypass (`0x800=0x01000001`, `0x804=0x80000000`, `0x80C=0x0C000000`) + CPU PIO, enumerated all 28 block handles (`BLK[0]..BLK[27]`), mounted `cache` as FAT32 `SimpleFileSystem`, silenced the lower-half bring-up overlay (keeping `ramoops` active), cleared the 800x1280 display, and auto-launched `\EFI\Microsoft\Boot\bootmgfw.efi`.
   - `MagiArmv8CompatDxe` detected pure ARMv8.0 Cortex-A53 (`Atomic=0`, `LRCPC=0`) and installed the 2608 B ARMv8.1-8.4 trap-and-emulate shim across `winload.efi` and `ntoskrnl.exe` at `ExitBootServices`.
3. **Observed Live Result on Physical DOOGEE U10 Screen:**
   - Windows 11 24H2 (`10.1.26100.9457`) booted cleanly with zero resets all the way through kernel init, `acpi.sys`, `BasicDisplay.sys`/`dxgkrnl`/`win32k`, `csrss.exe`, `winpeshl.exe`, and `wpeinit` completion into a live interactive `cmd.exe` window with blinking command prompt on the physical 800x1280 MIPI-DSI panel of Unit A (confirmed visually on live hardware by operator).
   - Holding Power ~8 s cleanly reboots back into untouched stock Android slot `_a` at any time.
