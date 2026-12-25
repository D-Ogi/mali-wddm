#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Streaming FAT32-to-Android-sparse (.simg) packer for large (> 4 GiB) Windows 11 staging partitions.

Creates a standards-compliant FAT32 filesystem (32 KiB clusters, VFAT LFN + 8.3 entries,
FSInfo, backup boot sector, dual FATs) directly into an Android sparse image (.simg)
without holding file payloads in RAM or writing a multi-gigabyte intermediate raw image.
"""

from __future__ import annotations

import argparse
import math
import pathlib
import struct
import sys

# Reuse proven LFN/8.3 helpers from tools/boot-kit/pack_fat32_esp.py
_BOOT_KIT_DIR = pathlib.Path(__file__).resolve().parent.parent / "boot-kit"
if str(_BOOT_KIT_DIR) not in sys.path:
    sys.path.insert(0, str(_BOOT_KIT_DIR))

from pack_fat32_esp import (  # type: ignore[import-not-found]
    EOC_MARK,
    NUM_FATS,
    RESERVED_SECTORS,
    SECTOR_SIZE,
    _encode_lfn_entries,
    _encode_sfn_entry,
    _make_short_name,
)
from pack_sparse_img import (  # type: ignore[import-not-found]
    BLOCK_SIZE,
    CHUNK_TYPE_FILL,
    CHUNK_TYPE_RAW,
    SPARSE_HEADER_MAGIC,
)

SPC_32K = 64  # 64 * 512 = 32 KiB clusters
CLUSTER_BYTES = SPC_32K * SECTOR_SIZE


class _SparseStreamWriter:
    """Streams sequential 4 KiB blocks into an Android sparse image (.simg)."""

    def __init__(self, out_path: pathlib.Path, total_bytes: int, max_raw_bytes: int = 32 * 1024 * 1024) -> None:
        if total_bytes % BLOCK_SIZE != 0:
            raise ValueError(f"total_bytes ({total_bytes}) must be multiple of {BLOCK_SIZE}")
        self.out_path = out_path
        self.total_blocks = total_bytes // BLOCK_SIZE
        self.max_raw_blocks = max_raw_bytes // BLOCK_SIZE
        self.written_blocks = 0
        self.chunk_count = 0
        self._buf = bytearray()
        self._zero_run = 0
        self._f = out_path.open("wb")
        self._closed = False
        # Placeholder 28-byte sparse header (patched on close)
        self._f.write(b"\x00" * 28)

    def abort(self) -> None:
        if not self._closed:
            self._closed = True
            try:
                self._f.close()
            finally:
                try:
                    self.out_path.unlink(missing_ok=True)
                except OSError:
                    pass

    def _flush_raw(self) -> None:
        if not self._buf:
            return
        blks = len(self._buf) // BLOCK_SIZE
        self._f.write(struct.pack("<HHII", CHUNK_TYPE_RAW, 0, blks, 12 + len(self._buf)))
        self._f.write(self._buf)
        self.chunk_count += 1
        self._buf.clear()

    def _flush_zero(self) -> None:
        if self._zero_run == 0:
            return
        self._f.write(struct.pack("<HHII", CHUNK_TYPE_FILL, 0, self._zero_run, 16))
        self._f.write(struct.pack("<I", 0))
        self.chunk_count += 1
        self._zero_run = 0

    def write_aligned(self, data: bytes | memoryview) -> None:
        n = len(data)
        if n % BLOCK_SIZE != 0:
            raise ValueError(f"write_aligned length {n} not multiple of {BLOCK_SIZE}")
        mv = memoryview(data)
        zero_blk = b"\x00" * BLOCK_SIZE
        for off in range(0, n, BLOCK_SIZE):
            blk = mv[off : off + BLOCK_SIZE]
            if blk == zero_blk:
                if self._buf:
                    self._flush_raw()
                self._zero_run += 1
            else:
                if self._zero_run:
                    self._flush_zero()
                self._buf.extend(blk)
                if len(self._buf) // BLOCK_SIZE >= self.max_raw_blocks:
                    self._flush_raw()
            self.written_blocks += 1

    def write_zeros(self, byte_count: int) -> None:
        if byte_count == 0:
            return
        if byte_count % BLOCK_SIZE != 0:
            raise ValueError(f"write_zeros length {byte_count} not multiple of {BLOCK_SIZE}")
        if self._buf:
            self._flush_raw()
        blks = byte_count // BLOCK_SIZE
        self._zero_run += blks
        self.written_blocks += blks

    def close(self) -> dict:
        if self.written_blocks < self.total_blocks:
            self.write_zeros((self.total_blocks - self.written_blocks) * BLOCK_SIZE)
        if self.written_blocks != self.total_blocks:
            raise RuntimeError(f"Block count mismatch: wrote {self.written_blocks}, expected {self.total_blocks}")
        self._flush_raw()
        self._flush_zero()
        file_size = self._f.tell()
        self._f.seek(0)
        self._f.write(
            struct.pack(
                "<IHHHHIIII",
                SPARSE_HEADER_MAGIC,
                1,
                0,
                28,
                12,
                BLOCK_SIZE,
                self.total_blocks,
                self.chunk_count,
                0,
            )
        )
        self._f.close()
        self._closed = True
        return {"total_blocks": self.total_blocks, "chunks": self.chunk_count, "simg_bytes": file_size}


def build_streaming_fat32_simg(
    root_entries: list[tuple[str, pathlib.Path]],
    out_simg: pathlib.Path,
    size_mib: int,
    volume_label: str = "MAGI_SRC",
) -> dict:
    """Pack named host directories/files under root into a FAT32 Android sparse image."""
    total_bytes = size_mib * 1024 * 1024
    total_sectors = total_bytes // SECTOR_SIZE
    spc = SPC_32K
    cluster_size = spc * SECTOR_SIZE

    est_clusters = (total_sectors - RESERVED_SECTORS) // spc + 2
    fat_sectors = math.ceil((est_clusters * 4) / SECTOR_SIZE)
    for _ in range(4):
        data_sectors = total_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors
        n_clusters = data_sectors // spc
        fat_sectors = math.ceil(((n_clusters + 2) * 4) / SECTOR_SIZE)
    # Round fat_sectors up to a multiple of 8 sectors (4 KiB) so data area starts on a 4 KiB boundary
    fat_sectors = ((fat_sectors + 7) // 8) * 8
    data_start_sector = RESERVED_SECTORS + NUM_FATS * fat_sectors
    num_clusters = (total_sectors - data_start_sector) // spc
    if num_clusters < 65525:
        raise ValueError(f"FAT32 requires >= 65525 clusters (got {num_clusters}; increase size_mib)")

    fat: list[int] = [0x0FFFFFF8, 0x0FFFFFFF]
    # List of cluster-range writers in exact sequential cluster allocation order:
    # ("bytes", raw_padded_bytes) or ("file", host_path, file_size)
    plan: list[tuple] = []
    next_cluster = 2
    file_count = 0
    total_file_bytes = 0

    def reserve_dir_clusters(n: int) -> tuple[int, int]:
        nonlocal next_cluster
        first = next_cluster
        for i in range(n):
            cid = next_cluster
            next_cluster += 1
            fat.append(EOC_MARK if i == n - 1 else cid + 1)
        plan_idx = len(plan)
        plan.append(("bytes", b"\x00" * (n * cluster_size)))
        return first, plan_idx

    def alloc_file(path: pathlib.Path) -> tuple[int, int]:
        nonlocal next_cluster, file_count, total_file_bytes
        sz = path.stat().st_size
        if sz > 0xFFFFFFFF:
            raise ValueError(f"File exceeds FAT32 4 GiB limit: {path} ({sz} B)")
        file_count += 1
        total_file_bytes += sz
        if sz == 0:
            return 0, 0
        n = math.ceil(sz / cluster_size)
        first = next_cluster
        for i in range(n):
            cid = next_cluster
            next_cluster += 1
            fat.append(EOC_MARK if i == n - 1 else cid + 1)
        plan.append(("file", path, sz))
        return first, sz

    vol_lbl = (volume_label.upper().encode("ascii", "ignore")[:11]).ljust(11, b" ")

    def walk_dir(children: list[tuple[str, pathlib.Path]], parent_cluster: int, is_root: bool) -> int:
        entries_raw = bytearray()
        used_short: set[bytes] = set()
        if is_root:
            entries_raw.extend(_encode_sfn_entry(vol_lbl, 0x08, 0, 0))
        else:
            entries_raw.extend(b"\x00" * 64)

        sorted_children = sorted(children, key=lambda kv: (not kv[1].is_dir(), kv[0].lower()))
        seen_lower: set[str] = set()
        for name, _path in sorted_children:
            key = name.lower()
            if key in seen_lower:
                raise ValueError(f"Case-insensitive FAT32 duplicate entry in same directory: {name!r}")
            seen_lower.add(key)

        # Two-pass SFN reservation: reserve literal 8.3 names first so ~1 aliases never shadow them.
        literal_sfns: dict[int, tuple[bytes, bool]] = {}
        for idx, (name, _path) in enumerate(sorted_children):
            probe: set[bytes] = set()
            s11, need_lfn = _make_short_name(name, probe)
            if not need_lfn and s11 not in used_short:
                used_short.add(s11)
                literal_sfns[idx] = (s11, False)

        specs = []
        for idx, (name, path) in enumerate(sorted_children):
            if idx in literal_sfns:
                s11, need_lfn = literal_sfns[idx]
            else:
                s11, need_lfn = _make_short_name(name, used_short)
            specs.append((name, path, s11, need_lfn))

        est_bytes = len(entries_raw)
        for name, _path, s11, need_lfn in specs:
            if need_lfn:
                est_bytes += len(_encode_lfn_entries(name, s11))
            est_bytes += 32
        if est_bytes > 65536 * 32:
            raise ValueError(f"FAT32 directory exceeds 65536-entry limit ({est_bytes // 32} entries)")
        dir_clusters = max(1, math.ceil(est_bytes / cluster_size))
        my_cluster, plan_idx = reserve_dir_clusters(dir_clusters)

        if not is_root:
            entries_raw[0:32] = _encode_sfn_entry(b".          ", 0x10, my_cluster, 0)
            entries_raw[32:64] = _encode_sfn_entry(
                b"..         ", 0x10, 0 if parent_cluster == 2 else parent_cluster, 0
            )

        for name, path, s11, need_lfn in specs:
            if path.is_dir():
                sub_items = [(p.name, p) for p in path.iterdir()]
                sub_cluster = walk_dir(sub_items, my_cluster, False)
                if need_lfn:
                    entries_raw.extend(_encode_lfn_entries(name, s11))
                entries_raw.extend(_encode_sfn_entry(s11, 0x10, sub_cluster, 0))
            else:
                f_cluster, sz = alloc_file(path)
                if need_lfn:
                    entries_raw.extend(_encode_lfn_entries(name, s11))
                entries_raw.extend(_encode_sfn_entry(s11, 0x20, f_cluster, sz))

        padded_len = dir_clusters * cluster_size
        if len(entries_raw) > padded_len:
            raise RuntimeError("Directory entry overflow")
        entries_raw.extend(b"\x00" * (padded_len - len(entries_raw)))
        plan[plan_idx] = ("bytes", bytes(entries_raw))
        return my_cluster

    walk_dir(root_entries, 2, True)
    used_clusters = next_cluster - 2
    if used_clusters > num_clusters:
        raise ValueError(f"Staging overflow: need {used_clusters} clusters, have {num_clusters}")

    # Build reserved area (32 sectors = 16 KiB, 4 KiB-aligned)
    reserved = bytearray(RESERVED_SECTORS * SECTOR_SIZE)
    bs = bytearray(SECTOR_SIZE)
    bs[0:3] = b"\xEB\x58\x90"
    bs[3:11] = b"MSDOS5.0"
    struct.pack_into("<H", bs, 11, SECTOR_SIZE)
    bs[13] = spc
    struct.pack_into("<H", bs, 14, RESERVED_SECTORS)
    bs[16] = NUM_FATS
    struct.pack_into("<H", bs, 17, 0)
    struct.pack_into("<H", bs, 19, 0)
    bs[21] = 0xF8
    struct.pack_into("<H", bs, 22, 0)
    struct.pack_into("<H", bs, 24, 63)
    struct.pack_into("<H", bs, 26, 255)
    struct.pack_into("<I", bs, 28, 0)
    struct.pack_into("<I", bs, 32, total_sectors)
    struct.pack_into("<I", bs, 36, fat_sectors)
    struct.pack_into("<H", bs, 40, 0)
    struct.pack_into("<H", bs, 42, 0)
    struct.pack_into("<I", bs, 44, 2)
    struct.pack_into("<H", bs, 48, 1)
    struct.pack_into("<H", bs, 50, 6)
    bs[64] = 0x80
    bs[66] = 0x29
    struct.pack_into("<I", bs, 67, 0x4D414732)
    bs[71:82] = vol_lbl
    bs[82:90] = b"FAT32   "
    bs[510:512] = b"\x55\xAA"

    fsi = bytearray(SECTOR_SIZE)
    struct.pack_into("<I", fsi, 0, 0x41615252)
    struct.pack_into("<I", fsi, 484, 0x61417272)
    struct.pack_into("<I", fsi, 488, num_clusters - used_clusters)
    struct.pack_into("<I", fsi, 492, next_cluster if used_clusters < num_clusters else 0xFFFFFFFF)
    fsi[510:512] = b"\x55\xAA"

    reserved[0:SECTOR_SIZE] = bs
    reserved[SECTOR_SIZE : 2 * SECTOR_SIZE] = fsi
    reserved[6 * SECTOR_SIZE : 7 * SECTOR_SIZE] = bs
    reserved[7 * SECTOR_SIZE : 8 * SECTOR_SIZE] = fsi

    fat_bytes = bytearray(fat_sectors * SECTOR_SIZE)
    for idx, val in enumerate(fat):
        struct.pack_into("<I", fat_bytes, idx * 4, val)

    out_simg.parent.mkdir(parents=True, exist_ok=True)
    writer = _SparseStreamWriter(out_simg, total_bytes)
    try:
        writer.write_aligned(reserved)
        for _ in range(NUM_FATS):
            writer.write_aligned(fat_bytes)

        # Stream planned directory & file clusters in exact sequential order
        io_chunk = 8 * 1024 * 1024  # 8 MiB aligned to 32 KiB cluster
        for item in plan:
            if item[0] == "bytes":
                writer.write_aligned(item[1])
            else:
                _, fpath, fsz = item
                rem = fsz
                with fpath.open("rb") as rf:
                    while rem > 0:
                        want = min(io_chunk, rem)
                        buf = rf.read(want)
                        if len(buf) != want:
                            raise RuntimeError(f"Short read on {fpath}")
                        rem -= want
                        pad = (cluster_size - (len(buf) % cluster_size)) % cluster_size
                        if pad:
                            buf = buf + (b"\x00" * pad)
                        writer.write_aligned(buf)

        sparse_info = writer.close()
    except BaseException:
        writer.abort()
        raise
    return {
        "files": file_count,
        "payload_bytes": total_file_bytes,
        "used_clusters": used_clusters,
        "num_clusters": num_clusters,
        **sparse_info,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--src-dir", required=True, type=pathlib.Path, help="Host directory to place under /magi-install")
    ap.add_argument("--out-simg", required=True, type=pathlib.Path)
    ap.add_argument("--size-mib", type=int, default=6144)
    ap.add_argument("--label", default="MAGI_SRC")
    args = ap.parse_args()
    if not args.src_dir.is_dir():
        raise SystemExit(f"ERROR: --src-dir is not an existing directory: {args.src_dir}")

    res = build_streaming_fat32_simg(
        [("magi-install", args.src_dir)],
        args.out_simg,
        size_mib=args.size_mib,
        volume_label=args.label,
    )
    print(
        f"OK: {args.out_simg} ({res['simg_bytes'] / (1024**3):.2f} GiB sparse, "
        f"{res['chunks']} chunks, {res['files']} files, {res['payload_bytes'] / (1024**3):.2f} GiB payload)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
