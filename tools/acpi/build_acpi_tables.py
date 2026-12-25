#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""ACPI 6.5 binary table generator and ACPICA iasl verifier for Magi (mali-wddm).

Generates checksum-valid ARM64 ACPI tables (FADT, MADT, GTDT, SPCR, PPTT) from a board JSON
descriptor (for example firmware/rk3562-edk2/AcpiTables/board_rk3562.json), compiles Dsdt.asl
with ACPICA iasl.exe when available, and validates every generated table by round-trip
disassembly with iasl -d.
"""

from __future__ import annotations

import argparse
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def acpi_checksum(data: bytes) -> int:
    return (-sum(data)) & 0xFF


def finalize_acpi_table(
    sig: bytes,
    rev: int,
    oem_id: str,
    oem_table_id: str,
    oem_rev: int,
    body: bytes,
) -> bytes:
    assert len(sig) == 4
    oem_b = oem_id.encode("ascii")[:6].ljust(6, b" ")
    tid_b = oem_table_id.encode("ascii")[:8].ljust(8, b" ")
    total_len = 36 + len(body)
    hdr_wo_csum = struct.pack(
        "<4sIBB6s8sI4sI",
        sig,
        total_len,
        rev,
        0,
        oem_b,
        tid_b,
        oem_rev,
        b"MAGI",
        1,
    )
    raw = bytearray(hdr_wo_csum + body)
    raw[9] = acpi_checksum(bytes(raw))
    assert (sum(raw) & 0xFF) == 0
    return bytes(raw)


def build_fadt(cfg: dict) -> bytes:
    """ACPI 6.5 HW-Reduced FADT (rev 6, 276 bytes total, 240-byte body) with PSCI 1.0 flags."""
    body = bytearray(240)
    # Fixed Feature Flags (table offset 112 -> body offset 76):
    # bit 20 = HW_REDUCED_ACPI (0x00100000), bit 21 = LOW_POWER_S0_IDLE_CAPABLE (0x00200000)
    flags = 0x00100000
    struct.pack_into("<I", body, 76, flags)
    # ARM Boot Architecture Flags (table offset 129 -> body offset 93):
    # bit 0 = PSCI_COMPLIANT, bit 1 = PSCI_USE_HVC
    arm_flags = 0
    if cfg["psci"].get("compliant", True):
        arm_flags |= 1
    if cfg["psci"].get("use_hvc", False):
        arm_flags |= 2
    struct.pack_into("<H", body, 93, arm_flags)
    # FADT minor version (table offset 131 -> body offset 95): ACPI 6.5 -> minor 5
    body[95] = 5
    return finalize_acpi_table(b"FACP", 6, cfg["oem_id"], cfg["oem_table_id"], cfg["oem_revision"], bytes(body))


def build_madt(cfg: dict) -> bytes:
    """ACPI 6.5 MADT (APIC, rev 6) supporting GICv2 (GIC-400 on RK3562) and GICv3 (RK3566+)."""
    gic = cfg["gic"]
    gic_ver = int(gic["version"])
    gicd_base = int(gic["gicd_base"], 16)
    gicc_base = int(gic.get("gicc_base", "0x0"), 16)
    gich_base = int(gic.get("gich_base", "0x0"), 16)
    gicv_base = int(gic.get("gicv_base", "0x0"), 16)
    maint_gsiv = int(gic.get("maint_gsiv", 25))

    # Local Interrupt Controller Address (0) + Flags (0)
    body = bytearray(struct.pack("<II", 0, 0))

    # GICC entries (Type 0x0B, Length 82 bytes in ACPI 6.5)
    for cpu in cfg["cpus"]:
        uid = int(cpu["uid"])
        mpidr = int(cpu["mpidr"], 16)
        # Type(B), Len(B), Res(H), CpuIfNum(I), AcpiProcUid(I), Flags(I=1 Enabled),
        # ParkingVer(I=0), PerfGsiv(I=0), ParkedAddr(Q=0), PhysBase(Q), Gicv(Q), Gich(Q),
        # VgicMaintGsiv(I), GicrBase(Q=0), Mpidr(Q), EfficiencyClass(B=0), Res(B=0), SpeOverflow(H=0), Trbe(H=0)
        gicc = struct.pack(
            "<BBHIIIIIQQQQIQQBBHH",
            0x0B,
            82,
            0,
            uid if gic_ver == 2 else 0,
            uid,
            1,  # Enabled
            0,
            0,
            0,
            gicc_base,
            gicv_base,
            gich_base,
            maint_gsiv,
            0,
            mpidr,
            0,
            0,
            0,
            0,
        )
        assert len(gicc) == 82
        body.extend(gicc)

    # GICD entry (Type 0x0C, Length 24 bytes)
    gicd = struct.pack("<BBHIQIB3s", 0x0C, 24, 0, 0, gicd_base, 0, gic_ver, b"\x00\x00\x00")
    assert len(gicd) == 24
    body.extend(gicd)

    # Optional GICR entry for GICv3 boards (Type 0x0E, Length 16 bytes)
    if gic_ver >= 3 and "gicr_base" in gic:
        gicr_base = int(gic["gicr_base"], 16)
        gicr_len = int(gic["gicr_length"], 16)
        gicr = struct.pack("<BBHQI", 0x0E, 16, 0, gicr_base, gicr_len)
        assert len(gicr) == 16
        body.extend(gicr)

    return finalize_acpi_table(b"APIC", 6, cfg["oem_id"], cfg["oem_table_id"], cfg["oem_revision"], bytes(body))


def build_gtdt(cfg: dict) -> bytes:
    """ACPI 6.5 GTDT (rev 3, 104 bytes total, 68-byte body) for ARMv8 Generic Timer."""
    tmr = cfg["timer"]
    # Flags: bit 0 = edge/level (0 = level), bit 1 = polarity (1 = active-low per DTB flags 0xf08)
    lvl_low = 0x2
    body = struct.pack(
        "<QIIIIIIIIIQIIII",
        0xFFFFFFFFFFFFFFFF,
        0,
        int(tmr["sec_el1_gsiv"]),
        lvl_low,
        int(tmr["nonsec_el1_gsiv"]),
        lvl_low,
        int(tmr["virt_gsiv"]),
        lvl_low,
        int(tmr["hyp_gsiv"]),
        lvl_low,
        0xFFFFFFFFFFFFFFFF,
        0,
        0,
        0,
        0,
    )
    assert len(body) == 68
    return finalize_acpi_table(b"GTDT", 3, cfg["oem_id"], cfg["oem_table_id"], cfg["oem_revision"], body)


def build_spcr(cfg: dict) -> bytes:
    """ACPI SPCR (rev 2, 80 bytes total, 44-byte body) for DW-APB-UART 16550 MMIO32 console."""
    u = cfg["uart0"]
    base = int(u["base"], 16)
    gsiv = int(u["gsiv"])
    baud = int(u.get("baud_index", 7))  # 7 = 115200 (0 = OS keeps firmware baud)

    body = struct.pack(
        "<B3sBBBBQBBIBBBBBBHHBBBIBI",
        0x12,
        b"\x00\x00\x00",
        0, 32, 0, 3, base,
        0x08,
        0,
        gsiv,
        baud,
        0,
        1,
        0,
        3,
        0,
        0xFFFF,
        0xFFFF,
        0, 0, 0,
        0,
        0,
        0,
    )
    assert len(body) == 44
    return finalize_acpi_table(b"SPCR", 2, cfg["oem_id"], cfg["oem_table_id"], cfg["oem_revision"], body)


def build_pptt(cfg: dict) -> bytes:
    """ACPI 6.5 PPTT (rev 2) describing 1 cluster + N Arm Cortex-A53 cores."""
    body = bytearray()
    # Node 0 (offset 36 in table): Package / Cluster (Type 0, Len 20)
    # Flags: bit 0 = PhysicalPackage (1)
    cluster_off = 36
    body.extend(struct.pack("<BBHIIII", 0, 20, 0, 0x00000001, 0, 0, 0))
    # Core nodes (Type 0, Len 20): Flags bit 1 = AcpiProcessorIdValid (0x2), bit 3 = NodeIsALeaf (0x8), bit 4 = Identical (0x10)
    for cpu in cfg["cpus"]:
        uid = int(cpu["uid"])
        body.extend(struct.pack("<BBHIIII", 0, 20, 0, 0x0000001A, cluster_off, uid, 0))
    return finalize_acpi_table(b"PPTT", 2, cfg["oem_id"], cfg["oem_table_id"], cfg["oem_revision"], bytes(body))


def find_iasl(explicit: str | None) -> Path | None:
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None
    candidates = [
        Path(r"P:\BC-250\toolchain\acpica-iasl-20260930\iasl.exe"),
    ]
    which = shutil.which("iasl")
    if which:
        candidates.insert(0, Path(which))
    for c in candidates:
        if c.is_file():
            return c
    return None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build and verify RK3562/Mali ARM64 ACPI tables.")
    parser.add_argument("--board", default=str(repo_root() / "firmware/rk3562-edk2/AcpiTables/board_rk3562.json"))
    parser.add_argument("--dsdt", default=str(repo_root() / "firmware/rk3562-edk2/AcpiTables/Dsdt.asl"))
    parser.add_argument("--out", default=str(repo_root() / "build/acpi-rk3562"))
    parser.add_argument("--iasl", default=None)
    parser.add_argument("--verify", action="store_true", help="Disassemble every output table with iasl -d")
    args = parser.parse_args(argv)

    cfg = json.loads(Path(args.board).read_text(encoding="utf-8"))
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    tables = {
        "FADT.aml": build_fadt(cfg),
        "MADT.aml": build_madt(cfg),
        "GTDT.aml": build_gtdt(cfg),
        "SPCR.aml": build_spcr(cfg),
        "PPTT.aml": build_pptt(cfg),
    }

    written: list[Path] = []
    for name, data in tables.items():
        p = out_dir / name
        p.write_bytes(data)
        written.append(p)
        print(f"  [gen] {name:<10s} {len(data):4d} bytes  sig={data[:4].decode()}  csum_ok={(sum(data)&0xFF)==0}")

    iasl = find_iasl(args.iasl)
    dsdt_asl = Path(args.dsdt)
    if dsdt_asl.is_file():
        if not iasl:
            print("WARN: iasl not found; skipping Dsdt.asl compilation", file=sys.stderr)
            if args.verify:
                return 1
        else:
            dsdt_prefix = out_dir / "DSDT"
            proc = subprocess.run(
                [str(iasl), "-p", str(dsdt_prefix), str(dsdt_asl)],
                capture_output=True,
                text=True,
            )
            if proc.returncode != 0:
                print(proc.stdout, file=sys.stderr)
                print(proc.stderr, file=sys.stderr)
                return proc.returncode
            dsdt_aml = out_dir / "DSDT.aml"
            written.append(dsdt_aml)
            raw = dsdt_aml.read_bytes()
            print(f"  [iasl] DSDT.aml  {len(raw):4d} bytes  sig={raw[:4].decode()}  csum_ok={(sum(raw)&0xFF)==0}")

    if args.verify:
        if not iasl:
            print("ERROR: --verify requires iasl.exe", file=sys.stderr)
            return 1
        for p in written:
            proc = subprocess.run(
                [str(iasl), "-d", str(p)],
                cwd=str(out_dir),
                capture_output=True,
                text=True,
            )
            if proc.returncode != 0:
                print(f"ERROR: iasl -d failed on {p.name}:", file=sys.stderr)
                print(proc.stdout, proc.stderr, file=sys.stderr)
                return proc.returncode
            dsl = p.with_suffix(".dsl")
            if not dsl.is_file() or dsl.stat().st_size == 0:
                print(f"ERROR: iasl -d produced empty disassembly for {p.name}", file=sys.stderr)
                return 1
            txt = dsl.read_text(encoding="utf-8", errors="replace")
            txt_check = txt.replace("/* Unknown UUID */", "")
            if "Unknown" in txt_check or "Error" in txt_check:
                print(f"ERROR: iasl -d reported decode issue in {p.name}:\n{txt}", file=sys.stderr)
                return 1
        print(f"OK: verified {len(written)} ACPI tables via ACPICA iasl round-trip.")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
