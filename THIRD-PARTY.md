# Third-party code and references

This repository tracks third-party provenance explicitly. Every upstream import keeps its own license and copyright notice.

## MIT / permissive sources in this repository

| Path | Upstream / Scope | License | Notes |
|---|---|---|---|
| `driver/mali-import/` | Clean-room Mali Bifrost job-chain / descriptor helpers structured for Mesa 3D (`src/panfrost/lib/genxml`) compatibility | MIT | Separate permissive boundary so Mesa-aligned helpers remain upstreamable |
| `driver/icd/pan_kmod_wddm2.{h,c}` | Mesa 3D `pan_kmod` Windows WDDM 2.0+ winsys adapter | MIT | Keeps MIT license to match upstream Mesa `src/panfrost/lib/kmod` |

## Fetched or built alongside, not stored in `driver/`

| What | Used by | License |
|---|---|---|
| Mesa 3D (`panfrost` / `panvk` user-mode Vulkan 1.3 ICD, built externally to `$env:MAGI_ROOT`) | `tools/win11-deploy/stage_driver_bundle.ps1` | MIT |
| TianoCore EDK II (`edk2`, `edk2-platforms`, fetched outside git into `$env:MAGI_ROOT`) | `firmware/rk3562-edk2/build_edk2.ps1`, `tools/efi/magi-stage/` | BSD-2-Clause-Patent |
| Microsoft Windows SDK / WDK 10.0.26100.0 ARM64 NuGet packages | `tools/toolchain/setup_arm64_wdk.ps1` | Microsoft WDK / Windows SDK License |
| LLVM / Clang (`clang-cl`), ACPICA (`iasl`), `wimlib` | Local build and verification scripts | Apache-2.0-with-LLVM-exception / Intel ACPI / GPL-3.0 (build tools only, never linked into deliverables) |

## Referenced, never copied

| What | Why not |
|---|---|
| Linux `drivers/gpu/drm/panfrost`, `drivers/gpu/drm/panthor`, Rockchip RK3562 SoC / DW-MSHC / I2C / GPIO drivers, SeekWave `skw_sdio` / `skw_wifi` / `skw_bt` | GPL-2.0, which our PolyForm Noncommercial 1.0.0 license cannot take into `driver/`. Used only as external runtime behavioral references when capturing black-box measurements on target hardware. No code, shader, or table is copied |
| Device firmware blobs (SeekWave `SWT6621S_*.bin`, Silead `gsl3673_*.fw`, Rockchip ATF/OP-TEE/U-Boot blobs) | Vendor redistributable/proprietary binaries. Never committed to git; extracted from the owner's own device into `$env:MAGI_ROOT` at staging time |
