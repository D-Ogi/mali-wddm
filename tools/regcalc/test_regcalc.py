# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import regcalc


class RegCalcTests(unittest.TestCase):
    def test_unique_names_and_aligned_offsets(self):
        cat = regcalc.load_catalog()
        names = set()
        offsets = set()
        for r in cat["registers"]:
            off = int(r["offset"], 16)
            self.assertEqual(off % 4, 0, f"Unaligned register {r['name']}: {r['offset']}")
            self.assertNotIn(r["name"], names)
            self.assertNotIn(off, offsets)
            names.add(r["name"])
            offsets.add(off)

    def test_core_bifrost_offsets(self):
        cat = regcalc.load_catalog()
        by_name = {r["name"]: int(r["offset"], 16) for r in cat["registers"]}
        self.assertEqual(by_name["GPU_ID"], 0x0000)
        self.assertEqual(by_name["GPU_IRQ_RAWSTAT"], 0x0020)
        self.assertEqual(by_name["SHADER_PRESENT_LO"], 0x0100)
        self.assertEqual(by_name["JOB_IRQ_RAWSTAT"], 0x1000)
        self.assertEqual(by_name["JS0_HEAD_LO"], 0x1800)
        self.assertEqual(by_name["MMU_IRQ_RAWSTAT"], 0x2000)
        self.assertEqual(by_name["AS0_TRANSTAB_LO"], 0x2400)


if __name__ == "__main__":
    unittest.main()
