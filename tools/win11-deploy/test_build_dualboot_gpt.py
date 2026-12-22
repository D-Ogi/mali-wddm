#!/usr/bin/env python3
"""Unit tests for safe dual-boot GPT splitting (preserving all Android partitions [0..23])."""

import struct
import unittest
import uuid
import zlib

from build_dualboot_gpt import (
    MS_BASIC_DATA_GUID,
    SECTOR_SIZE,
    split_userdata_for_dualboot,
    verify_gpt_image,
)


def make_synthetic_u10_gpt() -> bytes:
    num_parts = 128
    entries = bytearray(num_parts * 128)

    def put_part(idx: int, name: str, flba: int, llba: int) -> None:
        ent = bytearray(128)
        ent[0:16] = uuid.uuid4().bytes_le
        ent[16:32] = uuid.uuid4().bytes_le
        struct.pack_into("<QQQ", ent, 32, flba, llba, 0)
        enc = name.encode("utf-16le")
        ent[56 : 56 + len(enc)] = enc
        entries[idx * 128 : (idx + 1) * 128] = ent

    put_part(0, "boot_a", 339968, 471039)
    put_part(1, "boot_b", 471040, 602111)
    put_part(2, "cache", 1388544, 2174975)
    put_part(3, "super", 2309120, 13777919)
    put_part(4, "userdata", 13777920, 244318143)

    pcrc = zlib.crc32(entries) & 0xFFFFFFFF
    hdr = bytearray(92)
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII",
        hdr,
        0,
        b"EFI PART",
        0x00010000,
        92,
        0,
        0,
        1,
        244318207,
        34,
        244318174,
        uuid.uuid4().bytes_le,
        2,
        128,
        128,
        pcrc,
    )
    struct.pack_into("<I", hdr, 16, zlib.crc32(hdr) & 0xFFFFFFFF)

    img = bytearray(34 * SECTOR_SIZE)
    img[SECTOR_SIZE : SECTOR_SIZE + 92] = hdr
    img[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + len(entries)] = entries
    return bytes(img)


class DualBootGptTest(unittest.TestCase):
    def test_split_preserves_android_and_creates_win11(self) -> None:
        orig = make_synthetic_u10_gpt()
        pri, bak, summ = split_userdata_for_dualboot(orig, android_userdata_gib=50)

        self.assertEqual(len(pri), 34 * SECTOR_SIZE)
        self.assertEqual(len(bak), 33 * SECTOR_SIZE)

        # Partitions [0..3] must be byte-for-byte identical
        self.assertEqual(
            pri[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + 4 * 128],
            orig[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + 4 * 128],
        )

        parsed = verify_gpt_image(pri)
        names = {p[1]: p for p in parsed["parts"]}
        self.assertIn("userdata", names)
        self.assertIn("win11", names)

        ud_flba, ud_llba = names["userdata"][2], names["userdata"][3]
        w_flba, w_llba = names["win11"][2], names["win11"][3]
        self.assertEqual(ud_flba, 13777920)
        self.assertEqual(ud_llba + 1, w_flba)
        self.assertEqual(w_flba % 2048, 0)
        self.assertEqual(w_llba, 244318143)
        self.assertEqual(names["win11"][5][:16], MS_BASIC_DATA_GUID)
        self.assertGreater(summ["win11_gib"], 59.0)


if __name__ == "__main__":
    unittest.main()
