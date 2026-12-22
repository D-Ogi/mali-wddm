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

Pending Unit A USB reconnection.
