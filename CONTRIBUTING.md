<!-- Copyright (c) 2026 D-Ogi -->
<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Contributing

Read [CLAUDE.md](CLAUDE.md), [docs/01-evidence-rules.md](docs/01-evidence-rules.md), and
[docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md](docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md) first.
The short version: no hand-typed register offsets, no hardware claims without evidence, no GPL-2.0 code in `driver/`, and measurements before theories.
For additional Mali boards or SoCs, read [docs/adding-a-board.md](docs/adding-a-board.md).

## Pull request standards

Every pull request must meet these engineering gates before review:

- **Clean base and scope:** rebase onto current `main` with small, single-topic commits. Do not include unrelated edits, local build outputs, device serials, firmware blobs, or private paths.
- **Modular architecture:** place hardware logic in per-IP capability tables and keep board-specific code behind positive board identification (`driver/common/board/`). Do not bolt board-specific workarounds onto shared paths.
- **Verification before opening:** run `pwsh -NoProfile -File tools/quality/quick.ps1`, `python tools/quality/licence_tags.py`, and relevant host tests. List exact commands and observed results in the pull request description.
- **Hardware evidence:** back every hardware claim, register fix, or performance update with raw captures in `evidence/` and facts in `docs/facts/data/*.yaml`.
- **Review and integration:** maintainers may rewrite an accepted idea cleanly to fit the driver architecture. Human contributors receive credit in the commit history (`Suggested-by:` or co-author credit). Never add AI model names or AI co-author trailers.

## License of contributions

The project uses the PolyForm Noncommercial License 1.0.0 ([LICENSE.md](LICENSE.md)) with D-Ogi as licensor, and [LICENSE-EFI.md](LICENSE-EFI.md) for the EFI loader and RK3562 UEFI firmware.
By submitting a contribution, you confirm that you wrote it or have the right to submit it.
You grant D-Ogi a perpetual, worldwide, non-exclusive, royalty-free license to use, modify, distribute, and relicense
your contribution, under any license terms. This includes paid commercial licenses and the licenses of upstream projects
such as Mesa or TianoCore EDK II.
You keep the copyright in your contribution. Write in the pull request that you accept these terms.
The same grant applies to a contribution to a fork of this project, such as a Mesa or EDK II fork.

Declare any code copied from another project in the pull request and add its license to [THIRD-PARTY.md](THIRD-PARTY.md).
Code without a compatible open-source license cannot be accepted, however good it is.

## Derivative projects and attribution

This repository is licensed under the PolyForm Noncommercial License 1.0.0 ([LICENSE.md](LICENSE.md)) with required notices in [NOTICE](NOTICE) and [LICENSE-EFI.md](LICENSE-EFI.md).

- **License and notice requirement:** keep both `Required Notice` lines from [NOTICE](NOTICE) attached to every copy or derivative of this software, modified or not. Keep [LICENSE.md](LICENSE.md), [LICENSE-EFI.md](LICENSE-EFI.md), and [THIRD-PARTY.md](THIRD-PARTY.md) intact as well.
- **Origin and attribution:** state clearly in your README and release notes when a fork, port, or derivative builds on Magi (`mali-wddm`) or its patches, and state `Magi, changed by <name>`. Link to `https://github.com/D-Ogi/mali-wddm`.
- **No impersonation:** the name "Magi", logos, and mascot are not covered by the software license ([LICENSES/LicenseRef-Magi-Marks.txt](LICENSES/LicenseRef-Magi-Marks.txt)). Forks must use a different name ([SECURITY.md](SECURITY.md)). Do not strip Magi origin notices, hide provenance, or present modified builds as official D-Ogi releases.
