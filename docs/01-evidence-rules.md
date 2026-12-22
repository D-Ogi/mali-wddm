# Evidence rules

A claim about hardware, firmware, or driver behavior is worth exactly as much as the raw file in
`evidence/` that it cites.

## Where facts live

Facts live in `docs/facts/data/*.yaml`, one YAML file per area (`hardware`, `firmware`, `kmd`,
`display`, `icd`). `tools/facts/gen_facts.py` generates `docs/facts.md` and `docs/facts/<area>.md`
from those files. Never edit generated Markdown pages by hand.

## Statuses

| Status | Meaning |
|---|---|
| `HYPOTHESIS` | Believed from specs, firmware dumps, or prior art, not yet measured on live silicon |
| `MEASURED` | Observed once on our hardware or stock firmware artifact; raw evidence file linked |
| `CONFIRMED` | Measured and cross-checked by a positive control or an independent second method (for example Linux runtime and Windows KMD on the same unit) |
| `REFUTED` | Contradicted by a measurement; kept in the graph so it is not re-believed |

## Positive control first

A register read or boot measurement is trusted only after the same method returns an already known
value:

- Before trusting any Mali MMIO read or write under Windows: read `GPU_ID` (`0x0000`) and
  `SHADER_PRESENT_LO` (`0x0100`) and verify they match the Linux baseline captured on the same unit.
- Before claiming an OTP/eFuse block or power domain forbids access: check clock gate state,
  `pd_gpu` power-domain status, reset lines, and read a known non-zero ID register in the same block.

## Checklist before concluding "blocked / locked"

All six points must be answered in the experiment write-up with evidence:

1. Offset: register symbol exists in `tools/regcalc/mali_bifrost_regs.json` and matches primary Arm / MIT Mesa definitions.
2. Positive control: the same access method reads a known ID register in the same MMIO window.
3. Power and clocks: the block (`pd_gpu` on RK3562 `0xff258000`, CRU clocks, reset controller) is powered on and de-asserted.
4. Exception level and security state: `CurrentEL` (EL1 vs EL2) and ATF/OP-TEE firewall (TZC/SGRF) permit non-secure access.
5. Register semantics: verify whether the register is read-only, write-1-to-clear, or reserved.
6. Live unit reference: record what Android/Linux observes on the exact same unit.

## Experiments and evidence

- Write `experiments/Exx-short-name/README.md` before running hardware tests: hypothesis, exact
  procedure, expected outcomes, then result and updated fact IDs.
- Store unedited tool output under `evidence/<firmware|linux|windows>/YYYY-MM-DD-Exx-short-name/`.
- Scrub private data (serial numbers, MACs, Wi-Fi names/passwords) and document what was scrubbed.
- Never edit an evidence file after recording it; add a new file for follow-up runs.
