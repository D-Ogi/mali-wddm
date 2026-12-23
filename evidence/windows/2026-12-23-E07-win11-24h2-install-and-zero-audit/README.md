# E07 - On-Device Windows 11 24H2 Pro ARM64 Install and 0/0/0/0 Adversarial Audits

- **Date:** 2026-12-23
- **Hardware:** Unit A - DOOGEE U10 tablet (Rockchip RK3562, 4x Arm Cortex-A53 ARMv8.0 `MIDR=0x410FD034`, GIC-400 GICv2, 4 GB RAM, 800x1280 MIPI-DSI panel, 128 GB internal eMMC on Synopsys DWCMSHC `0xFF870000`).
- **Target OS:** Official Microsoft Windows 11 24H2 Pro ARM64 (pl-PL) installed on-device onto dedicated GPT partition `win11` (Partition 26, 53.93 GiB, `MS_BASIC_DATA_GUID`) alongside untouched Android 13 slot `_a` (`userdata` shrunk cleanly with `build_dualboot_gpt.py`).

## Verified Milestones

1. **5-Driver Windows 11 24H2 ARM64 Stack - Blind Adversarial Audit `0/0/0/0 APPROVE` (R18):**
   - `driver/kmd/magikmd.sys` (ARM64 WDDM KMDOD + Mali-G52 MMU/JM/VOP2/SCMI escapes, `61440 B` release / `61952 B` lab, HVCI `0x1000` aligned, W^X clean)
   - `driver/platform/storage/rk3562emmc/rk3562emmc.sys` (Boot-Start Storport, 32-bit Hardware ADMA2 + `GSIV 95` IRQ + `Dma32BitAddresses=TRUE` + `dc civac`, `27536 B`)
   - `driver/platform/input/magitouch/magitouch.sys` (KMDF 1.33 + VHF Multi-Touch for Silead GSL3673 on I2C2 `0xFFA10000`, `26512 B`)
   - `driver/platform/net/magiwifi/magiwifi.sys` (NDIS 6.80 miniport for SeekWave SKW6621S SDIO Wi-Fi 6 on `0xFF890000`, `20848 B`)
   - `driver/platform/bt/magibt/magibt.sys` (KMDF 1.33 BTHX HCI transport, `18248 B`)
   - All 5 driver packages pass `Inf2Cat` (0 errors, 0 warnings) and Authenticode SHA-256 signing via `stage_driver_bundle.ps1`.
   - All 14 pure-C11 host unit tests, 5 Python test suites, and 6 ACPICA `iasl` round-trip ACPI 6.5 tables pass in `tools/quality/quick.ps1`.

2. **RK3562 EDK II Firmware & Bring-Up Tooling (21 Files) - Blind Adversarial Audit `0/0/0/0 APPROVE` (R12):**
   - `MagiArmv8CompatDxe.c` + `MagiLseStub.S` (`3760 B` position-independent AArch64 shim):
     - Native bypass on ARMv8.4+ (`Atomic >= 2 && LRCPC >= 2`).
     - `MakeExactPageWritable()` probes live EL1/EL2 write permission via `AT S1E1W`/`AT S1E2W` before single-page `Cpu->SetMemoryAttributes(..., 0x1000, 0)`, followed by PoC D-cache clean (`WriteBackDataCacheRange`) + I-cache invalidation (`InvalidateInstructionCacheRange`).
     - Full ARMv8.1 LSE (`LDADD`/`LDCLR`/`LDEOR`/`LDSET`/`LDSMAX`/`LDSMIN`/`LDUMAX`/`LDUMIN`/`SWP`/`CAS`/`CASP`), ARMv8.3 `LDAPR{B,H,}`, and ARMv8.4 `LDAPUR`/`STLUR` emulation with `FEAT_PAN` save/clear/mirror/restore, `AT S1E0R` PAN violation synthesis, `dmb sy` ordering for Device/Outer-Shareable DMA memory, zero-stack-touch EL1t/EL1h prologue, and 16-byte nested EL1h SMP TOCTOU recovery.
   - `Rk3562FbDebugLib`, `Rk3562HighMemDxe`, `FdtDrmLogoGopDxe`, `tools/usb-bridge/` (`GenericUsbFn`/WinUSB + `MAGI_USB_TCP_FLAG_FIN` half-close + Job Object `exec`), `driver/platform/dualboot/` (`MagiBootSwitch.exe` + `android_bcb.c` + UAC manifest), `tools/gpu-diag/magi_gpu_diag.c` (PMBR + 4-CRC32 GPT verification + `--gpt-env`), and `tools/win11-deploy/` (`winpe_startnet.cmd`, `winpe_install_win11.cmd`, `Unattend.xml`, `build_dualboot_gpt.py`).

3. **Live On-Device Windows 11 24H2 Pro ARM64 (pl-PL) Installation on Unit A eMMC:**
   - Booted WinPE 24H2 ARM64 from `boot_b` (`Rk3562Pkg` + `MagiArmv8CompatDxe`) onto physical DOOGEE U10.
   - `winpe_install_win11.cmd` resolved verified GPT partitions via `magi_gpu_diag.exe --gpt-env`, formatted `win11` (Partition 26, 53.93 GiB) as NTFS `C:`, applied Windows 11 24H2 Pro ARM64 (pl-PL) via `dism /Apply-Image`, injected all 5 signed ARM64 drivers via `dism /Add-Driver`, staged `system32`, `MagiFw`, and `Unattend.xml`, wrote native UEFI BCD to `cache` ESP via `bcdboot C:\Windows /s S: /f UEFI` (`testsigning on`, `nointegritychecks on`), and cleanly completed `wpeutil reboot` in 11 min 14 s (`04:37:11 -> 04:48:25`).

4. **Measured Stock Rockchip U-Boot A/B Slot Switch Quirk (`slot_b`):**
   - After `adb reboot bootloader` + `fastboot set_active b` (`slot-retry-count:b` = 7), the first `fastboot reboot` returns to `fastboot` in ~4 s with `slot-retry-count:b` decremented to 6.
   - A second `fastboot reboot` boots `boot_b` (`Rk3562Pkg` UEFI -> native Windows 11 24H2 on `win11`) cleanly without returning to `fastboot`.
