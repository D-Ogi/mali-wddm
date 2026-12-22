# driver/

Windows 11 ARM64 WDDM driver stack for Magi (`mali-wddm`). See [docs/architecture.md](../docs/architecture.md)
and [ADR 0002](../docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md).

| Directory | Role |
|---|---|
| `kmd/` | `magikmd`, the WDDM kernel-mode miniport (pure-C hardware logic + host tests today; ARM64 WDK shell in M3+) |
| `contract/` | Versioned private ABI shared between `magikmd.sys` and user-mode drivers (`UMDRIVERPRIVATE`, escapes) |
| `shim/` | Minimal kernel abstraction helpers for MIT hardware definitions |
| `mali-import/` | MIT-licensed Mali architectural headers and descriptors (zero GPL-2.0 Linux kernel code) |
| `umd/` | User-mode DDI shells and Mesa `panfrost` / `panvk` WDDM winsys integration |

Rules from line one:
- Zero hand-typed register offsets (always use `driver/kmd/mali_regs.generated.h`).
- Zero GPL-2.0 Linux kernel source code in `driver/`.
- Unknown GPU IDs fail closed; unverified MMIO paths stay gated behind `MAGI_WDDM_LAB_FLAVOUR`.
