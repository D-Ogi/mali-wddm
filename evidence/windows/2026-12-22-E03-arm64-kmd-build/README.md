# Evidence E03: ARM64 Windows 11 WDDM KMD Cross-Build and PE/HVCI Verification

- Date: 2026-12-22
- Toolchain: LLVM 23.1.4 (`clang-cl --target=aarch64-pc-windows-msvc /W4 /WX`, `lld-link /MACHINE:ARM64`)
- WDK / SDK: Microsoft NuGet `Microsoft.Windows.WDK.ARM64`, `Microsoft.Windows.SDK.CPP.arm64`, `Microsoft.Windows.SDK.CPP` (`10.0.26100.6584`)
- Flavours built and verified:
  - `release`: `driver/kmd/build.ps1 -Flavour release`
  - `lab`: `driver/kmd/build.ps1 -Flavour lab`
- Raw verification log: [build-verify.txt](build-verify.txt)
- Repro commands:
  - `pwsh -NoProfile -File driver/kmd/build.ps1 -Flavour release`
  - `pwsh -NoProfile -File driver/kmd/build.ps1 -Flavour lab`
