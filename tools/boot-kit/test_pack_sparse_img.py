# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import hashlib
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pack_sparse_img as psi


class PackSparseImgTests(unittest.TestCase):
    def test_roundtrip_mixed_zero_and_data_blocks(self):
        blk = psi.BLOCK_SIZE
        raw = (
            b"\xAA" * blk
            + b"\x00" * (blk * 3)
            + bytes(range(256)) * (blk // 256) * 2
            + b"\x00" * blk
            + b"\x55" * blk
        )
        sparse = psi.pack_raw_to_sparse(raw, max_raw_bytes=blk)
        self.assertLess(len(sparse), len(raw))
        restored = psi.unpack_sparse_to_raw(sparse)
        self.assertEqual(hashlib.sha256(restored).hexdigest(), hashlib.sha256(raw).hexdigest())

    def test_rejects_unaligned_input(self):
        with self.assertRaises(ValueError):
            psi.pack_raw_to_sparse(b"\x01" * 100)


if __name__ == "__main__":
    unittest.main()
