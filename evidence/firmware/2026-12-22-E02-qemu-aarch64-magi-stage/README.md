# Evidence E02: Live QEMU AArch64 EDK II Boot of magi-stage.efi and RK3562 ACPI 6.5 Tables

- Date: 2026-12-22
- Target environment: `qemu-system-aarch64` (`-M virt -cpu cortex-a53 -smp 4 -m 1024 -device ramfb`)
- Firmware: `edk2-aarch64-code.fd` (`edk2-stable202408-prebuilt.qemu.org`)
- Artifacts exercised:
  - `tools/efi/magi-stage/` -> `magi-stage.efi` (18432 bytes, ARM64 `0xAA64`, `EFI_APPLICATION`, LLVM 23.1.4)
  - `firmware/rk3562-edk2/AcpiTables/board_rk3562.json` + `Dsdt.asl` -> `FADT.aml`, `MADT.aml`, `GTDT.aml`, `SPCR.aml`, `PPTT.aml`, `DSDT.aml` (ACPICA `iasl` 20260930 round-trip verified)
- Raw immutable log: [qemu-boot.log](qemu-boot.log)
- Repro command: `pwsh -NoProfile -File tools/efi/magi-stage/run_qemu.ps1`
