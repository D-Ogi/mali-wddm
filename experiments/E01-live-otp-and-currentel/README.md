# E01 - Live OTP, CurrentEL, GPU_ID, and drm-logo capture on Unit A

## Hypothesis

On live Unit A (DOOGEE U10, RK3562), read-only Linux/Android kernel inspection will confirm:

1. Rockchip BootROM OTP Secure Boot eFuse is not blown (confirming `M8`).
2. U-Boot hands off to the kernel at EL1 or EL2 with active `PSCI 1.0` SMC services.
3. `/reserved-memory/drm-logo` holds a concrete physical framebuffer address and size in RAM.
4. Mali-G52 exposes its exact `GPU_ID`, `SHADER_PRESENT`, and `L2_FEATURES` values for positive
   control under Windows later.

## Procedure (read-only via ADB)

Run once Unit A is connected over USB with root/debug shell (strictly read-only commands - zero
writes to OTP, flash, or registers):

1. Capture `dmesg` lines matching `PSCI`, `CPU: All CPU(s) started at`, `drm-logo`, `mali`,
   `bifrost`, `rk3562`, `GSL`, `dwc3`, and `mmc`.
2. Capture `/proc/device-tree/reserved-memory/drm-logo*/reg` (hex dump).
3. Capture Mali sysfs/debugfs identity (`/sys/class/misc/mali0/device/gpuinfo` or equivalent).
4. Read-only dump of `/sys/bus/nvmem/devices/rockchip-otp0/nvmem` (scrubbing any unique serial/UUID
   bytes before saving to `evidence/linux/YYYY-MM-DD-E01-live-otp-and-currentel/`).

## Expected result

- If `CPU(s) started at EL2`, EDK II can initialize full EL2 virtualization/hypervisor structures; if
  `EL1`, EDK II and Windows 11 ARM64 boot in EL1 mode (without VBS/Hyper-V).
- Recording exact `GPU_ID` establishes the positive control baseline for Stage M4 (`magikmd.sys`).

## Result

- **E01a (2026-12-22, non-root ADB shell `uid=2000`):** Partial capture completed in
  [live-shell-recon.txt](../../evidence/linux/2026-12-22-E01a-live-shell-recon/live-shell-recon.txt).
  - Confirmed live GPU: `Mali-G52 1 cores r1p0 0x07040002` (`GPU_ID 0x74021000`, `M12`) with
    `ff100000.clock-controller`, `pd_gpu`, `firmware:scmi` (`protocol@14`), and `vdd-gpu`.
  - Identified live SDIO Wi-Fi chip: `Seekwave SKW6621S` (`M13`, not Broadcom AP6255).
  - Confirmed 4x Cortex-A53 (`part 0xd03 rev 4`), 4 KB pages, `3995580 kB` RAM, native `800x1280` @
    `60.00 Hz` (`M14`), and full A/B eMMC slots (`uboot_a/b`, `boot_a/b`, `vbmeta_a/b`, `M15`).
- **E01b-fastboot (2026-12-22, stock U-Boot fastboot `VID_18D1&PID_4D00`, zero flash writes):**
  Completed in [fastboot-getvar.txt](../../evidence/firmware/2026-12-22-E01b-fastboot-getvar/fastboot-getvar.txt).
  - Live U-Boot `at-vboot-state` confirmed `avb-perm-attr-set=0`, `avb-locked=0`,
    `avb-unlock-disabled=0`, `bootloader-locked=0`, `avb-min-versions=0:0,4096:0,4097:0`, and
    `at-attest-dh: dh not set` (`M19`).
  - Confirmed `variant=userdebug`, `max-download-size=0x04000000` (64 MiB), `boot_b=0x4000000`
    (64 MiB), `uboot_b=0x400000` (4 MiB), `current-slot=a` (`slot-successful:a=yes`,
    `slot-successful:b=no`), and clean return to slot `_a` via `fastboot continue`.
- **E01b-live (2026-12-22, RAM-only `fastboot boot` of `tools/efi/e01b-probe`, zero eMMC writes):**
  **CONFIRMED.** Captured live on the 800x1280 MIPI-DSI display in
  [e01b-live-screen.jpg](../../evidence/firmware/2026-12-22-E01b-live-silicon-probe/e01b-live-screen.jpg)
  and [e01b-live-values.txt](../../evidence/firmware/2026-12-22-E01b-live-silicon-probe/e01b-live-values.txt).
  - `CurrentEL = EL2 (0x08)` (`M20`) - full ARMv8 hypervisor/EL2 handoff!
  - `MIDR_EL1 = 0x410FD034` (Cortex-A53 r0p4), `ID_AA64MMFR0_EL1 = 0x1122` (40-bit PA, 4 KB granule).
  - `CNTFRQ_EL0 = 24000000 Hz`, `PSCI_VERSION = 0x00010001` (PSCI 1.1 via SMC, `M20`).
  - `FDT_PHYS = 0x08300000` (size `0x27000`), `MEM0 = 0x00200000` (`0x08200000` B), `MEM1 = 0x08E00000` (`0xF3200000` B) around a 10 MiB OP-TEE carveout (`M22`).
  - `drm-logo@0 = 0xF9E00000` (size `0x7D0000`), verified visually as 32-bit BGRA8 linear scanout (`M21`).
