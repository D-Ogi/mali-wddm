# Build and toolchain guide

## 1. Host unit tests and quality gates (available immediately)

Requirements on Windows x64:

- PowerShell 7 (`pwsh`)
- Python 3.10+ (standard library only)
- A host C11 compiler: `gcc` (MSYS2/MinGW) or MSVC `cl.exe` (VS 2022)

Run all host gates (facts graph validation, register catalog tests, generated header freshness, and
pure-C KMD/contract unit tests):

```powershell
pwsh -NoProfile -File tools/quality/quick.ps1
```

## 2. ARM64 Windows 11 WDDM KMD cross-build (M3+)

To compile `magikmd.sys` for Windows 11 ARM64 from a Windows x64 workstation, install the following
Visual Studio 2022 and WDK components:

1. **Visual Studio 2022 Installer -> Individual components:**
   - `MSVC v143 - VS 2022 C++ ARM64/ARM64EC build tools (Latest)`
   - `C++ Clang Compiler for Windows` (optional, for `clang-cl --target=aarch64-pc-windows-msvc`)
2. **Windows Driver Kit (WDK) 10.0.26100.0 (matching Windows 11 24H2/25H2 SDK):**
   - Ensure `C:\Program Files (x86)\Windows Kits\10\Lib\10.0.26100.0\km\arm64\` is installed.
   - Note: on the initial bring-up workstation (2026-12-22), `Hostx64\x64` and `Hostx64\x86` MSVC
     tools are present; adding the ARM64 component above enables `magikmd.sys` kernel builds.

## 3. RK3562 EDK II ARM64 firmware build (M2)

- Recommended build environment: Linux / WSL2 with `gcc-aarch64-linux-gnu`, `iasl` (ACPICA),
  `nasm`, `uuid-dev`, `python3`, and TianoCore EDK II + `edk2-platforms` pinned by commit.
- Heavy artifacts (Windows 11 ARM64 ISO, VHDX test images, stock firmware dumps) belong outside
  this repository on secondary storage (`F:\` or `E:\Android\doogee-u10`) to keep the NVMe build
  workspace lean.
