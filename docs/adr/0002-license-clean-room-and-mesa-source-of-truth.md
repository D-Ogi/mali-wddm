# ADR 0002 - Clean-room GPL-2.0 boundary and MIT Mesa source of truth

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

In Nagi (`amdgpu-wddm`), AMD's Linux kernel driver (`drivers/gpu/drm/amd/amdgpu`) is dual-licensed
MIT/GPL-2.0, which allows importing AMD hardware headers and IP init functions directly under MIT.

Arm Mali's mainline Linux kernel drivers (`drivers/gpu/drm/panfrost` and `drivers/gpu/drm/panthor`)
are licensed **GPL-2.0 only** (not dual-MIT). Importing or translating code from Linux `panfrost` or
`panthor` into a PolyForm Noncommercial Windows kernel-mode driver (`magikmd.sys`) would violate the
GPL-2.0 license.

Meanwhile, **Mesa 3D** (`src/panfrost/lib/genxml`, `src/panfrost/lib/kmod`, `src/panfrost/vulkan`,
`src/panfrost/compiler`) is **MIT-licensed**, and Arm's AArch64 LPAE page-table format and Mali
architecture concepts are publicly documented.

## Decision

1. **Zero GPL-2.0 kernel code in `driver/`:** Never copy, adapt, or line-by-line translate code from
   Linux `drivers/gpu/drm/panfrost` or `drivers/gpu/drm/panthor` into `driver/`.
2. **Permissive primary sources only:** Hardware descriptor layouts and user-mode stack code come
   from MIT-licensed Mesa (`src/panfrost/`) and official Arm architecture specifications. Kernel
   MMIO register definitions live in `tools/regcalc/mali_bifrost_regs.json` with documented
   architectural provenance and generate `driver/kmd/mali_regs.generated.h`.
3. **Black-box runtime reference:** Running stock Android/Linux on Unit A is used strictly as an
   external hardware reference (measuring `GPU_ID`, power-domain states, clocks, and rendered output
   into `evidence/`), never as a source-code copy pool.

## Consequences

- `magikmd.sys` and `driver/contract/` remain 100% license-clean under PolyForm Noncommercial 1.0.0
  with MIT-compatible third-party imports.
- Mali-G52 Bifrost hardware is compact enough (simple MMIO registers, standard ARM LPAE page tables,
  3 job slots, no GPU MCU firmware) that writing a clean original WDDM KMD from specs and MIT Mesa
  headers is simpler and cleaner than porting Linux DRM internals anyway.
