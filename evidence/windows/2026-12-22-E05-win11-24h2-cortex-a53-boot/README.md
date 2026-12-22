# E05 - Windows 11 24H2 ARM64 Boot on ARMv8.0 Cortex-A53 + GICv2 via MagiArmv8CompatDxe

- **Date:** 2026-12-22
- **Target OS:** Official Microsoft Windows 11 24H2 ARM64 WinPE (`10.1.26100.9457`, staged with `magikmd.sys`, `magikmd.inf`, and 6 ACPICA-verified RK3562 ACPI tables)
- **Target CPU/GIC:** Pure ARMv8.0 `cortex-a53` (`ID_AA64ISAR0_EL1.Atomic = 0`, `ID_AA64ISAR1_EL1.LRCPC = 0`) with `GICv2` (`-M virt,gic-version=2 -cpu cortex-a53 -smp 4 -m 2048`), matching DOOGEE U10 (RK3562) ISA and interrupt architecture.
- **Compatibility Layer:** `firmware/rk3562-edk2/Rk3562Pkg/Drivers/MagiArmv8CompatDxe` (`2608 B` position-independent AArch64 trap stub) + `MagiChainBootApp`.

## Key Results

1. **Without `MagiArmv8CompatDxe`:** Windows 11 24H2 `ntoskrnl.exe` traps immediately on `ldeor w2, w8, [x8]` (`0xb8222108`, RVA `0x7724a0`) into `winload.efi`'s early spin vector (`+0x1a00`).
2. **With `MagiArmv8CompatDxe`:**
   - Detects `Atomic=0, LRCPC=0` at boot (automatically bypasses with zero overhead on ARMv8.2+ SoCs such as RK3566/RK3568/RK3588).
   - At `ExitBootServices`, hooks `winload.efi`'s early vector table (`.trans` slack) AND `ntoskrnl.exe`'s `KiArm64ExceptionVectors` (`+0x000` EL1 Sync + `El0NonSvc` EL0 Sync in `.text` slack).
   - Emulates ARMv8.1 LSE (`LDADD`/`LDCLR`/`LDEOR`/`LDSET`/`LDSMAX`/`LDSMIN`/`LDUMAX`/`LDUMIN`/`SWP`/`CAS`/`CASP`), ARMv8.3 RCPC (`LDAPR{B,H}`), and ARMv8.4 RCPC2 (`LDAPUR`/`STLUR`) via native ARMv8.0 `LDAXR`/`STLXR`/`LDAXP`/`STLXP`/`DMB`.
   - Probes target addresses via `AT S1E1{R,W}` / `AT S1E0{R,W}` and synthesizes exact architectural `FAR_EL1` + `ESR_EL1` Data Aborts when unmapped (enabling `ntoskrnl.exe` `INIT` `__try/__except` probes such as `0xffeffffffffffffc`, demand paging, and EL0 copy-on-write).
3. **Live Visual Confirmation:**
   - `win11-24h2-cortex-a53-spinner.png` (`t=70s`): live Windows 11 24H2 boot spinner running under TianoCore UEFI GOP on Cortex-A53 + GICv2.
   - `win11-24h2-cortex-a53-winpeshl-gui.png` (`t=120s`): full user-mode Windows 11 24H2 `winpeshl.exe` GUI window rendered via `BasicDisplay.sys` / `dxgkrnl` / `win32k` / `csrss.exe` / `ntdll.dll`.
   - `qemu-uefi-serial.log`: complete UEFI handoff log confirming both hooks installed cleanly.
   - **EL2 (`virtualization=on`) verification:** Re-tested with `-M virt,gic-version=2,virtualization=on -cpu cortex-a53 -smp 4 -m 2048` matching DOOGEE U10's EL2 handoff (`M20`); `winload.efi` dropped cleanly from EL2 to EL1t (`t=25s` boot spinner `nonblack=36476/480000`, `t=115s` full `winpeshl.exe` GUI `nonblack=413209/480000`).
