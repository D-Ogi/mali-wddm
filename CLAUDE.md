# Working rules for this repository

Magi (`mali-wddm`) is an open Windows 11 ARM64 WDDM driver and UEFI/ACPI bring-up project for Arm
Mali GPUs, starting on Rockchip RK3562 (DOOGEE U10, Mali-G52 Bifrost). It follows the same
evidence-driven engineering standard established by Nagi (`D-Ogi/amdgpu-wddm`).

Read [docs/01-evidence-rules.md](docs/01-evidence-rules.md), [docs/architecture.md](docs/architecture.md),
and [docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md](docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md)
before your first change.

## Hard rules

1. **No hand-typed register addresses.** Every Mali MMIO register offset in C code comes from
   `driver/kmd/mali_regs.generated.h` produced by `tools/regcalc/regcalc.py` from
   `tools/regcalc/mali_bifrost_regs.json`. Never hardcode a raw offset such as `0x0020` without its
   canonical register symbol.
2. **No register names from memory.** If `python tools/regcalc/regcalc.py lookup NAME` returns
   `NOT FOUND`, verify the register in primary Arm / MIT Mesa sources and add it to the catalog with
   provenance before writing code.
3. **Strict GPL-2.0 clean-room boundary.** Unlike Linux `amdgpu` (dual MIT/GPL-2.0), Linux
   `drivers/gpu/drm/panfrost` and `drivers/gpu/drm/panthor` are **GPL-2.0**. Never copy, translate,
   or import GPL-2.0 Linux kernel source code into `driver/`. Primary code and header sources are
   MIT-licensed Mesa (`src/panfrost/lib/genxml`, `src/panfrost/lib/kmod`), public Arm Mali /
   AArch64 LPAE specifications, and original code written for Magi. Linux running on the target unit
   is used strictly as an external black-box behavioral reference for measurements in `evidence/`.
4. **Facts live only in `docs/facts/data/*.yaml`.** Every hardware or firmware fact has a status
   (`HYPOTHESIS`, `MEASURED`, `CONFIRMED`, `REFUTED`) and links to raw data in `evidence/`.
   Regenerate `docs/facts.md` and `docs/facts/*.md` with `python tools/facts/gen_facts.py --write`.
   Never edit generated pages by hand. Resolve contradictions in place and record `supersedes` or
   `refutes` edges.
5. **Positive control first.** Before trusting any MMIO write or claiming a hardware limit, prove
   that the same access path reads a known value (such as `GPU_ID` on Mali-G52) and answer the full
   checklist in [docs/01-evidence-rules.md](docs/01-evidence-rules.md).
6. **`evidence/` is immutable.** Never edit raw dumps, logs, or captures. Record new runs as new
   files.
7. **Hardware safety for RK3562 / DOOGEE U10.**
   - Never write to OTP / eFuse registers (`0xff930000`). OTP inspection is strictly read-only.
   - Never touch BootROM, `MiniLoaderAll`, or slot A Android partitions (`uboot_a`, `boot_a`,
     `system_a`) during EDK II experiments without an explicit backup and written plan. Test EDK II
     chainload from RAM or slot B (`boot_b`) first.
   - Never modify PMIC RK817 (`0xff200000` addr `0x20`) charging voltages or thermal limits from
     experimental UEFI/Windows code; leave battery conditioning policy to verified configuration.
   - Never probe unknown MMIO registers by trial write.
8. **No secrets or vendor binaries in git.** Never commit stock firmware archives, Wi-Fi passwords,
   private keys, signing keystores, MAC addresses, or device serial numbers.
9. **No AI agent is named as author or co-author.** Commits and pull requests carry no
   `Co-Authored-By`, `Assisted-by`, or `Generated-by` trailer for a model. No document, evidence
   file, or note states that an agent wrote or recorded it.
10. **Simple design and staged bring-up.** Every unverified MMIO path stays behind a gate that
    defaults to off in release flavour (`MAGI_WDDM_LAB_FLAVOUR`). Unknown GPU IDs fail closed.
    Follow display-only KMDOD first, then full WDDM in stages.

## Style

- Write docs, code, comments, and commit messages in English.
- Use plain ASCII hyphens `-` in prose, never em dashes.
- Polish proverbs with diacritics and a short English gloss are welcome occasionally in READMEs and
  comments, never in `docs/facts/data/`, `evidence/`, or safety rules.
- Keep commits small, focused, and verified by `tools/quality/quick.ps1`.

## Commands

Run from the repository root in PowerShell 7:

```powershell
# All host quality gates (facts, regcalc, C unit tests)
pwsh -NoProfile -File tools/quality/quick.ps1

# Register catalog
python tools/regcalc/regcalc.py lookup GPU_ID L2_FEATURES MMU_FEATURES
python tools/regcalc/regcalc.py reverse 0x0000 0x0020 0x2400
python tools/regcalc/regcalc.py grep "JS0_"
python tools/regcalc/regcalc.py emit-header --check

# Facts graph
python tools/facts/gen_facts.py --write
python tools/facts/gen_facts.py --check
python tools/facts/gen_facts.py next-id
```
