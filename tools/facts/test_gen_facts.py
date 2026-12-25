# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_facts


class GenFactsTests(unittest.TestCase):
    def test_repo_facts_validate_cleanly(self):
        root = gen_facts.repo_root()
        areas = gen_facts.load_all(root)
        self.assertGreaterEqual(len(areas), 5)
        self.assertEqual(gen_facts.validate(root, areas), [])

    def test_next_id_increments_past_m11(self):
        root = gen_facts.repo_root()
        areas = gen_facts.load_all(root)
        nid = gen_facts.next_id(areas, "M")
        self.assertTrue(nid.startswith("M"))
        self.assertGreaterEqual(int(nid[1:]), 12)


if __name__ == "__main__":
    unittest.main()
