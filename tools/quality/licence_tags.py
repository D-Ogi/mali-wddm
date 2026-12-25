#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Verify SPDX license tags, required NOTICE lines, and GPL-2.0 isolation."""

from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCAN_EXTS = (".c", ".h", ".py", ".ps1", ".inf", ".asl")
MIT_ALLOWED_PREFIXES = (
    "driver/mali-import/",
    "driver/icd/pan_kmod_wddm2.",
    "driver/icd/test/pan_kmod_wddm2_test.c",
)
BSD_ALLOWED_PREFIXES = (
    "firmware/rk3562-edk2/",
)
FORBIDDEN_IN_DRIVER = ("GPL-2.0", "GPL-3.0", "LGPL-", "AGPL-")
SPDX_RE = re.compile(r"SPDX-License-Identifier:\s*([A-Za-z0-9.+_-]+)")
REQUIRED_NOTICE_LINES = (
    "Required Notice: This product contains Magi (mali-wddm) by D-Ogi, https://github.com/D-Ogi/mali-wddm. Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, https://polyformproject.org/licenses/noncommercial/1.0.0",
    "Required Notice: Unofficial community project, not affiliated with or endorsed by Arm, Rockchip, DOOGEE, or Microsoft.",
)


def check_repo(root: pathlib.Path = ROOT) -> list[str]:
    errors: list[str] = []

    for req in ("LICENSE.md", "LICENSE-EFI.md", "NOTICE", "THIRD-PARTY.md", "CONTRIBUTING.md", "SECURITY.md", "LICENSES/PolyForm-Noncommercial-1.0.0.txt", "LICENSES/LicenseRef-Magi-EFI.txt", "LICENSES/LicenseRef-Magi-Marks.txt", "LICENSES/MIT.txt", "driver/mali-import/PROVENANCE", "driver/icd/PROVENANCE"):
        if not (root / req).is_file():
            errors.append(f"MISSING required governance file: {req}")

    notice_p = root / "NOTICE"
    if notice_p.is_file():
        ntxt = notice_p.read_text(encoding="utf-8", errors="replace")
        for line in REQUIRED_NOTICE_LINES:
            if line not in ntxt:
                errors.append(f"NOTICE missing required line prefix: {line}")

    for p in sorted(root.rglob("*")):
        if not p.is_file() or p.suffix.lower() not in SCAN_EXTS:
            continue
        rel = p.relative_to(root).as_posix()
        if rel.startswith(".git/") or rel.startswith("third_party/") or "/third_party/" in rel:
            continue
        head = p.read_text(encoding="utf-8", errors="replace")[:500]
        m = SPDX_RE.search(head)
        if not m:
            errors.append(f"{rel}: missing SPDX-License-Identifier in top 500 bytes")
            continue
        lic = m.group(1)
        if rel.startswith("driver/") and any(bad in lic for bad in FORBIDDEN_IN_DRIVER):
            errors.append(f"{rel}: forbidden copyleft license in driver/: {lic}")
        elif lic == "PolyForm-Noncommercial-1.0.0":
            continue
        elif lic == "MIT" and any(rel.startswith(pfx) for pfx in MIT_ALLOWED_PREFIXES):
            continue
        elif lic == "BSD-2-Clause-Patent" and any(rel.startswith(pfx) for pfx in BSD_ALLOWED_PREFIXES):
            continue
        else:
            errors.append(f"{rel}: unexpected SPDX license {lic!r} outside allowlist")

    return errors


def main() -> int:
    errs = check_repo(ROOT)
    if errs:
        for e in errs:
            print(f"FAIL: {e}", file=sys.stderr)
        print(f"licence_tags: {len(errs)} error(s)", file=sys.stderr)
        return 1
    print("OK: licence_tags passed (0 errors).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
