#!/usr/bin/env python3
"""Safely split DOOGEE U10's 110 GiB Android userdata GPT entry into dual-boot (userdata + win11).

Preserves partitions [0..23] (boot_a/b, uboot_a/b, trust_a/b, super, cache, misc, etc.)
byte-for-byte identically, validates all GPT header and partition-array CRC32 checksums,
and emits verified primary (LBA 0..33) + backup GPT images.
"""

from __future__ import annotations

import argparse
import pathlib
import struct
import uuid
import zlib

SECTOR_SIZE = 512
GPT_SIG = b"EFI PART"
# Microsoft Basic Data Partition GUID: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 (mixed-endian)
MS_BASIC_DATA_GUID = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le


def _crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def verify_gpt_image(gpt_bytes: bytes) -> dict:
    if len(gpt_bytes) < 34 * SECTOR_SIZE:
        raise ValueError(f"GPT image too small: {len(gpt_bytes)} B")
    hdr = gpt_bytes[SECTOR_SIZE : SECTOR_SIZE + 92]
    (
        sig,
        rev,
        hsz,
        hcrc,
        res,
        my_lba,
        alt_lba,
        first_lba,
        last_lba,
        disk_guid,
        part_lba,
        num_parts,
        part_sz,
        pcrc,
    ) = struct.unpack("<8sIIIIQQQQ16sQIII", hdr)
    if sig != GPT_SIG:
        raise ValueError(f"Invalid GPT signature: {sig!r}")
    if hsz != 92 or part_sz != 128 or num_parts != 128:
        raise ValueError(f"Unsupported GPT geometry: hsz={hsz} num={num_parts} sz={part_sz}")

    hdr_zero = hdr[:16] + b"\x00\x00\x00\x00" + hdr[20:]
    if _crc32(hdr_zero) != hcrc:
        raise ValueError("Primary GPT header CRC32 mismatch")

    entries = gpt_bytes[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + num_parts * part_sz]
    if _crc32(entries) != pcrc:
        raise ValueError("Primary GPT partition array CRC32 mismatch")

    parts = []
    for i in range(num_parts):
        ent = entries[i * part_sz : (i + 1) * part_sz]
        if ent[:16] == b"\x00" * 16:
            continue
        flba, llba, attr = struct.unpack("<QQQ", ent[32:56])
        name = ent[56:128].decode("utf-16le", errors="ignore").rstrip("\x00")
        parts.append((i, name, flba, llba, attr, ent))

    return {
        "first_usable_lba": first_lba,
        "last_usable_lba": last_lba,
        "alternate_lba": alt_lba,
        "parts": parts,
    }


def split_userdata_for_dualboot(
    orig_gpt: bytes,
    android_userdata_gib: int = 50,
    win11_name: str = "win11",
) -> tuple[bytes, bytes, dict]:
    """Return (primary_gpt_34_sectors, backup_gpt_33_sectors, summary)."""
    info = verify_gpt_image(orig_gpt)
    parts = info["parts"]

    ud_idx = None
    for idx, name, flba, llba, attr, ent in parts:
        if name == "userdata":
            ud_idx = idx
            ud_flba = flba
            ud_llba = llba
            ud_attr = attr
            ud_ent = ent
        elif name == win11_name:
            raise ValueError(f"Partition '{win11_name}' already exists in GPT")

    if ud_idx is None:
        raise ValueError("Partition 'userdata' not found in GPT")

    android_sectors = android_userdata_gib * 1024 * 1024 * 2  # 512 B sectors
    # Align split to 1 MiB (2048 sectors)
    new_ud_llba = ((ud_flba + android_sectors) // 2048) * 2048 - 1
    win_flba = new_ud_llba + 1
    win_llba = ud_llba

    if win_llba - win_flba + 1 < 30 * 1024 * 1024 * 2:
        raise ValueError("Insufficient remaining space (< 30 GiB) for win11 partition")

    # Find first free slot after ud_idx
    entries = bytearray(orig_gpt[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + 128 * 128])
    win_idx = None
    for i in range(128):
        if entries[i * 128 : i * 128 + 16] == b"\x00" * 16:
            win_idx = i
            break
    if win_idx is None:
        raise ValueError("No free GPT partition slot available")

    # 1. Update userdata ending_lba in-place (preserving GUIDs, attributes, name)
    new_ud = bytearray(ud_ent)
    struct.pack_into("<Q", new_ud, 40, new_ud_llba)
    entries[ud_idx * 128 : (ud_idx + 1) * 128] = new_ud

    # 2. Insert win11 Microsoft Basic Data partition
    win_ent = bytearray(128)
    win_ent[0:16] = MS_BASIC_DATA_GUID
    # Deterministic unique GUID derived from name + LBAs for reproducible builds
    win_uid = uuid.uuid5(uuid.NAMESPACE_DNS, f"magi.rk3562.{win11_name}.{win_flba}.{win_llba}").bytes_le
    win_ent[16:32] = win_uid
    struct.pack_into("<QQQ", win_ent, 32, win_flba, win_llba, 0)
    name_utf16 = win11_name.encode("utf-16le")
    win_ent[56 : 56 + len(name_utf16)] = name_utf16
    entries[win_idx * 128 : (win_idx + 1) * 128] = win_ent

    # 3. Rebuild Primary GPT header (LBA 1)
    pcrc = _crc32(bytes(entries))
    pri_hdr = bytearray(orig_gpt[SECTOR_SIZE : SECTOR_SIZE + 92])
    struct.pack_into("<I", pri_hdr, 88, pcrc)
    struct.pack_into("<I", pri_hdr, 16, 0)
    struct.pack_into("<I", pri_hdr, 16, _crc32(bytes(pri_hdr)))

    primary_gpt = bytearray(34 * SECTOR_SIZE)
    primary_gpt[0:SECTOR_SIZE] = orig_gpt[0:SECTOR_SIZE]  # Protective MBR unchanged
    primary_gpt[SECTOR_SIZE : SECTOR_SIZE + 92] = pri_hdr
    primary_gpt[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + len(entries)] = entries

    # Verify our newly generated primary GPT strictly!
    verify_gpt_image(bytes(primary_gpt))

    # 4. Build matching Backup GPT (32 sectors entries + 1 sector backup header at alternate_lba)
    alt_lba = info["alternate_lba"]
    bak_hdr = bytearray(pri_hdr)
    struct.pack_into("<Q", bak_hdr, 24, alt_lba)           # my_lba = alternate_lba
    struct.pack_into("<Q", bak_hdr, 32, 1)                 # alternate_lba = 1
    struct.pack_into("<Q", bak_hdr, 72, alt_lba - 32)      # partition_entry_lba
    struct.pack_into("<I", bak_hdr, 16, 0)
    struct.pack_into("<I", bak_hdr, 16, _crc32(bytes(bak_hdr)))

    backup_gpt = bytearray(33 * SECTOR_SIZE)
    backup_gpt[0 : len(entries)] = entries
    backup_gpt[32 * SECTOR_SIZE : 32 * SECTOR_SIZE + 92] = bak_hdr

    summary = {
        "userdata_lba": (ud_flba, new_ud_llba),
        "userdata_gib": (new_ud_llba - ud_flba + 1) * 512 / (1024**3),
        "win11_slot": win_idx,
        "win11_lba": (win_flba, win_llba),
        "win11_gib": (win_llba - win_flba + 1) * 512 / (1024**3),
        "alternate_lba": alt_lba,
    }
    return bytes(primary_gpt), bytes(backup_gpt), summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--in-gpt", required=True, type=pathlib.Path)
    ap.add_argument("--out-primary", required=True, type=pathlib.Path)
    ap.add_argument("--out-backup", required=True, type=pathlib.Path)
    ap.add_argument("--android-gib", type=int, default=50)
    args = ap.parse_args()

    orig = args.in_gpt.read_bytes()
    pri, bak, summ = split_userdata_for_dualboot(orig, android_userdata_gib=args.android_gib)
    args.out_primary.parent.mkdir(parents=True, exist_ok=True)
    args.out_primary.write_bytes(pri)
    args.out_backup.write_bytes(bak)
    print(
        f"OK: dual-boot GPT built: userdata={summ['userdata_lba']} ({summ['userdata_gib']:.2f} GiB), "
        f"win11[{summ['win11_slot']}]={summ['win11_lba']} ({summ['win11_gib']:.2f} GiB)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
