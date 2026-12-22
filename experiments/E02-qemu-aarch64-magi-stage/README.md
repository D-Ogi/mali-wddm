# Experiment E02: Live QEMU AArch64 EDK II Verification of magi-stage.efi and RK3562 ACPI Tables

## Hypothesis

1. The freestanding ARM64 PE32+ UEFI stage (`tools/efi/magi-stage/src/main.c` compiled with LLVM 23
   `clang --target=aarch64-unknown-windows` + `lld-link /SUBSYSTEM:EFI_APPLICATION`) boots cleanly
   under real AArch64 EDK II firmware on a Cortex-A53 CPU profile.
2. `magi-stage.efi` reads AArch64 system registers (`CurrentEL`, `MIDR_EL1`, `ID_AA64MMFR0_EL1`,
   `CNTFRQ_EL0`), locates `EFI_GRAPHICS_OUTPUT_PROTOCOL`, validates all 6 RK3562 ACPI 6.5 `.aml`
   tables from `\MAGI\ACPI\` on the ESP, and completes a live `EFI_ACPI_TABLE_PROTOCOL`
   `InstallAcpiTable` + `UninstallAcpiTable` round-trip using `PPTT.aml`.

## Result

**CONFIRMED.**

Raw capture: [evidence/firmware/2026-12-22-E02-qemu-aarch64-magi-stage/qemu-boot.log](../../evidence/firmware/2026-12-22-E02-qemu-aarch64-magi-stage/qemu-boot.log)

Key observed values:
- `CurrentEL=1 (raw=0x00000004)`
- `MIDR_EL1=0x410FD034 impl=0x41 part=0xD03 (Cortex-A53 r0p4)`
- `ID_AA64MMFR0_EL1=0x0000000000001122 pa_bits=40 tgran4_supported=YES`
- `CNTFRQ_EL0=62500000 Hz`
- `EFI_GRAPHICS_OUTPUT_PROTOCOL`: `PRESENT 800x600 fmt=1 fb=0x000000007C7A0000 size=0x00300000`
- `EFI_ACPI_TABLE_PROTOCOL`: `PRESENT`; all 6 RK3562 tables (`FACP`, `APIC`, `GTDT`, `SPCR`,
  `PPTT`, `DSDT`) passed checksum + header verification; live `InstallAcpiTable` +
  `UninstallAcpiTable` round-trip on `PPTT.aml` returned `OK (key=11)`.
- Clean exit via `RuntimeServices->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL)`.
