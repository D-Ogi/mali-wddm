# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import json
import struct
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_acpi_tables as bat


class AcpiTablesTests(unittest.TestCase):
    def setUp(self):
        self.root = bat.repo_root()
        self.rk3562 = json.loads(
            (self.root / "firmware/rk3562-edk2/AcpiTables/board_rk3562.json").read_text(encoding="utf-8")
        )
        self.rk3566 = json.loads(
            (self.root / "firmware/rk3562-edk2/AcpiTables/board_rk3566_template.json").read_text(encoding="utf-8")
        )

    def test_rk3562_checksums_and_sizes(self):
        fadt = bat.build_fadt(self.rk3562)
        madt = bat.build_madt(self.rk3562)
        gtdt = bat.build_gtdt(self.rk3562)
        spcr = bat.build_spcr(self.rk3562)
        pptt = bat.build_pptt(self.rk3562)

        for sig, tbl in [(b"FACP", fadt), (b"APIC", madt), (b"GTDT", gtdt), (b"SPCR", spcr), (b"PPTT", pptt)]:
            self.assertEqual(tbl[:4], sig)
            self.assertEqual(struct.unpack_from("<I", tbl, 4)[0], len(tbl))
            self.assertEqual(sum(tbl) & 0xFF, 0, f"bad checksum in {sig!r}")

        self.assertEqual(len(fadt), 276)
        self.assertEqual(len(gtdt), 104)
        self.assertEqual(len(spcr), 80)
        # MADT: 36 hdr + 8 local/flags + 4*82 GICC + 24 GICD = 396 bytes
        self.assertEqual(len(madt), 396)

    def test_rk3566_template_gicv3_includes_gicr(self):
        madt = bat.build_madt(self.rk3566)
        self.assertEqual(sum(madt) & 0xFF, 0)
        # 396 + 16-byte GICR = 412 bytes
        self.assertEqual(len(madt), 412)


if __name__ == "__main__":
    unittest.main()
