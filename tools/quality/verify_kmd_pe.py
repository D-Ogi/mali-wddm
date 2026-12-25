#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Static PE32+ / HVCI / flavour / import verifier for ARM64 magikmd.sys."""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

IMAGE_FILE_MACHINE_ARM64 = 0xAA64
PE32PLUS_MAGIC = 0x20B
IMAGE_SUBSYSTEM_NATIVE = 1
DLLCHAR_DYNAMIC_BASE = 0x0040
DLLCHAR_NX_COMPAT = 0x0100
SCN_MEM_EXECUTE = 0x20000000
SCN_MEM_WRITE = 0x80000000


def rva_to_offset(rva: int, sections: list[dict]) -> int | None:
    for s in sections:
        va = s["virtual_address"]
        size = max(s["virtual_size"], s["raw_size"])
        if va <= rva < va + size:
            off = rva - va + s["raw_ptr"]
            return off
    return None


def read_cstr(data: bytes, offset: int) -> str:
    end = data.find(b"\x00", offset)
    if end < 0:
        return ""
    return data[offset:end].decode("ascii", errors="replace")


def parse_pe(data: bytes) -> dict:
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError("Missing MZ header")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError("Missing PE signature")

    (
        machine,
        num_sections,
        _timestamp,
        _sym_ptr,
        _num_syms,
        opt_size,
        characteristics,
    ) = struct.unpack_from("<HHIIIHH", data, pe_off + 4)

    opt_off = pe_off + 24
    opt_magic = struct.unpack_from("<H", data, opt_off)[0]
    if opt_magic != PE32PLUS_MAGIC:
        raise ValueError(f"Expected PE32+ magic 0x20B, got 0x{opt_magic:X}")

    section_align = struct.unpack_from("<I", data, opt_off + 32)[0]
    file_align = struct.unpack_from("<I", data, opt_off + 36)[0]
    subsystem = struct.unpack_from("<H", data, opt_off + 68)[0]
    dll_chars = struct.unpack_from("<H", data, opt_off + 70)[0]
    import_rva, import_size = struct.unpack_from("<II", data, opt_off + 112 + 8)

    sec_off = opt_off + opt_size
    sections: list[dict] = []
    for i in range(num_sections):
        base = sec_off + i * 40
        name_raw, vsize, va, rsize, rptr, _, _, _, _, schars = struct.unpack_from("<8sIIIIIIHHI", data, base)
        sections.append(
            {
                "name": name_raw.rstrip(b"\x00").decode("ascii", errors="replace"),
                "virtual_size": vsize,
                "virtual_address": va,
                "raw_size": rsize,
                "raw_ptr": rptr,
                "characteristics": schars,
            }
        )

    imports: dict[str, list[str]] = {}
    if import_rva and import_size:
        desc_off = rva_to_offset(import_rva, sections)
        if desc_off is not None:
            while desc_off + 20 <= len(data):
                orig_thunk, _ts, _fwd, name_rva, first_thunk = struct.unpack_from("<IIIII", data, desc_off)
                if orig_thunk == 0 and name_rva == 0 and first_thunk == 0:
                    break
                name_off = rva_to_offset(name_rva, sections)
                dll_name = read_cstr(data, name_off).lower() if name_off is not None else "<unknown>"
                funcs: list[str] = []
                thunk_rva = orig_thunk or first_thunk
                thunk_off = rva_to_offset(thunk_rva, sections)
                if thunk_off is not None:
                    while thunk_off + 8 <= len(data):
                        entry = struct.unpack_from("<Q", data, thunk_off)[0]
                        if entry == 0:
                            break
                        if (entry & (1 << 63)) == 0:
                            fn_off = rva_to_offset(entry & 0xFFFFFFFF, sections)
                            if fn_off is not None:
                                funcs.append(read_cstr(data, fn_off + 2))
                        thunk_off += 8
                imports[dll_name] = funcs
                desc_off += 20

    return {
        "machine": machine,
        "characteristics": characteristics,
        "section_align": section_align,
        "file_align": file_align,
        "subsystem": subsystem,
        "dll_chars": dll_chars,
        "sections": sections,
        "imports": imports,
    }


def verify_sys(sys_path: Path, flavour: str) -> list[str]:
    errors: list[str] = []
    data = sys_path.read_bytes()
    info = parse_pe(data)

    if info["machine"] != IMAGE_FILE_MACHINE_ARM64:
        errors.append(f"machine=0x{info['machine']:04X}, expected 0xAA64 (ARM64)")
    if info["subsystem"] != IMAGE_SUBSYSTEM_NATIVE:
        errors.append(f"subsystem={info['subsystem']}, expected 1 (IMAGE_SUBSYSTEM_NATIVE)")
    if (info["dll_chars"] & DLLCHAR_NX_COMPAT) == 0:
        errors.append("missing IMAGE_DLLCHARACTERISTICS_NX_COMPAT")
    if (info["dll_chars"] & DLLCHAR_DYNAMIC_BASE) == 0:
        errors.append("missing IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE")
    if info["section_align"] < 0x1000:
        errors.append(f"section_alignment=0x{info['section_align']:X} < 0x1000 (HVCI requires 4 KB)")

    for s in info["sections"]:
        ch = s["characteristics"]
        if (ch & SCN_MEM_WRITE) and (ch & SCN_MEM_EXECUTE):
            errors.append(f"section {s['name']!r} is writable+executable (RWX violates HVCI)")

    # Import checks: must bind ntoskrnl.exe kernel routines + displib.lib static dxgkrnl bridge.
    all_imports = {fn for fns in info["imports"].values() for fn in fns}
    if "ntoskrnl.exe" not in info["imports"]:
        errors.append("missing ntoskrnl.exe import table")
    for req_fn in (
        "ExAllocatePool2",
        "ExFreePoolWithTag",
        "MmMapIoSpaceEx",
        "MmUnmapIoSpace",
        "IoGetDeviceObjectPointer",
        "IoBuildDeviceIoControlRequest",
        "IofCallDriver",
    ):
        if req_fn not in all_imports:
            errors.append(f"missing expected kernel/displib import {req_fn}")
    if "\\Device\\DxgKrnl".encode("utf-16le") not in data:
        errors.append("missing displib.lib DxgKrnl device handoff string")

    # Flavour byte gate.
    has_rel = b"MAGI_KMD_FLAVOUR=RELEASE" in data
    has_lab = b"MAGI_KMD_FLAVOUR=LAB" in data
    has_lab_esc = b"MAGI_LAB_MMIO_ESCAPE" in data

    if flavour == "release":
        if not has_rel:
            errors.append("release binary missing MAGI_KMD_FLAVOUR=RELEASE marker")
        if has_lab or has_lab_esc:
            errors.append("release binary contains lab-only marker/escape bytes")
    elif flavour == "lab":
        if not has_lab or not has_lab_esc:
            errors.append("lab binary missing MAGI_KMD_FLAVOUR=LAB or MAGI_LAB_MMIO_ESCAPE marker")
        if has_rel:
            errors.append("lab binary unexpectedly contains MAGI_KMD_FLAVOUR=RELEASE marker")

    if not errors:
        sec_list = ", ".join(s["name"] for s in info["sections"])
        imp_summary = ", ".join(f"{k}({len(v)})" for k, v in sorted(info["imports"].items()))
        print(
            f"  [pe-ok] {sys_path.name}: {len(data)} bytes | ARM64 (0xAA64) | NATIVE | "
            f"HVCI align=0x{info['section_align']:X} W^X=OK | flavour={flavour} | "
            f"sections=[{sec_list}] | imports=[{imp_summary}]"
        )
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Verify ARM64 magikmd.sys PE layout and flavour.")
    parser.add_argument("--sys", required=True, help="Path to magikmd.sys")
    parser.add_argument("--flavour", required=True, choices=("release", "lab"))
    args = parser.parse_args(argv)

    errs = verify_sys(Path(args.sys), args.flavour)
    if errs:
        for e in errs:
            print(f"ERROR: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
