# ADR 0004 - Display-only KMDOD before full WDDM

- **Status:** Accepted
- **Date:** 2026-12-22

## Context

Bringing up a full Windows 11 WDDM driver (VidMm, VidSch, ARM LPAE GPU page tables, Bifrost job
submission, preemption, TDR, and Mesa user-mode ICD) in one step makes early failures hard to
isolate between ACPI/UEFI, Windows PnP, display handoff, and GPU MMIO.

Nagi solved this cleanly through ADR 0006 (display-only miniport first) and ADR 0008 (full WDDM
behind a feature gate in stages).

## Decision

Adopt the same staged KMD bring-up for `magikmd.sys`:

1. **Stage M3 (Display-Only KMDOD):** Bind to the ACPI display/GOP handoff resource, preserve the
   inherited `800x1280` (or rotated `1280x800`) GOP framebuffer, implement `DxgkDdiStartDevice`,
   `DxgkDdiQueryChildRelations`, and `DxgkDdiPresentDisplayOnly`, and boot cleanly to the Windows 11
   ARM64 desktop.
2. **Stage M4 (Gated Mali MMIO probe + LPAE MMU):** Behind `MAGI_WDDM_LAB_FLAVOUR` / registry gate,
   map `/gpu@ff320000`, verify `GPU_ID` positive control, validate power domain and interrupts, and
   exercise ARM 64-bit LPAE page-table construction.
3. **Stage M5+ (Full WDDM + Job Manager + Mesa UMD):** Promote full WDDM DDI table once LPAE paging
   and JS0/JS1/JS2 submission pass stability and TDR tests.

## Consequences

- Each stage has an unambiguous pass/fail criterion and a safe fallback to display-only mode.
- Pure-C logic (`mali_gpu_id`, `mali_lpae`, `mali_profile`, `magi_caps`) can be host-tested long
  before ARM64 WDK kernel debugging starts.
