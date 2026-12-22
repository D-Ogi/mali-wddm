# firmware/rk3562-edk2/

Target home for the minimal TianoCore EDK II ARM64 chainload package (`Rk3562Pkg`) for Unit A
(DOOGEE U10, Rockchip RK3562), following [ADR 0003](../../docs/adr/0003-rk3562-edk2-chainload-and-slot-b-safety.md).

## Planned deliverables (M2)

1. **AArch64 Linux `Image` shim header:** Prepended to `FVMAIN_COMPACT` so stock U-Boot `booti`
   boots EDK II from RAM or `boot_b` without modifying BootROM or slot A Android.
2. **FDT `drm-logo` GOP driver:** Parses `/reserved-memory/drm-logo@*` from the FDT passed in `x0`
   and exposes the `800x1280` (or rotated `1280x800`) framebuffer via `EFI_GRAPHICS_OUTPUT_PROTOCOL`.
3. **Minimal RAM-only ACPI tables (`AcpiTables/`):**
   - `Madt.aslc` - `arm,gic-400` (`0xfe901000` GICD, `0xfe902000` GICC, 4x Cortex-A53)
   - `Gtdt.aslc` - ARMv8 Generic Timer
   - `Fadt.aslc` - HW-reduced ACPI + `PSCI 1.0` compliant boot flags
   - `Dsdt.asl` - `snps,dwc3` xHCI (`0xfe500000`), `dwcmshc` SDHCI eMMC (`0xff870000`), and
     `arm,mali-bifrost` GPU (`0xff320000`, 16 KB MMIO)
4. **Serial / framebuffer early console:** Early bring-up log over FIQ debugger UART and GOP screen.

Prerequisites before M2 coding starts: capture live `CurrentEL`, `drm-logo` physical address, and
OTP bits in [E01](../../experiments/E01-live-otp-and-currentel/README.md).
