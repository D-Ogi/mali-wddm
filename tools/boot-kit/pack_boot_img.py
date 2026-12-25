#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Pack and inspect Android boot_b chainload images for stock U-Boot booti -> EDK II.

Stock DOOGEE U10 (RK3562) U-Boot supports `booti` and lacks `bootefi` (E00 fact M10), and the
device exposes an unused 64 MiB `boot_b` slot (E01a fact M15). This utility:
  1. Optionally prepends a 64-byte AArch64 Linux Image header ("ARM\\x64" at 0x38) to a raw
     UEFI FD / AArch64 payload so `booti` validates and branches into it.
  2. Packs a spec-compliant Android Boot Image v2 (with optional DTB) or v4 aligned to 4096-byte
     pages, enforcing the target partition size ceiling.
  3. Inspects any Android boot image and reports header fields and AArch64 Image magic status.
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

ANDROID_BOOT_MAGIC = b"ANDROID!"
ARM64_IMAGE_MAGIC = b"ARM\x64"
ARM64_HEADER_SIZE = 64
DEFAULT_PAGE_SIZE = 4096
DEFAULT_BOOT_B_MAX_BYTES = 64 * 1024 * 1024  # 64 MiB (DOOGEE U10 boot_b = 0x20000 sectors)

V2_HEADER_SIZE = 1660
V4_HEADER_SIZE = 1584


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def pad_to(data: bytes, alignment: int) -> bytes:
    rem = len(data) % alignment
    if rem == 0:
        return data
    return data + (b"\x00" * (alignment - rem))


def has_arm64_image_header(payload: bytes) -> bool:
    return len(payload) >= ARM64_HEADER_SIZE and payload[0x38:0x3C] == ARM64_IMAGE_MAGIC


def wrap_arm64_image_header(payload: bytes, text_offset: int = 0x80000) -> bytes:
    """Prepend a 64-byte AArch64 Linux Image header branching to +0x40 if not already present."""
    if has_arm64_image_header(payload):
        return payload

    total_image_size = align_up(ARM64_HEADER_SIZE + len(payload), DEFAULT_PAGE_SIZE)
    # 0x00: b #0x40 (0x14000010), 0x04: nop (0xD503201F)
    # flags = 0x0A -> little-endian (bit 0=0), 4 KB page size (bits 2:1=01), anywhere in RAM (bit 3=1)
    hdr = struct.pack(
        "<IIQQQQQQ4sI",
        0x14000010,
        0xD503201F,
        text_offset,
        total_image_size,
        0x0A,
        0,
        0,
        0,
        ARM64_IMAGE_MAGIC,
        0,
    )
    assert len(hdr) == ARM64_HEADER_SIZE
    return hdr + payload


def pack_rockchip_rsce(dtb_bytes: bytes, entry_name: str = "rk-kernel.dtb") -> bytes:
    """Build a minimal Rockchip RSCE resource image containing a single DTB entry (~156 KB)."""
    name_b = entry_name.encode("ascii")[:255].ljust(256, b"\x00")
    # Block 0 (512 B): RSCE header
    hdr = struct.pack("<4sHHBBBBI", b"RSCE", 0, 0, 1, 1, 1, 0, 1).ljust(512, b"\x00")
    # Block 1 (512 B): 1 ENTR descriptor pointing to block 2
    entry = struct.pack("<4s256sII", b"ENTR", name_b, 2, len(dtb_bytes)).ljust(512, b"\x00")
    # Block 2+: DTB payload padded to 512-byte sector boundary
    payload = pad_to(dtb_bytes, 512)
    return hdr + entry + payload


def pack_android_boot_v2(
    kernel: bytes,
    ramdisk: bytes = b"",
    second: bytes = b"",
    dtb: bytes = b"",
    cmdline: str = "magi.stage=edk2",
    board_name: str = "magi-rk3562-efi",
    page_size: int = DEFAULT_PAGE_SIZE,
    kernel_addr: int = 0x10080000,
    ramdisk_addr: int = 0x12000000,
    second_addr: int = 0x10F00000,
    tags_addr: int = 0x10000100,
    dtb_addr: int = 0x11F00000,
    os_version: int = 0x1C000197,
) -> bytes:
    """Build an Android Boot Image v2 (1660-byte header + page-aligned sections)."""
    name_b = board_name.encode("ascii")[:15].ljust(16, b"\x00")
    cmd_full = cmdline.encode("ascii")
    if len(cmd_full) > 511 + 1023:
        raise ValueError("cmdline exceeds Android boot v2 maximum length")
    cmd_main = cmd_full[:511].ljust(512, b"\x00")
    cmd_extra = cmd_full[511:511 + 1023].ljust(1024, b"\x00")

    # Android boot v0/v1/v2 id[32] carries a 20-byte SHA-1 digest (zero-padded to 32 bytes),
    # verified by Rockchip U-Boot ("ANDROID: sha1(...) + OK").
    sha = hashlib.sha1()
    for blob in (kernel, ramdisk, second, b"", dtb):
        sha.update(blob)
        sha.update(struct.pack("<I", len(blob)))
    boot_id = sha.digest().ljust(32, b"\x00")

    hdr = struct.pack(
        "<8sIIIIIIIIII16s512s32s1024sIQIIQ",
        ANDROID_BOOT_MAGIC,
        len(kernel),
        kernel_addr,
        len(ramdisk),
        ramdisk_addr,
        len(second),
        second_addr,
        tags_addr,
        page_size,
        2,  # header_version = 2
        os_version,
        name_b,
        cmd_main,
        boot_id,
        cmd_extra,
        0,  # recovery_dtbo_size
        0,  # recovery_dtbo_offset
        V2_HEADER_SIZE,
        len(dtb),
        dtb_addr,
    )
    assert len(hdr) == V2_HEADER_SIZE

    out = bytearray(pad_to(hdr, page_size))
    out.extend(pad_to(kernel, page_size))
    if ramdisk:
        out.extend(pad_to(ramdisk, page_size))
    if second:
        out.extend(pad_to(second, page_size))
    if dtb:
        out.extend(pad_to(dtb, page_size))
    return bytes(out)


def pack_android_boot_v4(
    kernel: bytes,
    ramdisk: bytes = b"",
    cmdline: str = "magi.stage=edk2",
) -> bytes:
    """Build an Android Boot Image v4 (1584-byte header + 4096-byte aligned kernel/ramdisk)."""
    cmd_b = cmdline.encode("ascii")
    if len(cmd_b) > 1535:
        raise ValueError("cmdline exceeds Android boot v4 maximum length")
    cmd_padded = cmd_b.ljust(1536, b"\x00")

    hdr = struct.pack(
        "<8sIIII16sI1536sI",
        ANDROID_BOOT_MAGIC,
        len(kernel),
        len(ramdisk),
        0,  # os_version
        V4_HEADER_SIZE,
        b"\x00" * 16,
        4,  # header_version = 4
        cmd_padded,
        0,  # signature_size
    )
    assert len(hdr) == V4_HEADER_SIZE

    out = bytearray(pad_to(hdr, DEFAULT_PAGE_SIZE))
    out.extend(pad_to(kernel, DEFAULT_PAGE_SIZE))
    if ramdisk:
        out.extend(pad_to(ramdisk, DEFAULT_PAGE_SIZE))
    return bytes(out)


def inspect_boot_image(data: bytes) -> dict:
    """Parse key metadata from an Android Boot Image v0-v4."""
    if len(data) < 48 or data[:8] != ANDROID_BOOT_MAGIC:
        raise ValueError("Not a valid ANDROID! boot image")

    # Header version sits at offset 40 for v0-v2 and offset 40 for v3-v4 as well.
    hdr_ver = struct.unpack_from("<I", data, 40)[0]
    if hdr_ver in (0, 1, 2):
        (
            kernel_size,
            kernel_addr,
            ramdisk_size,
            _ramdisk_addr,
            _second_size,
            _second_addr,
            _tags_addr,
            page_size,
            _hv,
            _os_ver,
        ) = struct.unpack_from("<IIIIIIIIII", data, 8)
        dtb_size = struct.unpack_from("<I", data, 1648)[0] if hdr_ver >= 2 and len(data) >= V2_HEADER_SIZE else 0
        kernel_off = page_size
    elif hdr_ver in (3, 4):
        kernel_size, ramdisk_size, _os_ver, _hdr_size = struct.unpack_from("<IIII", data, 8)
        page_size = DEFAULT_PAGE_SIZE
        kernel_addr = 0
        dtb_size = 0
        kernel_off = DEFAULT_PAGE_SIZE
    else:
        raise ValueError(f"Unsupported Android boot header_version={hdr_ver}")

    kernel_blob = data[kernel_off : kernel_off + kernel_size]
    return {
        "header_version": hdr_ver,
        "page_size": page_size,
        "kernel_size": kernel_size,
        "kernel_addr": kernel_addr,
        "ramdisk_size": ramdisk_size,
        "dtb_size": dtb_size,
        "arm64_image_magic": has_arm64_image_header(kernel_blob),
        "total_bytes": len(data),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Pack or inspect Android boot_b chainload images.")
    parser.add_argument("--inspect", help="Inspect an existing boot image and exit")
    parser.add_argument("--payload", help="Path to AArch64 FD/Image payload")
    parser.add_argument("--second", help="Optional second-stage image (e.g. Rockchip RSCE resource.img) for boot v2")
    parser.add_argument("--rsce-dtb", help="Wrap a DTB into a minimal Rockchip RSCE second-stage image for boot v2")
    parser.add_argument("--dtb", help="Optional DTB file for boot image v2")
    parser.add_argument("--ramdisk", help="Optional ramdisk file")
    parser.add_argument("--out", help="Output boot.img path")
    parser.add_argument("--header-version", type=int, choices=(2, 4), default=2)
    parser.add_argument("--cmdline", default="magi.stage=edk2")
    parser.add_argument("--board-name", default="magi-rk3562-efi")
    parser.add_argument("--kernel-addr", type=lambda s: int(s, 0), default=0x00400000)
    parser.add_argument("--dtb-addr", type=lambda s: int(s, 0), default=0x08300000)
    parser.add_argument("--os-version", type=lambda s: int(s, 0), default=0x1C000197)
    parser.add_argument("--no-arm64-wrap", action="store_true", help="Do not prepend AArch64 Image header")
    parser.add_argument("--max-bytes", type=int, default=DEFAULT_BOOT_B_MAX_BYTES)
    args = parser.parse_args(argv)

    if args.inspect:
        info = inspect_boot_image(Path(args.inspect).read_bytes())
        for k, v in info.items():
            print(f"{k}: {v}")
        return 0

    if not args.payload or not args.out:
        parser.error("--payload and --out are required unless --inspect is used")

    raw_payload = Path(args.payload).read_bytes()
    if len(raw_payload) == 0:
        print("ERROR: payload is empty", file=sys.stderr)
        return 1

    kernel = raw_payload if args.no_arm64_wrap else wrap_arm64_image_header(raw_payload)
    ramdisk = Path(args.ramdisk).read_bytes() if args.ramdisk else b""
    if args.rsce_dtb:
        second = pack_rockchip_rsce(Path(args.rsce_dtb).read_bytes())
    else:
        second = Path(args.second).read_bytes() if args.second else b""
    dtb = Path(args.dtb).read_bytes() if args.dtb else b""

    if args.header_version == 2:
        image = pack_android_boot_v2(
            kernel=kernel,
            ramdisk=ramdisk,
            second=second,
            dtb=dtb,
            cmdline=args.cmdline,
            board_name=args.board_name,
            kernel_addr=args.kernel_addr,
            dtb_addr=args.dtb_addr,
            os_version=args.os_version,
        )
    else:
        image = pack_android_boot_v4(kernel=kernel, ramdisk=ramdisk, cmdline=args.cmdline)

    if len(image) > args.max_bytes:
        print(
            f"ERROR: packed boot image ({len(image)} bytes) exceeds partition ceiling ({args.max_bytes} bytes)",
            file=sys.stderr,
        )
        return 1

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)
    info = inspect_boot_image(image)
    print(
        f"OK: wrote {out_path} ({info['total_bytes']} bytes, v{info['header_version']}, "
        f"kernel={info['kernel_size']} bytes, arm64_magic={info['arm64_image_magic']})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
