# Magi (`mali-wddm`)

**Magi's ARM Graphics Infrastructure**, an open Windows 11 ARM64 WDDM driver and platform bring-up project for Arm Mali GPUs.

*Yes, the M is Magi again - sister project to [Nagi (`amdgpu-wddm`)](https://github.com/D-Ogi/amdgpu-wddm). "Nie od razu Kraków zbudowano" (Rome was not built in a day, and neither was Kraków).*

Magi targets Arm Mali GPUs on Windows 11 ARM64, starting with **Mali-G52 (Bifrost, JM)** on the **Rockchip RK3562** (DOOGEE U10 tablet, Unit A) and designed to scale across Bifrost/Valhall Job Manager GPUs (RK3566, RK3568, Amlogic) and later CSF GPUs (Mali-G610 / Panthor on RK3588).

Not affiliated with or endorsed by Arm, Rockchip, DOOGEE, or Microsoft.

## Project structure

Workspace separation mirrors Nagi (`BC250_ROOT`): `$env:MAGI_ROOT` (e.g. `P:\Magi\`) holds toolchains, build outputs, and OS images outside the tracked Git repository (`P:\Magi\mali-wddm\`).

| Path | Role |
|---|---|
| `driver/common/board/` | Nagi ADR-0021 fail-closed board identity and operating envelope (`board_identity.{h,c}`) |
| `driver/kmd/` | `magikmd.sys` + `magikmd.inf`, ARM64 WDDM 2.0+ KMD (multi-adapter per-PDO registry `adapter_owner`, full 3-engine Bifrost JM + 4-level ARM LPAE MMU + Stage M5 hardware selftest + RK3562 VOP2 60 Hz flip + SCMI 800 MHz DVFS + KMDOD fallback) |
| `driver/contract/` | Versioned KMD/UMD private ABI (`UMDRIVERPRIVATE` caps blob, job submit, fence wait, VOP2 info, GPU selftest, and gated lab escapes) |
| `driver/shim/` | Minimal kernel abstraction layer for MIT-licensed hardware headers and state helpers |
| `driver/mali-import/` | MIT-licensed register definitions and Bifrost v7 job-chain builders (`mali_bifrost_jc.{h,c}` from Mesa `panfrost` genxml - never GPL-2.0 Linux kernel code; see [ADR 0002](docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md)) |
| `driver/umd/` | ARM64 WDDM D3D10/11 user-mode driver (`magiumd.dll`) |
| `driver/icd/` | ARM64 Vulkan 1.3 ICD (`magi_vk_icd.dll`) and Mesa PanVK/Panfrost WDDM2 kernel bridge (`pan_kmod_wddm2.{h,c}`) |
| `driver/platform/` | Non-GPU ARM64 SoC/tablet drivers cleanly separated from the WDDM GPU core ([ADR 0005](docs/adr/0005-multi-gpu-and-platform-layout.md)): `storage/rk3562emmc/`, `input/magitouch/`, `net/magiwifi/`, `bt/magibt/`, `dualboot/` (`MagiBootSwitch.exe`, `android_bcb`) |
| `firmware/rk3562-edk2/` | TianoCore EDK II package (`Rk3562Pkg`), board-parameterized ACPI 6.5 tables (`board_rk3562.json`, `board_rk3566_template.json`, `board_allwinner_a53_g31_template.json`, `Dsdt.asl`), `FdtDrmLogoGopDxe`, `Rk3562AcpiDxe`, `Rk3562DevicesDxe` (with live silicon probe + graphical Dual-Boot Picker), `MagiArmv8CompatDxe`, and `MagiChainBootApp` |
| `tools/gpu-diag/` | ARM64 live WDDM & Mali-G52 diagnostics CLI (`magi_gpu_diag.exe`) |
| `tools/win11-deploy/` | Offline Windows 11 24H2 Pro ARM64 (PL) `Unattend.xml`, `Inf2Cat` + SHA-256 test-signing bundler (`stage_driver_bundle.ps1`), dual-boot GPT splitter (`build_dualboot_gpt.py`), and on-device WinPE installer (`winpe_install_win11.cmd`) |
| `tools/efi/magi-stage/` | Freestanding ARM64 PE32+ UEFI stage (`magi-stage.efi`) with QEMU AArch64 EDK II harness (`run_qemu.ps1`) |
| `tools/acpi/` | ACPI 6.5 binary table generator and ACPICA `iasl` round-trip verifier |
| `tools/boot-kit/` | AArch64 `Image` header wrapper, Android `boot_b` v2/v4 chainload packer (`pack_boot_img.py`), FAT32 ESP packer (`pack_fat32_esp.py`), Android sparse packer (`pack_sparse_img.py`), and zero-photo USB-C `ramoops` runner (`run_u10_ram_test.ps1`) |
| `tools/toolchain/` | One-shot Microsoft ARM64 WDK/SDK NuGet installer (`setup_arm64_wdk.ps1`) |
| `tools/regcalc/` | Machine-checked Mali register catalog, lookup CLI, and C header generator (`driver/kmd/mali_regs.generated.h`) |
| `tools/facts/` | Machine-checked facts graph generator and validator (`docs/facts/data/*.yaml` -> `docs/facts.md`) |
| `tools/quality/` | Local quality gate runner (`quick.ps1`) and static ARM64 PE/HVCI/flavour verifier (`verify_kmd_pe.py`) |
| `docs/` | Architecture, hardware map, multi-board bring-up guide, ADRs, evidence rules, build guide, and generated facts pages |
| `experiments/` | Pre-registered hardware and firmware experiments (`E00`, `E01`, `E02`, ...) with falsifiable hypotheses |
| `evidence/` | Immutable raw captures from firmware dumps, Linux, QEMU EDK II, and Windows builds |

## Milestones

- **M0 (Scaffold and firmware recon - done):** Repository layout, clean-room license boundary, register catalog, facts graph, pure-C host tests (`mali_gpu_id`, `mali_lpae`, contract), and Unit A stock firmware analysis (`E00`).
- **M1 (Live unit recon - E01a and E01b-live confirmed):** Live Unit A GPU (`Mali-G52r1 r1p0`, `0x74021000`), A/B slots (`_a` active, `boot_b` 64 MiB), `CurrentEL=EL2`, `PSCI 1.1 (SMC)`, `CNTFRQ=24 MHz`, `drm-logo` `0xF9E00000` (BGRA8 `800x1280`), and DRAM map (`MEM0` + 10 MiB OP-TEE carveout + `MEM1`) verified live on DOOGEE U10 silicon (`E01a`, `E01b-live`, `M20`-`M23`).
- **M2 (RK3562 EDK II + ACPI + Live Windows 11 24H2 on DOOGEE U10 - CONFIRMED ON LIVE SILICON):** Full `Rk3562Pkg` EDK II v2.70 booted live on DOOGEE U10 silicon (`E04`, `M24`), enumerating all 28 internal 128 GB eMMC partitions (`BLK[0]..BLK[27]`) via RK3562 CRU `0xFF130148` + DWCMSHC DLL bypass + CPU PIO with zero-photo USB-C `ramoops`/`pstore` telemetry (`M26`). `MagiArmv8CompatDxe` (2608 B ARMv8.1-8.4 UEFI compatibility shim with automatic zero-overhead bypass on ARMv8.2+ SoCs) booted official Microsoft Windows 11 24H2 (`10.1.26100.9457`, staged with `magikmd.sys` and 6 RK3562 ACPI tables) to user-mode `winpeshl.exe` GUI in QEMU Cortex-A53 EL1/EL2 (`E05`, `M25`) and **live on physical DOOGEE U10 silicon** from internal eMMC `cache` while keeping Android untouched (`E06`, `M27`). All 27 facts are compiled into a verified NAGI-TKF v1-rc1 container (`docs/facts/mali-wddm-facts.ntkf`).
- **M3/M4 (ARM64 WDDM Display-Only KMD + read-only Mali positive control - compiled & PE/HVCI verified):** Native ARM64 `magikmd.sys` (`release` and `lab` flavours) + multi-board `magikmd.inf` (`ACPI\MALI0052`, `MALI0031`, `MALI0072`, `RK3562GPU`) compiled cleanly with `/W4 /WX` and verified by `verify_kmd_pe.py` (`E03`, `M18`).
- **M5 (Bifrost Job Manager submission):** JS0/JS1/JS2 command submission, monitored fences, preemption, and TDR recovery.
- **M6 (User-mode Vulkan / OpenGL / D3D):** Mesa `panfrost` / `panvk` WDDM winsys, Vulkan ICD, Zink, and DXVK / vkd3d-proton bring-up.

## Quick start

Run from the repository root in PowerShell 7:

```powershell
# Full quality gate suite (host tests, ACPI iasl, ARM64 KMD release+lab, ARM64 magi-stage.efi)
pwsh -NoProfile -File tools/quality/quick.ps1

# Include live QEMU AArch64 Cortex-A53 EDK II boot of magi-stage.efi
pwsh -NoProfile -File tools/quality/quick.ps1 -WithQemu
```

## Documentation

- [CLAUDE.md](CLAUDE.md) - Engineering rules, clean-room license boundary, and safety constraints
- [docs/01-evidence-rules.md](docs/01-evidence-rules.md) - Facts statuses, positive controls, and evidence rules
- [docs/architecture.md](docs/architecture.md) - Platform UEFI and Windows 11 ARM64 WDDM stack design
- [docs/hardware.md](docs/hardware.md) - Verified Unit A (DOOGEE U10 / RK3562) hardware inventory
- [docs/adding-a-board.md](docs/adding-a-board.md) - Porting guide for RK3566, RK3568, and sibling Mali tablets/SBCs
- [docs/facts.md](docs/facts.md) - Generated machine-checked facts index
- [docs/build.md](docs/build.md) - Host test, ARM64 WDK, ACPI, QEMU, and boot-kit build guide

## License

Project code is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE.md) with D-Ogi as licensor. See [NOTICE](NOTICE), [THIRD-PARTY.md](THIRD-PARTY.md), and [CONTRIBUTING.md](CONTRIBUTING.md) for required notices, attribution rules, and third-party license terms.

- **Permitted (including monetized):** personal use, research, videos, streams, reviews, and benchmarks.
- **Commercial license required:** selling devices or system images that include Magi, paid support, and commercial/business use. Commercial licensing contact: [https://github.com/D-Ogi](https://github.com/D-Ogi) (no private address is published).
- **Name and branding:** the name "Magi", logos, and mascot are not covered by the software license; modified distributions must state `changed by <name>` and preserve both `Required Notice` lines in [NOTICE](NOTICE).
