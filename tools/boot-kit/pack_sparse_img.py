#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Pack a raw filesystem image (such as a FAT32 ESP) into an Android sparse image (.simg).

Android fastboot bootloaders with a 64 MiB max-download-size (including Rockchip U-Boot on
DOOGEE U10) accept Android sparse images natively and flash them across multiple chunks.
Zero-filled 4 KB blocks are emitted as CHUNK_TYPE_FILL(0) so target blocks are explicitly
zeroed while minimizing USB transfer size.
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path

SPARSE_HEADER_MAGIC = 0xED26FF3A
CHUNK_TYPE_RAW = 0xCAC1
CHUNK_TYPE_FILL = 0xCAC2
BLOCK_SIZE = 4096


def pack_raw_to_sparse(raw: bytes, *, block_size: int = BLOCK_SIZE, max_raw_bytes: int = 32 * 1024 * 1024) -> bytes:
    if block_size <= 0 or (len(raw) % block_size) != 0:
        raise ValueError(f"Raw image length ({len(raw)}) must be a multiple of block_size ({block_size})")
    if max_raw_bytes < block_size or (max_raw_bytes % block_size) != 0:
        raise ValueError("max_raw_bytes must be a positive multiple of block_size")

    total_blks = len(raw) // block_size
    max_raw_blks = max_raw_bytes // block_size
    zero_blk = b"\x00" * block_size

    chunks: list[tuple[int, int, bytes]] = []
    idx = 0
    while idx < total_blks:
        if raw[idx * block_size : (idx + 1) * block_size] == zero_blk:
            end = idx + 1
            while end < total_blks and raw[end * block_size : (end + 1) * block_size] == zero_blk:
                end += 1
            chunks.append((CHUNK_TYPE_FILL, end - idx, struct.pack("<I", 0)))
            idx = end
        else:
            end = idx + 1
            while (
                end < total_blks
                and (end - idx) < max_raw_blks
                and raw[end * block_size : (end + 1) * block_size] != zero_blk
            ):
                end += 1
            chunks.append((CHUNK_TYPE_RAW, end - idx, raw[idx * block_size : end * block_size]))
            idx = end

    out = bytearray(
        struct.pack(
            "<IHHHHIIII",
            SPARSE_HEADER_MAGIC,
            1,
            0,
            28,
            12,
            block_size,
            total_blks,
            len(chunks),
            0,
        )
    )
    for ctype, cblks, payload in chunks:
        out.extend(struct.pack("<HHII", ctype, 0, cblks, 12 + len(payload)))
        out.extend(payload)
    return bytes(out)


def unpack_sparse_to_raw(sparse: bytes) -> bytes:
    magic, maj, minv, fhdr_sz, chdr_sz, blk_sz, total_blks, total_chunks, _ = struct.unpack_from(
        "<IHHHHIIII", sparse, 0
    )
    if magic != SPARSE_HEADER_MAGIC or maj != 1 or minv != 0 or fhdr_sz != 28 or chdr_sz != 12:
        raise ValueError("Invalid Android sparse header")

    off = fhdr_sz
    out = bytearray()
    for _ in range(total_chunks):
        ctype, _res, cblks, tsz = struct.unpack_from("<HHII", sparse, off)
        off += chdr_sz
        plen = tsz - chdr_sz
        if ctype == CHUNK_TYPE_RAW:
            if plen != cblks * blk_sz:
                raise ValueError("RAW chunk length mismatch")
            out.extend(sparse[off : off + plen])
        elif ctype == CHUNK_TYPE_FILL:
            if plen != 4:
                raise ValueError("FILL chunk payload must be 4 bytes")
            word = sparse[off : off + 4]
            out.extend(word * ((cblks * blk_sz) // 4))
        else:
            raise ValueError(f"Unsupported sparse chunk type {ctype:#x}")
        off += plen

    if off != len(sparse) or len(out) != total_blks * blk_sz:
        raise ValueError("Sparse image length mismatch")
    return bytes(out)


def main() -> int:
    parser = argparse.ArgumentParser(description="Convert a raw FAT32/ESP image to Android sparse (.simg).")
    parser.add_argument("--in", dest="src", required=True, type=Path, help="Input raw image path")
    parser.add_argument("--out", dest="dst", required=True, type=Path, help="Output Android sparse image path")
    parser.add_argument("--max-chunk-mib", type=int, default=32, help="Max RAW chunk size in MiB (default: 32)")
    args = parser.parse_args()

    raw = args.src.read_bytes()
    sparse = pack_raw_to_sparse(raw, max_raw_bytes=args.max_chunk_mib * 1024 * 1024)
    args.dst.parent.mkdir(parents=True, exist_ok=True)
    args.dst.write_bytes(sparse)
    print(f"OK: {args.src} ({len(raw)} B) -> {args.dst} ({len(sparse)} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
