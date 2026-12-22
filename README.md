# Magi (`mali-wddm`)

**Magi's ARM Graphics Infrastructure**, an open Windows 11 ARM64 WDDM driver and platform bring-up project for Arm Mali GPUs.

*Yes, the M is Magi again - sister project to [Nagi (`amdgpu-wddm`)](https://github.com/D-Ogi/amdgpu-wddm). "Nie od razu Kraków zbudowano" (Rome was not built in a day, and neither was Kraków).*

Magi targets Arm Mali GPUs on Windows 11 ARM64, starting with **Mali-G52 (Bifrost, JM)** on the **Rockchip RK3562** (DOOGEE U10 tablet, Unit A) and designed to scale across Bifrost/Valhall Job Manager GPUs (RK3566, RK3568, Amlogic) and later CSF GPUs (Mali-G610 / Panthor on RK3588).

Not affiliated with or endorsed by Arm, Rockchip, DOOGEE, or Microsoft.

## Project structure

| Path | Role |
|---|---|
| `driver/kmd/` | `magikmd`, the Windows 11 ARM64 WDDM kernel-mode miniport (display-only KMDOD first, then full WDDM with ARM LPAE GPU page tables and Bifrost job slots) |
| `driver/contract/` | Versioned KMD/UMD private ABI (`UMDRIVERPRIVATE` caps blob, allocation, submission, and gated bring-up escapes) |
| `driver/shim/` | Minimal kernel abstraction layer for MIT-licensed hardware headers and state helpers |
| `driver/mali-import/` | MIT-licensed register definitions and descriptors (Mesa `panfrost` genxml and official Arm Mali specifications only - never GPL-2.0 Linux kernel code; see [ADR 0002](docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md)) |
| `driver/umd/` | User-mode DDI shells and Mesa `panfrost` / `panvk` WDDM winsys integration |
| `firmware/rk3562-edk2/` | EDK II ARM64 chainload payload (`boot_b` dual-boot) + RAM-only ACPI tables + U-Boot `drm-logo` GOP handoff |
| `tools/efi/` | Nagi-style EFI stage modules for ARM64 ACPI patching and boot verification |
| `tools/regcalc/` | Machine-checked Mali register catalog, lookup CLI, and C header generator (`driver/kmd/mali_regs.generated.h`) |
| `tools/facts/` | Machine-checked facts graph generator and validator (`docs/facts/data/*.yaml` -> `docs/facts.md`) |
| `tools/quality/` | Local host unit test and quality gate runner (`tools/quality/quick.ps1`) |
| `docs/` | Architecture, hardware map, ADRs, evidence rules, build guide, and generated facts pages |
| `experiments/` | Pre-registered hardware experiments (`E00`, `E01`, ...) with falsifiable hypotheses |
| `evidence/` | Immutable raw captures from firmware dumps, Linux, and Windows on real hardware |

## Milestones

- **M0 (Scaffold and firmware recon):** Repository layout, clean-room license boundary, register catalog, facts graph, pure-C host tests (`mali_gpu_id`, `mali_lpae`, contract), and Unit A stock firmware analysis (`E00`).
- **M1 (Live unit verification):** Read-only `rockchip-otp`, `CurrentEL`, PSCI, and `drm-logo` framebuffer capture on live Unit A (`E01`).
- **M2 (RK3562 EDK II + ACPI bring-up):** Chainloaded ARM64 EDK II on slot B (`boot_b`), `drm-logo` GOP display, minimal ACPI (`MADT` GIC-400, `GTDT`, `FADT` PSCI, `DSDT` `snps,dwc3` xHCI + `dwcmshc` SDHCI), booting Windows 11 ARM64 WinPE without touching BootROM or slot A Android.
- **M3 (Display-only WDDM miniport):** `magikmd.sys` KMDOD handing over the UEFI GOP framebuffer cleanly to Windows DWM (mirroring Nagi ADR 0006).
- **M4 (Mali-G52 MMIO positive control and LPAE MMU):** Gated read-only `GPU_ID` / feature register probe, power domain verification, interrupt hookup, and ARM 64-bit LPAE page-table mapping.
- **M5 (Bifrost Job Manager submission):** JS0/JS1/JS2 command submission, monitored fences, preemption, and TDR recovery.
- **M6 (User-mode Vulkan / OpenGL / D3D):** Mesa `panfrost` / `panvk` WDDM winsys, Vulkan ICD, Zink, and DXVK / vkd3d-proton bring-up.

## Quick start (host checks)

Run from the repository root in PowerShell 7:

```powershell
pwsh -NoProfile -File tools/quality/quick.ps1
python tools/regcalc/regcalc.py lookup GPU_ID L2_FEATURES MMU_FEATURES
python tools/facts/gen_facts.py --check
```

## Documentation

- [CLAUDE.md](CLAUDE.md) - Engineering rules, clean-room license boundary, and safety constraints
- [docs/01-evidence-rules.md](docs/01-evidence-rules.md) - Facts statuses, positive controls, and evidence rules
- [docs/architecture.md](docs/architecture.md) - Platform UEFI and Windows 11 ARM64 WDDM stack design
- [docs/hardware.md](docs/hardware.md) - Verified Unit A (DOOGEE U10 / RK3562) hardware inventory
- [docs/facts.md](docs/facts.md) - Generated machine-checked facts index
- [docs/build.md](docs/build.md) - Host test, ARM64 WDK, and EDK II toolchain setup

## License

Project code is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE.md). See [NOTICE](NOTICE) and [THIRD-PARTY.md](THIRD-PARTY.md) for required notices and third-party license terms.
