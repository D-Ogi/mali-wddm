# Architecture

Magi (`mali-wddm`) brings up native Windows 11 ARM64 graphics on Arm Mali GPUs, modeled directly on
the modular architecture and engineering discipline of Nagi (`D-Ogi/amdgpu-wddm`).

Unlike x86 PCs (which already ship UEFI + ACPI firmware), low-cost Arm tablets and SBCs ship U-Boot
with Device Tree (`.dtb`). Magi therefore consists of two cleanly separated tracks.

## 1. Platform bring-up track (`firmware/rk3562-edk2/` and `tools/efi/`)

1. **Stock ATF + U-Boot stays untouched on BootROM and slot A:**
   Rockchip BL31 (TF-A in EL3, `0x00040000`) provides standard `PSCI 1.0` SMC services (`CPU_ON`,
   system reset/off), while U-Boot initializes DRAM, PMIC RK817, clocks, and the MIPI-DSI panel
   (`800x1280`, framebuffer recorded in `/reserved-memory/drm-logo@0`).
2. **EDK II ARM64 payload chainloaded from slot B (`boot_b`) or RAM:**
   Packaged with a standard AArch64 Linux `Image` header so stock U-Boot (`booti`) can launch it
   without modifying BootROM or slot A Android.
3. **GOP framebuffer inheritance:**
   EDK II reads the active `drm-logo` address from the incoming FDT and exposes it to Windows as
   `EFI_GRAPHICS_OUTPUT_PROTOCOL` (GOP), giving immediate display output before any GPU driver loads.
4. **Minimal RAM-only ACPI tables:**
   - `MADT`: `arm,gic-400` (GICv2 @ `0xfe901000` / `0xfe902000`, 4 Cortex-A53 cores)
   - `GTDT`: ARMv8 generic timer
   - `FADT`: HW-reduced ACPI + PSCI 1.0 compliant flags
   - `DSDT`: `snps,dwc3` xHCI USB (`0xfe500000`), `rockchip,rk3562-dwcmshc` SDHCI eMMC (`0xff870000`),
     and `arm,mali-bifrost` GPU (`0xff320000`, 16 KB MMIO + GPU/MMU/Job IRQs)
5. **Nagi-style EFI stage (`tools/efi/`):**
   Optional RAM-only pre-boot stage for ACPI table verification/overrides and boot image gating.

## 2. Windows 11 ARM64 WDDM driver track (`driver/`)

Mirrors Nagi's staged bring-up:

1. **Stage M3 - Display-only KMD (`magikmd.sys` KMDOD):**
   Claims the ACPI Mali / display device, takes over the UEFI GOP framebuffer cleanly, and runs
   Windows DWM with zero GPU command submission yet (ADR 0004).
2. **Stage M4 - Positive-control MMIO and ARM LPAE MMU:**
   Verifies `GPU_ID` (`0x0000`), feature registers, GPU/MMU/Job interrupts, and builds 4-level 4 KB
   AArch64 LPAE page tables (`driver/kmd/mali_lpae.c`) for GPU virtual memory (`VidMm`).
3. **Stage M5 - Bifrost Job Manager submission:**
   Drives the three Bifrost Job Manager slots (`JS0` fragment, `JS1` vertex/tiler, `JS2` compute)
   with VidSch monitored fences, soft-stop preemption, and GPU reset / TDR recovery.
4. **Stage M6 - User-mode graphics stack (`driver/umd/` + Mesa):**
   Exposes `driver/contract/magi_caps.h` via `KMTQAITYPE_UMDRIVERPRIVATE` to a Mesa `panfrost` /
   `panvk` WDDM winsys, enabling Vulkan ICD, OpenGL/Zink, and DXVK / vkd3d-proton on ARM64.

## 3. Multi-GPU scaling

Hardware specifics are isolated into per-architecture tables (`driver/kmd/mali_profile.c`):

- **Bifrost Job Manager (`Mali-G52`, `Mali-G31`, `Mali-G72`):** first target (RK3562, RK3566, RK3568).
- **Valhall Job Manager (`Mali-G57`):** shared JM ring/MMU path with updated feature tables.
- **CSF (`Mali-G610`, `Immortalis`, e.g. RK3588):** separate firmware/queue backend planned behind the
  same WDDM contract once JM is stable.
- Unknown `GPU_ID` values fail closed.
