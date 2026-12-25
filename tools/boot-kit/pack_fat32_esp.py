#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Pure-Python deterministic FAT32 EFI System Partition and GPT disk packer.

Creates a valid FAT32 partition image (with proper 8.3 + VFAT LFN directory entries,
FSInfo, backup boot sector, and dual FATs) from a host directory tree, plus an optional
GPT-wrapped disk image with EFI System Partition type GUID for QEMU or whole-disk deploy.
"""

from __future__ import annotations

import argparse
import hashlib
import math
import pathlib
import struct
import uuid
import zlib
from typing import Dict, List, Tuple

SECTOR_SIZE = 512
SECTORS_PER_CLUSTER = 8  # 4096 B clusters
CLUSTER_SIZE = SECTOR_SIZE * SECTORS_PER_CLUSTER
RESERVED_SECTORS = 32
NUM_FATS = 2
EOC_MARK = 0x0FFFFFFF

EFI_SYSTEM_PART_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")


def _guid_to_mixed_le(u: uuid.UUID) -> bytes:
    return u.bytes_le


def _lfn_checksum(short_name_11: bytes) -> int:
    s = 0
    for b in short_name_11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _needs_lfn(name: str) -> bool:
    if name in (".", ".."):
        return False
    if "." in name:
        parts = name.split(".")
        if len(parts) != 2:
            return True
        stem, ext = parts
    else:
        stem, ext = name, ""
    if not stem or len(stem) > 8 or len(ext) > 3:
        return True
    valid = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789$%'-_@~`!(){}^#&")
    return any(ch not in valid for ch in stem) or any(ch not in valid for ch in ext)


def _make_short_name(name: str, used: set[bytes]) -> Tuple[bytes, bool]:
    if not _needs_lfn(name):
        if "." in name:
            stem, ext = name.split(".", 1)
        else:
            stem, ext = name, ""
        s11 = stem.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")
        if s11 not in used:
            used.add(s11)
            return s11, False

    upper = name.upper()
    if "." in upper:
        idx = upper.rfind(".")
        raw_stem = upper[:idx]
        raw_ext = upper[idx + 1 :]
    else:
        raw_stem, raw_ext = upper, ""

    allowed = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
    clean_stem = "".join(ch for ch in raw_stem if ch in allowed) or "FILE"
    clean_ext = "".join(ch for ch in raw_ext if ch in allowed)[:3]

    for n in range(1, 10000):
        suffix = f"~{n}"
        stem_part = clean_stem[: 8 - len(suffix)] + suffix
        cand = stem_part.ljust(8).encode("ascii") + clean_ext.ljust(3).encode("ascii")
        if cand not in used:
            used.add(cand)
            return cand, True
    raise RuntimeError(f"Exhausted short names for {name!r}")


def _encode_lfn_entries(name: str, short_name_11: bytes) -> bytes:
    cksum = _lfn_checksum(short_name_11)
    raw_u16 = name.encode("utf-16le")
    u16 = list(struct.unpack(f"<{len(raw_u16) // 2}H", raw_u16))
    if len(u16) == 0 or len(u16) > 255:
        raise ValueError(f"FAT32 LFN length must be 1..255 UTF-16 code units, got {len(u16)}: {name!r}")
    # Microsoft fatgen103: only emit 0x0000 NUL terminator + 0xFFFF pad when len % 13 != 0.
    if len(u16) % 13 != 0:
        u16.append(0x0000)
        while len(u16) % 13 != 0:
            u16.append(0xFFFF)
    chunks = [u16[i : i + 13] for i in range(0, len(u16), 13)]
    out = bytearray()
    total = len(chunks)
    for idx in range(total - 1, -1, -1):
        seq = (idx + 1) | (0x40 if idx == total - 1 else 0x00)
        ch = chunks[idx]
        ent = bytearray(32)
        ent[0] = seq
        struct.pack_into("<5H", ent, 1, *ch[0:5])
        ent[11] = 0x0F  # ATTR_LONG_NAME
        ent[12] = 0x00
        ent[13] = cksum
        struct.pack_into("<6H", ent, 14, *ch[5:11])
        struct.pack_into("<H", ent, 26, 0)
        struct.pack_into("<2H", ent, 28, *ch[11:13])
        out.extend(ent)
    return bytes(out)


def _encode_sfn_entry(short_name_11: bytes, attr: int, first_cluster: int, size: int) -> bytes:
    ent = bytearray(32)
    ent[0:11] = short_name_11
    ent[11] = attr
    # Deterministic timestamp: 2026-12-22 12:00:00
    dos_time = (12 << 11) | (0 << 5) | 0
    dos_date = ((2026 - 1980) << 9) | (12 << 5) | 22
    struct.pack_into("<H", ent, 14, dos_time)
    struct.pack_into("<H", ent, 16, dos_date)
    struct.pack_into("<H", ent, 18, dos_date)
    struct.pack_into("<H", ent, 20, (first_cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", ent, 22, dos_time)
    struct.pack_into("<H", ent, 24, dos_date)
    struct.pack_into("<H", ent, 26, first_cluster & 0xFFFF)
    struct.pack_into("<I", ent, 28, size & 0xFFFFFFFF)
    return bytes(ent)


class _Fat32Builder:
    def __init__(self, total_sectors: int, volume_label: str = "MAGI_ESP") -> None:
        if total_sectors < 66000:
            # FAT32 requires >= 65525 clusters; ensure minimum size (~260 MiB at 4K clusters)
            # or fall back to smaller cluster size automatically.
            pass
        self.total_sectors = total_sectors
        # Choose smallest sectors_per_cluster that yields >= 65525 clusters if possible.
        spc = SECTORS_PER_CLUSTER
        while spc > 1 and (total_sectors - RESERVED_SECTORS) // spc < 65536:
            spc //= 2
        self.spc = spc
        self.cluster_size = spc * SECTOR_SIZE
        # Compute fat_size iteratively.
        est_clusters = (total_sectors - RESERVED_SECTORS) // spc + 2
        fat_sectors = math.ceil((est_clusters * 4) / SECTOR_SIZE)
        for _ in range(4):
            data_sectors = total_sectors - RESERVED_SECTORS - NUM_FATS * fat_sectors
            n_clusters = data_sectors // spc
            fat_sectors = math.ceil(((n_clusters + 2) * 4) / SECTOR_SIZE)
        self.fat_sectors = fat_sectors
        self.data_start_sector = RESERVED_SECTORS + NUM_FATS * fat_sectors
        self.num_clusters = (total_sectors - self.data_start_sector) // spc
        if self.num_clusters < 65525:
            raise ValueError(
                f"FAT32 requires >= 65525 clusters (got {self.num_clusters} for "
                f"{total_sectors * SECTOR_SIZE // (1024 * 1024)} MiB; use >= 34 MiB)."
            )
        self.volume_label = (volume_label.upper().encode("ascii", "ignore")[:11]).ljust(11, b" ")
        self.fat: List[int] = [0x0FFFFFF8, 0x0FFFFFFF]  # clusters 0 and 1
        self.cluster_payloads: List[bytes] = []  # index 0 = cluster 2
        self.next_cluster = 2

    def alloc_clusters(self, data: bytes) -> int:
        if not data:
            return 0
        n = math.ceil(len(data) / self.cluster_size)
        first = self.next_cluster
        for i in range(n):
            cid = self.next_cluster
            self.next_cluster += 1
            self.fat.append(EOC_MARK if i == n - 1 else cid + 1)
            chunk = data[i * self.cluster_size : (i + 1) * self.cluster_size]
            if len(chunk) < self.cluster_size:
                chunk = chunk + b"\x00" * (self.cluster_size - len(chunk))
            self.cluster_payloads.append(chunk)
        if self.next_cluster - 2 > self.num_clusters:
            raise ValueError(
                f"Image overflow: needed {self.next_cluster - 2} clusters, have {self.num_clusters}"
            )
        return first

    def reserve_clusters(self, n: int) -> int:
        first = self.next_cluster
        for i in range(n):
            cid = self.next_cluster
            self.next_cluster += 1
            self.fat.append(EOC_MARK if i == n - 1 else cid + 1)
            self.cluster_payloads.append(b"\x00" * self.cluster_size)
        if self.next_cluster - 2 > self.num_clusters:
            raise ValueError(
                f"Image overflow: needed {self.next_cluster - 2} clusters, have {self.num_clusters}"
            )
        return first

    def set_cluster_chain_data(self, first_cluster: int, data: bytes) -> None:
        cid = first_cluster
        off = 0
        while True:
            chunk = data[off : off + self.cluster_size]
            if len(chunk) < self.cluster_size:
                chunk = chunk + b"\x00" * (self.cluster_size - len(chunk))
            self.cluster_payloads[cid - 2] = chunk
            nxt = self.fat[cid]
            if nxt >= 0x0FFFFFF8:
                break
            cid = nxt
            off += self.cluster_size

    def populate_tree(self, root_dir: pathlib.Path) -> Tuple[int, int]:
        """Recursively allocate directories and files. Returns (file_count, total_file_bytes)."""
        file_count = 0
        total_bytes = 0

        def build_dir(dir_path: pathlib.Path, parent_cluster: int, is_root: bool) -> int:
            nonlocal file_count, total_bytes
            entries_raw = bytearray()
            used_short: set[bytes] = set()

            if is_root:
                # Volume label entry
                entries_raw.extend(_encode_sfn_entry(self.volume_label, 0x08, 0, 0))
            else:
                # Placeholders for "." and ".." filled once own cluster is known
                entries_raw.extend(b"\x00" * 64)

            children = sorted(dir_path.iterdir(), key=lambda p: (not p.is_dir(), p.name.lower()))
            child_specs: List[Tuple[pathlib.Path, bytes, bool]] = []
            for ch in children:
                s11, need_lfn = _make_short_name(ch.name, used_short)
                child_specs.append((ch, s11, need_lfn))

            # Pre-calculate directory size in bytes so we allocate this directory's clusters FIRST
            dir_bytes_est = len(entries_raw)
            for ch, s11, need_lfn in child_specs:
                if need_lfn:
                    dir_bytes_est += len(_encode_lfn_entries(ch.name, s11))
                dir_bytes_est += 32
            dir_clusters = max(1, math.ceil(dir_bytes_est / self.cluster_size))
            my_cluster = self.reserve_clusters(dir_clusters)

            if not is_root:
                dot = _encode_sfn_entry(b".          ", 0x10, my_cluster, 0)
                dotdot = _encode_sfn_entry(b"..         ", 0x10, 0 if parent_cluster == 2 else parent_cluster, 0)
                entries_raw[0:32] = dot
                entries_raw[32:64] = dotdot

            for ch, s11, need_lfn in child_specs:
                if ch.is_dir():
                    sub_cluster = build_dir(ch, my_cluster, False)
                    if need_lfn:
                        entries_raw.extend(_encode_lfn_entries(ch.name, s11))
                    entries_raw.extend(_encode_sfn_entry(s11, 0x10, sub_cluster, 0))
                else:
                    payload = ch.read_bytes()
                    file_count += 1
                    total_bytes += len(payload)
                    f_cluster = self.alloc_clusters(payload)
                    if need_lfn:
                        entries_raw.extend(_encode_lfn_entries(ch.name, s11))
                    entries_raw.extend(_encode_sfn_entry(s11, 0x20, f_cluster, len(payload)))

            self.set_cluster_chain_data(my_cluster, bytes(entries_raw))
            return my_cluster

        root_cluster = build_dir(root_dir, 0, True)
        assert root_cluster == 2
        return file_count, total_bytes

    def write_partition(self, out_path: pathlib.Path) -> None:
        boot = bytearray(SECTOR_SIZE)
        boot[0:3] = b"\xEB\x58\x90"
        boot[3:11] = b"MSDOS5.0"
        struct.pack_into("<H", boot, 11, SECTOR_SIZE)
        boot[13] = self.spc
        struct.pack_into("<H", boot, 14, RESERVED_SECTORS)
        boot[16] = NUM_FATS
        struct.pack_into("<H", boot, 17, 0)
        struct.pack_into("<H", boot, 19, 0)
        boot[21] = 0xF8
        struct.pack_into("<H", boot, 22, 0)
        struct.pack_into("<H", boot, 24, 63)
        struct.pack_into("<H", boot, 26, 255)
        struct.pack_into("<I", boot, 28, 0)
        struct.pack_into("<I", boot, 32, self.total_sectors)
        struct.pack_into("<I", boot, 36, self.fat_sectors)
        struct.pack_into("<H", boot, 40, 0)
        struct.pack_into("<H", boot, 42, 0)
        struct.pack_into("<I", boot, 44, 2)  # Root cluster = 2
        struct.pack_into("<H", boot, 48, 1)  # FSInfo sector = 1
        struct.pack_into("<H", boot, 50, 6)  # Backup boot sector = 6
        boot[64] = 0x80
        boot[66] = 0x29
        struct.pack_into("<I", boot, 67, 0x35624D47)  # Volume serial "GMb5"
        boot[71:82] = self.volume_label
        boot[82:90] = b"FAT32   "
        boot[510:512] = b"\x55\xAA"

        free_clusters = self.num_clusters - (self.next_cluster - 2)
        fsinfo = bytearray(SECTOR_SIZE)
        struct.pack_into("<I", fsinfo, 0, 0x41615252)
        struct.pack_into("<I", fsinfo, 484, 0x61417272)
        struct.pack_into("<I", fsinfo, 488, free_clusters)
        struct.pack_into("<I", fsinfo, 492, self.next_cluster)
        struct.pack_into("<I", fsinfo, 508, 0xAA550000)

        fat_bytes = bytearray(self.fat_sectors * SECTOR_SIZE)
        for idx, val in enumerate(self.fat):
            struct.pack_into("<I", fat_bytes, idx * 4, val)

        out_path.parent.mkdir(parents=True, exist_ok=True)
        with out_path.open("wb") as f:
            # Reserved area (32 sectors)
            f.write(boot)
            f.write(fsinfo)
            f.write(b"\x00" * (4 * SECTOR_SIZE))
            f.write(boot)
            f.write(fsinfo)
            f.write(b"\x00" * ((RESERVED_SECTORS - 8) * SECTOR_SIZE))
            # Dual FATs
            for _ in range(NUM_FATS):
                f.write(fat_bytes)
            # Used clusters
            for cdata in self.cluster_payloads:
                f.write(cdata)
            # Pad to exact partition size
            written = self.data_start_sector * SECTOR_SIZE + len(self.cluster_payloads) * self.cluster_size
            target = self.total_sectors * SECTOR_SIZE
            if written < target:
                f.seek(target - 1)
                f.write(b"\x00")


def wrap_gpt(part_img: pathlib.Path, gpt_out: pathlib.Path, part_name: str = "EFI System") -> None:
    part_size = part_img.stat().st_size
    assert part_size % SECTOR_SIZE == 0
    part_sectors = part_size // SECTOR_SIZE
    first_lba = 2048  # 1 MiB aligned
    last_lba = first_lba + part_sectors - 1
    total_lbas = last_lba + 34  # backup GPT array (32 sectors) + backup header (1) + 1

    # Protective MBR
    mbr = bytearray(SECTOR_SIZE)
    mbr[446 + 4] = 0xEE
    struct.pack_into("<I", mbr, 446 + 8, 1)
    struct.pack_into("<I", mbr, 446 + 12, min(total_lbas - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xAA"

    # GPT partition array (128 entries * 128 B = 16384 B = 32 sectors)
    part_array = bytearray(128 * 128)
    disk_guid = uuid.UUID("4D414749-3562-4750-5400-000000000001")
    part_guid = uuid.UUID("4D414749-3562-4553-5000-000000000001")
    part_array[0:16] = _guid_to_mixed_le(EFI_SYSTEM_PART_GUID)
    part_array[16:32] = _guid_to_mixed_le(part_guid)
    struct.pack_into("<QQQ", part_array, 32, first_lba, last_lba, 0)
    name_u16 = part_name.encode("utf-16le")[:72]
    part_array[56 : 56 + len(name_u16)] = name_u16
    part_crc = zlib.crc32(part_array) & 0xFFFFFFFF

    def make_gpt_hdr(my_lba: int, alt_lba: int, entries_lba: int) -> bytes:
        hdr = bytearray(SECTOR_SIZE)
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<I", hdr, 8, 0x00010000)
        struct.pack_into("<I", hdr, 12, 92)
        struct.pack_into("<QQQQ", hdr, 24, my_lba, alt_lba, 34, total_lbas - 34)
        hdr[56:72] = _guid_to_mixed_le(disk_guid)
        struct.pack_into("<QIII", hdr, 72, entries_lba, 128, 128, part_crc)
        hcrc = zlib.crc32(hdr[:92]) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, hcrc)
        return bytes(hdr)

    primary_hdr = make_gpt_hdr(1, total_lbas - 1, 2)
    backup_hdr = make_gpt_hdr(total_lbas - 1, 1, total_lbas - 33)

    gpt_out.parent.mkdir(parents=True, exist_ok=True)
    with gpt_out.open("wb") as out:
        out.write(mbr)
        out.write(primary_hdr)
        out.write(part_array)
        # Pad from LBA 34 to first_lba
        out.write(b"\x00" * ((first_lba - 34) * SECTOR_SIZE))
        with part_img.open("rb") as src:
            while True:
                buf = src.read(4 * 1024 * 1024)
                if not buf:
                    break
                out.write(buf)
        # Backup GPT entries + header
        out.write(part_array)
        out.write(backup_hdr)


def build_fat32_esp(
    src_dir: pathlib.Path,
    out_part: pathlib.Path,
    size_mib: int,
    label: str = "MAGI_ESP",
    out_gpt: pathlib.Path | None = None,
) -> dict:
    total_sectors = (size_mib * 1024 * 1024) // SECTOR_SIZE
    builder = _Fat32Builder(total_sectors, volume_label=label)
    files, total_bytes = builder.populate_tree(src_dir)
    builder.write_partition(out_part)
    info = {
        "partition_img": str(out_part),
        "partition_bytes": out_part.stat().st_size,
        "files": files,
        "payload_bytes": total_bytes,
        "cluster_size": builder.cluster_size,
        "used_clusters": builder.next_cluster - 2,
        "total_clusters": builder.num_clusters,
    }
    if out_gpt is not None:
        wrap_gpt(out_part, out_gpt)
        info["gpt_img"] = str(out_gpt)
        info["gpt_bytes"] = out_gpt.stat().st_size
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--src", required=True, type=pathlib.Path, help="Source directory tree")
    ap.add_argument("--out-part", required=True, type=pathlib.Path, help="Output raw FAT32 partition image")
    ap.add_argument("--out-gpt", type=pathlib.Path, default=None, help="Optional GPT-wrapped disk image")
    ap.add_argument("--size-mib", required=True, type=int, help="Partition size in MiB (e.g. 368 for <= 384 MiB cache)")
    ap.add_argument("--label", default="MAGI_ESP", help="FAT32 volume label (max 11 ASCII chars)")
    args = ap.parse_args()

    res = build_fat32_esp(args.src, args.out_part, args.size_mib, args.label, args.out_gpt)
    print(
        f"OK: FAT32 {res['partition_bytes']} B ({res['files']} files, {res['payload_bytes']} B payload, "
        f"cluster={res['cluster_size']} B, used={res['used_clusters']}/{res['total_clusters']})"
    )
    if "gpt_img" in res:
        print(f"OK: GPT   {res['gpt_bytes']} B -> {res['gpt_img']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
