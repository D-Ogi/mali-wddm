# driver/kmd/

`magikmd` - Windows 11 ARM64 WDDM kernel-mode miniport for Arm Mali GPUs.

## Current contents (M0)

- `mali_regs.generated.h` - generated from `tools/regcalc/mali_bifrost_regs.json` (never edit by hand)
- `mali_gpu_id.{h,c}` - Mali `GPU_ID` decoder and fail-closed product identification
- `mali_lpae.{h,c}` - AArch64 4-level 4 KB LPAE GPU page-table descriptor encoder/decoder
- `mali_profile.{h,c}` - Per-architecture Mali capability profiles (Bifrost JM, Valhall JM, CSF stub)
- `test/` - Host-executable C11 unit tests run by `tools/quality/quick.ps1`

## Staged WDK bring-up

- **M3:** Display-only KMDOD (`DxgkDdiStartDevice`, `DxgkDdiPresentDisplayOnly`, UEFI GOP handoff)
- **M4:** Gated MMIO positive control (`GPU_ID`), interrupt wiring, and live LPAE paging
- **M5:** Job Manager slot submission (`JS0`/`JS1`/`JS2`), monitored fences, and TDR recovery
