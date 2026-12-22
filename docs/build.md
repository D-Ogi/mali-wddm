# Build and Toolchain Guide

## 1. Host Quality Gates (Python + C11)

Requirements on Windows x64 (or Linux CI):

- PowerShell 7 (`pwsh`)
- Python 3.10+ (standard library only)
- A host C11 compiler (`gcc` via MSYS2/MinGW on Windows, or `gcc`/`clang` on Linux)

Run the full quality gate suite (Python unit tests, register catalog freshness, facts graph
freshness, ACPICA `iasl` verification, pure-C host unit tests, ARM64 `magikmd.sys` release + lab
cross-builds + PE/HVCI gate, and ARM64 `magi-stage.efi` cross-build):

```powershell
pwsh -NoProfile -File tools/quality/quick.ps1
```

## 2. ARM64 Windows 11 WDDM KMD Cross-Build (`magikmd.sys`)

Magi cross-compiles native Windows 11 ARM64 kernel drivers (`IMAGE_FILE_MACHINE_ARM64`, `0xAA64`)
from a Windows x64 workstation using LLVM (`clang-cl` + `lld-link`) and the official Microsoft
ARM64 WDK/SDK NuGet packages, with no Visual Studio ARM64 workload required.

### One-time ARM64 WDK setup

```powershell
pwsh -NoProfile -File tools/toolchain/setup_arm64_wdk.ps1
```

This downloads and unpacks `Microsoft.Windows.WDK.ARM64`, `Microsoft.Windows.SDK.CPP.arm64`, and
`Microsoft.Windows.SDK.CPP` (`10.0.26100.6584`) into gitignored `toolchain/nuget/`.

### Building `magikmd.sys` (release and lab flavours)

```powershell
# Release flavour (default; raw MMIO lab escapes compiled out)
pwsh -NoProfile -File driver/kmd/build.ps1 -Flavour release

# Lab flavour (includes MAGI_ESC_OP_LAB_MMIO_READ diagnostic escape)
pwsh -NoProfile -File driver/kmd/build.ps1 -Flavour lab
```

Outputs are written to `build/kmd-arm64-<flavour>/package/{magikmd.sys, magikmd.inf}` and
automatically checked by `tools/quality/verify_kmd_pe.py` for:

- `IMAGE_FILE_MACHINE_ARM64 (0xAA64)` and PE32+ `IMAGE_SUBSYSTEM_NATIVE`
- `NX_COMPAT`, `DYNAMIC_BASE`, `SectionAlignment >= 0x1000`, zero RWX sections (HVCI W^X)
- WDDM `DxgkInitializeDisplayOnlyDriver` and `ntoskrnl.exe` imports
- Byte-level flavour isolation (zero lab escape markers in `release`)

## 3. ACPI 6.5 Table Generation and ACPICA Verification

```powershell
python tools/acpi/build_acpi_tables.py --verify
```

Requires ACPICA `iasl` in `PATH` or at `P:\BC-250\toolchain\acpica-iasl-20260930\iasl.exe` (or pass
`--iasl <path>`). Generates and round-trip disassembles `FADT.aml`, `MADT.aml`, `GTDT.aml`,
`SPCR.aml`, `PPTT.aml`, and `DSDT.aml`.

## 4. ARM64 UEFI Stage (`magi-stage.efi`) and Live QEMU AArch64 Verification

Build the freestanding PE32+ ARM64 UEFI application (`tools/efi/magi-stage/`):

```powershell
pwsh -NoProfile -File tools/efi/magi-stage/build.ps1
```

Boot `magi-stage.efi` live inside QEMU AArch64 (`-M virt -cpu cortex-a53`) with real EDK II UEFI
firmware (`edk2-aarch64-code.fd`), `ramfb` UEFI GOP, and the 6 compiled RK3562 ACPI tables:

```powershell
pwsh -NoProfile -File tools/efi/magi-stage/run_qemu.ps1
```

## 5. Full RK3562 EDK II Build (`Rk3562Pkg`) and Zero-Photo USB-C Bring-Up

Build the complete TianoCore EDK II UEFI firmware for DOOGEE U10 (RK3562) including
`Rk3562HighMemDxe`, `FdtDrmLogoGopDxe`, `Rk3562AcpiDxe`, `Rk3562DevicesDxe`,
`MagiArmv8CompatDxe`, and `MagiChainBootApp`:

```powershell
pwsh -NoProfile -File firmware/rk3562-edk2/build_edk2.ps1 -Target RELEASE
```

Run a RAM-only test on Unit A with automatic zero-photo USB-C log retrieval via Linux
`ramoops`/`pstore` (`/sys/fs/pstore/console-ramoops-0`):

```powershell
pwsh -NoProfile -File tools/boot-kit/run_u10_ram_test.ps1
```

## 6. Slot B (`boot_b`) Android Boot Image Packer and FAT32 ESP Packer

Wrap an EDK II `RK3562_EFI.fd` image with the 64-byte AArch64 Linux `Image` header (`ARM\x64`) and
pack an Android Boot Image v2 or v4 for U-Boot `booti` chainloading on slot B or RAM boot:

```powershell
python tools/boot-kit/pack_boot_img.py --payload <path/to/RK3562_EFI.fd> --out build/boot_b_uefi.img --header-version 2
python tools/boot-kit/pack_boot_img.py --inspect build/boot_b_uefi.img
```

Build a standalone FAT32 EFI System Partition + GPT image (no administrator privileges required):

```powershell
python tools/boot-kit/pack_fat32_esp.py --src <staged_esp_dir> --out-part build/esp.fat32 --out-gpt build/esp.gpt --size-mib 368
```

## 7. Facts Graph and NAGI-TKF v1-rc1 Export

Regenerate Markdown fact pages and verify or export the Merkle-verified NAGI-TKF v1-rc1 container
(`docs/facts/mali-wddm-facts.ntkf`):

```powershell
python tools/facts/gen_facts.py --write
python tools/facts/export_ntkf.py
```
