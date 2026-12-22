# Contributing

Thank you for contributing to Magi (`mali-wddm`).

## Requirements

1. Read [CLAUDE.md](CLAUDE.md), [docs/01-evidence-rules.md](docs/01-evidence-rules.md), and
   [docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md](docs/adr/0002-license-clean-room-and-mesa-source-of-truth.md).
2. Never submit GPL-2.0 code (including code copied from Linux `drivers/gpu/drm/panfrost` or
   `drivers/gpu/drm/panthor`) into `driver/`.
3. Keep all hardware claims backed by raw files in `evidence/` and recorded in `docs/facts/data/*.yaml`.
4. Run `pwsh -NoProfile -File tools/quality/quick.ps1` and ensure all checks pass before opening a pull request.
5. Preserve the `Required Notice:` lines in [NOTICE](NOTICE) on any derivative distribution.
6. Keep commits small, single-topic, and written in English without AI co-author trailers.
