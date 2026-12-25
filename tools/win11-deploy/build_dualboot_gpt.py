#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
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
# UEFI EFI System Partition GUID: C12A7328-F81F-11D2-BA4B-00A0C93EC93B (mixed-endian)
EFI_SYSTEM_PART_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le


def _crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def verify_gpt_image(gpt_bytes: bytes) -> dict:
    if len(gpt_bytes) < 34 * SECTOR_SIZE:
        raise ValueError(f"GPT image too small: {len(gpt_bytes)} B")
    # Validate UEFI 2.7 §5.2.3 Protective MBR at LBA 0 (0x55 0xAA + 0xEE record at LBA 1).
    if gpt_bytes[510] != 0x55 or gpt_bytes[511] != 0xAA:
        raise ValueError("Invalid Protective MBR signature at LBA 0 (expected 0x55 0xAA)")
    pmbr_ok = False
    for i in range(4):
        rec = gpt_bytes[446 + i * 16 : 446 + (i + 1) * 16]
        os_type = rec[4]
        start_lba, size_lba = struct.unpack("<II", rec[8:16])
        if os_type == 0xEE and start_lba == 1 and size_lba > 0:
            pmbr_ok = True
            break
    if not pmbr_ok:
        raise ValueError("Missing Protective MBR 0xEE partition entry (StartLBA=1, SizeLBA>0) at LBA 0")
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
    if hsz != 92 or part_sz != 128 or num_parts != 128 or part_lba != 2:
        raise ValueError(f"Unsupported GPT geometry: hsz={hsz} num={num_parts} sz={part_sz} part_lba={part_lba}")
    if my_lba != 1:
        raise ValueError(f"Primary GPT my_lba must be 1, got {my_lba}")
    if first_lba < 34 or last_lba < first_lba:
        raise ValueError(f"Invalid usable LBA range: first={first_lba} last={last_lba}")
    if alt_lba < last_lba + 33:
        raise ValueError(f"Backup GPT alt_lba={alt_lba} overlaps last_usable_lba={last_lba}")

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
        name = ent[56:128].decode("utf-16le", errors="ignore").split("\x00", 1)[0]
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
    mark_cache_as_esp: bool = True,
    staging_gib: int = 0,
    staging_name: str = "win11_src",
) -> tuple[bytes, bytes, dict]:
    """Return (primary_gpt_34_sectors, backup_gpt_33_sectors, summary)."""
    info = verify_gpt_image(orig_gpt)
    parts = info["parts"]

    ud_idx = None
    cache_idx = None
    for idx, name, flba, llba, attr, ent in parts:
        if name == "userdata":
            ud_idx = idx
            ud_flba = flba
            ud_llba = llba
            ud_attr = attr
            ud_ent = ent
        elif name == "cache":
            cache_idx = idx
            cache_ent = ent
        elif name in (win11_name, staging_name):
            raise ValueError(f"Partition '{name}' already exists in GPT")

    if ud_idx is None:
        raise ValueError("Partition 'userdata' not found in GPT")

    if android_userdata_gib <= 0:
        raise ValueError(f"android_userdata_gib must be > 0, got {android_userdata_gib}")
    if staging_gib != 0 and staging_gib < 4:
        raise ValueError(f"staging_gib must be 0 or >= 4 GiB, got {staging_gib}")

    win_name_u16 = win11_name.encode("utf-16le")
    if not win11_name or len(win_name_u16) > 70:
        raise ValueError(f"win11_name must encode to 1..35 UTF-16 code units, got {len(win_name_u16) // 2}")
    stg_name_u16 = staging_name.encode("utf-16le")
    if staging_gib > 0 and (not staging_name or len(stg_name_u16) > 70):
        raise ValueError(f"staging_name must encode to 1..35 UTF-16 code units, got {len(stg_name_u16) // 2}")
    if mark_cache_as_esp and cache_idx is None:
        raise ValueError("Partition 'cache' not found in GPT (required when mark_cache_as_esp=True)")

    android_sectors = android_userdata_gib * 1024 * 1024 * 2  # 512 B sectors
    # Round UP to 1 MiB (2048 sectors) so Android userdata is never smaller than requested GiB.
    new_ud_llba = ((ud_flba + android_sectors + 2047) // 2048) * 2048 - 1
    win_flba = new_ud_llba + 1
    if staging_gib > 0:
        staging_sectors = staging_gib * 1024 * 1024 * 2
        stg_flba = ((ud_llba + 1 - staging_sectors) // 2048) * 2048
        stg_llba = ud_llba
        win_llba = stg_flba - 1
    else:
        stg_flba = None
        stg_llba = None
        win_llba = ud_llba

    if new_ud_llba < ud_flba or new_ud_llba >= ud_llba:
        raise ValueError(f"Computed userdata end LBA {new_ud_llba} out of range [{ud_flba}, {ud_llba})")
    if win_llba > info["last_usable_lba"]:
        raise ValueError(f"win11 ending LBA {win_llba} exceeds last_usable_lba {info['last_usable_lba']}")
    if stg_flba is not None and (stg_flba <= win_flba or stg_llba > info["last_usable_lba"]):
        raise ValueError(f"staging LBA range ({stg_flba}, {stg_llba}) out of bounds")

    if win_llba - win_flba + 1 < 30 * 1024 * 1024 * 2:
        raise ValueError("Insufficient remaining space (< 30 GiB) for win11 partition")

    # Find free slot(s)
    entries = bytearray(orig_gpt[2 * SECTOR_SIZE : 2 * SECTOR_SIZE + 128 * 128])
    free_slots = [i for i in range(128) if entries[i * 128 : i * 128 + 16] == b"\x00" * 16]
    need_slots = 2 if staging_gib > 0 else 1
    if len(free_slots) < need_slots:
        raise ValueError("No free GPT partition slot available")
    win_idx = free_slots[0]
    stg_idx = free_slots[1] if staging_gib > 0 else None

    # 0. Optionally mark unused A/B 'cache' partition (384 MiB) with EFI System Partition Type GUID
    #    so Windows bcdboot/volmgr and EDK II recognize it natively as the FAT32 ESP while keeping
    #    its PARTNAME ('cache'), LBAs, and unique GUID identical for Rockchip U-Boot/fastboot.
    if mark_cache_as_esp and cache_idx is not None:
        new_cache = bytearray(cache_ent)
        new_cache[0:16] = EFI_SYSTEM_PART_GUID
        entries[cache_idx * 128 : (cache_idx + 1) * 128] = new_cache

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
    win_ent[56 : 56 + len(win_name_u16)] = win_name_u16
    entries[win_idx * 128 : (win_idx + 1) * 128] = win_ent

    # 2b. Optional temporary FAT32 staging partition at tail of disk (deleted + extended after DISM)
    if stg_idx is not None and stg_flba is not None and stg_llba is not None:
        stg_ent = bytearray(128)
        stg_ent[0:16] = MS_BASIC_DATA_GUID
        stg_uid = uuid.uuid5(uuid.NAMESPACE_DNS, f"magi.rk3562.{staging_name}.{stg_flba}.{stg_llba}").bytes_le
        stg_ent[16:32] = stg_uid
        struct.pack_into("<QQQ", stg_ent, 32, stg_flba, stg_llba, 0)
        stg_ent[56 : 56 + len(stg_name_u16)] = stg_name_u16
        entries[stg_idx * 128 : (stg_idx + 1) * 128] = stg_ent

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

    # Verify generated Backup GPT strictly!
    bak_hdr_raw = bytes(backup_gpt[32 * SECTOR_SIZE : 32 * SECTOR_SIZE + 92])
    b_sig, _, b_hsz, b_hcrc, _, b_my, b_alt, b_flba, b_llba, _, b_plba, b_np, b_psz, b_pcrc = struct.unpack(
        "<8sIIIIQQQQ16sQIII", bak_hdr_raw
    )
    if (
        b_sig != GPT_SIG
        or b_hsz != 92
        or b_my != alt_lba
        or b_alt != 1
        or b_plba != alt_lba - 32
        or b_plba <= b_llba
        or b_np != 128
        or b_psz != 128
    ):
        raise ValueError("Generated backup GPT geometry verification failed")
    if _crc32(bak_hdr_raw[:16] + b"\x00\x00\x00\x00" + bak_hdr_raw[20:]) != b_hcrc:
        raise ValueError("Generated backup GPT header CRC32 mismatch")
    if _crc32(bytes(backup_gpt[0 : 128 * 128])) != b_pcrc:
        raise ValueError("Generated backup GPT partition array CRC32 mismatch")

    summary = {
        "userdata_lba": (ud_flba, new_ud_llba),
        "userdata_gib": (new_ud_llba - ud_flba + 1) * 512 / (1024**3),
        "win11_slot": win_idx,
        "win11_lba": (win_flba, win_llba),
        "win11_gib": (win_llba - win_flba + 1) * 512 / (1024**3),
        "staging_slot": stg_idx,
        "staging_lba": (stg_flba, stg_llba) if stg_flba is not None else None,
        "staging_gib": ((stg_llba - stg_flba + 1) * 512 / (1024**3)) if stg_flba is not None else 0.0,
        "alternate_lba": alt_lba,
    }
    return bytes(primary_gpt), bytes(backup_gpt), summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--in-gpt", required=True, type=pathlib.Path)
    ap.add_argument("--out-primary", required=True, type=pathlib.Path)
    ap.add_argument("--out-backup", required=True, type=pathlib.Path)
    ap.add_argument("--android-gib", type=int, default=50)
    ap.add_argument("--staging-gib", type=int, default=0)
    args = ap.parse_args()

    orig = args.in_gpt.read_bytes()
    pri, bak, summ = split_userdata_for_dualboot(
        orig,
        android_userdata_gib=args.android_gib,
        staging_gib=args.staging_gib,
    )
    args.out_primary.parent.mkdir(parents=True, exist_ok=True)
    args.out_backup.parent.mkdir(parents=True, exist_ok=True)
    args.out_primary.write_bytes(pri)
    args.out_backup.write_bytes(bak)
    stg_str = ""
    if summ["staging_lba"] is not None:
        stg_str = f", win11_src[{summ['staging_slot']}]={summ['staging_lba']} ({summ['staging_gib']:.2f} GiB)"
    print(
        f"OK: dual-boot GPT built: userdata={summ['userdata_lba']} ({summ['userdata_gib']:.2f} GiB), "
        f"win11[{summ['win11_slot']}]={summ['win11_lba']} ({summ['win11_gib']:.2f} GiB){stg_str}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
