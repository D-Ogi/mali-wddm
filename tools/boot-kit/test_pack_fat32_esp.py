#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Unit tests for tools/boot-kit/pack_fat32_esp.py."""

from __future__ import annotations

import pathlib
import struct
import tempfile
import unittest

import pack_fat32_esp as pfe


class PackFat32EspTests(unittest.TestCase):
    def test_fat32_and_gpt_roundtrip_structure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            src = root / "esp"
            (src / "EFI" / "Boot").mkdir(parents=True)
            (src / "EFI" / "Microsoft" / "Boot").mkdir(parents=True)
            (src / "EFI" / "Boot" / "bootaa64.efi").write_bytes(b"MZ" + b"\x90" * 4096)
            (src / "EFI" / "Microsoft" / "Boot" / "BCD").write_bytes(b"regf" + b"\x00" * 1020)
            (src / "long_filename_test_entry.txt").write_text("magi-rk3562", encoding="utf-8")

            part = root / "esp.fat32"
            gpt = root / "esp.gpt"
            res = pfe.build_fat32_esp(src, part, size_mib=36, label="MAGI_TEST", out_gpt=gpt)

            self.assertEqual(res["files"], 3)
            self.assertEqual(part.stat().st_size, 36 * 1024 * 1024)

            bpb = part.read_bytes()[:1024]
            self.assertEqual(bpb[510:512], b"\x55\xAA")
            self.assertEqual(bpb[82:90], b"FAT32   ")
            self.assertEqual(struct.unpack_from("<I", bpb, 44)[0], 2)
            # FSInfo signatures at sector 1
            self.assertEqual(struct.unpack_from("<I", bpb, 512)[0], 0x41615252)
            self.assertEqual(struct.unpack_from("<I", bpb, 512 + 484)[0], 0x61417272)

            # GPT protective MBR + EFI PART header
            graw = gpt.read_bytes()[:2048]
            self.assertEqual(graw[446 + 4], 0xEE)
            self.assertEqual(graw[510:512], b"\x55\xAA")
            self.assertEqual(graw[512:520], b"EFI PART")
            # EFI System Partition Type GUID at LBA 2
            self.assertEqual(graw[1024:1040], pfe.EFI_SYSTEM_PART_GUID.bytes_le)


if __name__ == "__main__":
    unittest.main()
