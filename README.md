# Magi (`mali-wddm`)

**Magi's ARM Graphics Infrastructure**, an open Windows 11 ARM64 WDDM driver and platform bring-up project for Arm Mali GPUs.

*Yes, the M is Magi again - sister project to [Nagi (`amdgpu-wddm`)](https://github.com/D-Ogi/amdgpu-wddm). "Nie od razu Kraków zbudowano" (Rome was not built in a day, and neither was Kraków).*

Magi targets Arm Mali GPUs on Windows 11 ARM64, starting with **Mali-G52 (Bifrost, JM)** on the **Rockchip RK3562** (DOOGEE U10 tablet, Unit A) and designed to scale across Bifrost/Valhall Job Manager GPUs (RK3566, RK3568, Amlogic) and later CSF GPUs (Mali-G610 / Panthor on RK3588).

Not affiliated with or endorsed by Arm, Rockchip, DOOGEE, or Microsoft.

## Project structure

| Path | Role |
|---|---|
| `driver/kmd/` | `magikmd.sys` + `magikmd.inf`, the Windows 11 ARM64 WDDM Display-Only KMD (Stage M3 UEFI GOP handoff + Stage M4 read-only Mali MMIO positive control, ARM LPAE page tables, and flavour-gated escapes) |
| `driver/contract/` | Versioned KMD/UMD private ABI (`UMDRIVERPRIVATE` caps blob, allocation, submission, and gated bring-up escapes) |
| `driver/shim/` | Minimal kernel abstraction layer for MIT-licensed hardware headers and state helpers |
| `driver/mali-import/` | MIT-licensed register definitions and descriptors (Mesa `panfrost` genxml and official Arm Mali specifications only - never GPL-2.0 Linux kernel code; see [ADR 0002](docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md)) |
| `driver/umd/` | User-mode DDI shells and Mesa `panfrost` / `panvk` WDDM winsys integration |
| `firmware/rk3562-edk2/` | TianoCore EDK II package (`Rk3562Pkg`), board-parameterized ACPI 6.5 tables (`board_rk3562.json`, `board_rk3566_template.json`, `Dsdt.asl`), `FdtDrmLogoGopDxe`, and `Rk3562AcpiDxe` |
| `tools/efi/magi-stage/` | Freestanding ARM64 PE32+ UEFI stage (`magi-stage.efi`) with QEMU AArch64 EDK II harness (`run_qemu.ps1`) |
| `tools/acpi/` | ACPI 6.5 binary table generator and ACPICA `iasl` round-trip verifier |
| `tools/boot-kit/` | AArch64 `Image` header wrapper and Android `boot_b` v2/v4 chainload packer (`pack_boot_img.py`) |
| `tools/toolchain/` | One-shot Microsoft ARM64 WDK/SDK NuGet installer (`setup_arm64_wdk.ps1`) |
| `tools/regcalc/` | Machine-checked Mali register catalog, lookup CLI, and C header generator (`driver/kmd/mali_regs.generated.h`) |
| `tools/facts/` | Machine-checked facts graph generator and validator (`docs/facts/data/*.yaml` -> `docs/facts.md`) |
| `tools/quality/` | Local quality gate runner (`quick.ps1`) and static ARM64 PE/HVCI/flavour verifier (`verify_kmd_pe.py`) |
| `docs/` | Architecture, hardware map, multi-board bring-up guide, ADRs, evidence rules, build guide, and generated facts pages |
| `experiments/` | Pre-registered hardware and firmware experiments (`E00`, `E01`, `E02`, ...) with falsifiable hypotheses |
| `evidence/` | Immutable raw captures from firmware dumps, Linux, QEMU EDK II, and Windows builds |

## Milestones

- **M0 (Scaffold and firmware recon - done):** Repository layout, clean-room license boundary, register catalog, facts graph, pure-C host tests (`mali_gpu_id`, `mali_lpae`, contract), and Unit A stock firmware analysis (`E00`).
- **M1 (Live unit recon - E01a done, E01b queued):** Live Unit A GPU (`Mali-G52r1 r1p0`, `0x74021000`), A/B slots (`_a` active, `boot_b` 64 MiB), Wi-Fi (`SKW6621S`) captured in `E01a`; privileged OTP/CurrentEL/`drm-logo` capture queued in `E01b`.
- **M2 (RK3562 EDK II + ACPI + UEFI stage - host & QEMU verified):** `Rk3562Pkg` EDK II package, board-driven ACPI 6.5 tables verified via ACPICA `iasl -d` (`M16`), `boot_b` chainload packer (`tools/boot-kit/`), and live QEMU AArch64 Cortex-A53 EDK II boot of `magi-stage.efi` (`E02`, `M17`). Real-device slot B boot awaits `E01b` and explicit flash sign-off.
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

Project code is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE.md). See [NOTICE](NOTICE) and [THIRD-PARTY.md](THIRD-PARTY.md) for required notices and third-party license terms.
