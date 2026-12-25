#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Unit tests for tools/boot-kit/pack_boot_img.py."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from pack_boot_img import (
    ANDROID_BOOT_MAGIC,
    ARM64_HEADER_SIZE,
    ARM64_IMAGE_MAGIC,
    DEFAULT_PAGE_SIZE,
    has_arm64_image_header,
    inspect_boot_image,
    main,
    pack_android_boot_v2,
    pack_android_boot_v4,
    pack_rockchip_rsce,
    wrap_arm64_image_header,
)


class PackBootImgTest(unittest.TestCase):
    def test_wrap_arm64_header_and_idempotence(self) -> None:
        raw = b"\x1f\x20\x03\xd5" * 16  # 64 bytes of AArch64 NOPs
        wrapped = wrap_arm64_image_header(raw)
        self.assertEqual(len(wrapped), ARM64_HEADER_SIZE + len(raw))
        self.assertTrue(has_arm64_image_header(wrapped))
        self.assertEqual(wrapped[0x38:0x3C], ARM64_IMAGE_MAGIC)
        self.assertEqual(wrapped[ARM64_HEADER_SIZE:], raw)

        # Wrapping an already-wrapped image must be a no-op.
        wrapped_twice = wrap_arm64_image_header(wrapped)
        self.assertEqual(wrapped_twice, wrapped)

    def test_pack_and_inspect_v2_with_dtb(self) -> None:
        kernel = wrap_arm64_image_header(b"UEFI_FD_PAYLOAD" * 64)
        fake_dtb = b"\xd0\x0d\xfe\xed" + b"\x00" * 124
        img = pack_android_boot_v2(kernel=kernel, dtb=fake_dtb)
        self.assertEqual(img[:8], ANDROID_BOOT_MAGIC)
        self.assertEqual(len(img) % DEFAULT_PAGE_SIZE, 0)

        info = inspect_boot_image(img)
        self.assertEqual(info["header_version"], 2)
        self.assertEqual(info["kernel_size"], len(kernel))
        self.assertEqual(info["dtb_size"], len(fake_dtb))
        self.assertTrue(info["arm64_image_magic"])

    def test_pack_and_inspect_v4(self) -> None:
        kernel = wrap_arm64_image_header(b"UEFI_FD_V4" * 32)
        img = pack_android_boot_v4(kernel=kernel)
        self.assertEqual(img[:8], ANDROID_BOOT_MAGIC)
        self.assertEqual(len(img) % DEFAULT_PAGE_SIZE, 0)

        info = inspect_boot_image(img)
        self.assertEqual(info["header_version"], 4)
        self.assertEqual(info["kernel_size"], len(kernel))
        self.assertTrue(info["arm64_image_magic"])

    def test_rockchip_rsce_and_sha1_boot_id(self) -> None:
        fake_dtb = b"\xd0\x0d\xfe\xed" + b"\x11" * 252
        rsce = pack_rockchip_rsce(fake_dtb)
        self.assertEqual(rsce[:4], b"RSCE")
        self.assertEqual(rsce[512:516], b"ENTR")
        self.assertEqual(rsce[1024 : 1024 + len(fake_dtb)], fake_dtb)

        kernel = wrap_arm64_image_header(b"UEFI_FD_RSCE" * 32)
        img = pack_android_boot_v2(kernel=kernel, second=rsce)
        # SHA-1 occupies first 20 bytes of id[32] at header offset 0x240; trailing 12 bytes are zero.
        boot_id = img[0x240 : 0x260]
        self.assertNotEqual(boot_id[:20], b"\x00" * 20)
        self.assertEqual(boot_id[20:32], b"\x00" * 12)

    def test_cli_rejects_oversized_payload(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            payload = Path(td) / "big.fd"
            out = Path(td) / "boot_b.img"
            payload.write_bytes(b"\x00" * 8192)
            rc = main(["--payload", str(payload), "--out", str(out), "--max-bytes", "4096"])
            self.assertNotEqual(rc, 0)
            self.assertFalse(out.exists())


if __name__ == "__main__":
    unittest.main()
