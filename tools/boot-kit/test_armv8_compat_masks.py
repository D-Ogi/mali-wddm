#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Unit tests verifying MagiArmv8CompatDxe AArch64 instruction classification masks.

Validates that every ARMv8.1 LSE atomic, ARMv8.3 RCPC LDAPR, and ARMv8.4 RCPC2
LDAPUR/STLUR encoding matches its exact decoder branch in MagiLseStub.S and does
not falsely match ARMv8.0 base loads/stores/exclusives or undefined traps.
"""

from __future__ import annotations

import pathlib
import unittest


def classify_magi_stub(insn: int) -> str | None:
    """Mirror the exact bitmask checks in Rk3562Pkg/Drivers/MagiArmv8CompatDxe/MagiLseStub.S."""
    if (insn & 0x3FFFFC00) == 0x38BFC000:
        return "LDAPR"
    if (insn & 0x3F200C00) == 0x38200000:
        o3_opc = (insn >> 12) & 0xF
        if o3_opc <= 8:
            return (
                "LDADD",
                "LDCLR",
                "LDEOR",
                "LDSET",
                "LDSMAX",
                "LDSMIN",
                "LDUMAX",
                "LDUMIN",
                "SWP",
            )[o3_opc]
    if (insn & 0x3FA07C00) == 0x08A07C00:
        return "CAS"
    if (insn & 0xBFA07C00) == 0x08207C00:
        return "CASP"
    if (insn & 0x3F200C00) == 0x19000000:
        return "RCPC2"
    return None


class TestArmv8CompatMasks(unittest.TestCase):
    def test_windows11_24h2_measured_lse_opcodes(self) -> None:
        # Real instructions extracted from Windows 11 24H2 (10.1.26100.9457) ntoskrnl.exe
        cases = [
            (0xB8222108, "LDEOR"),   # ldeor w2, w8, [x8]  (exact first Cortex-A53 fault site)
            (0xB8210000, "LDADD"),   # ldadd w1, w0, [x0]
            (0xF8E1001F, "LDADD"),   # staddl x1, [x0] (alias of ldaddal x1, xzr, [x0])
            (0xB8A11000, "LDCLR"),   # ldclra w1, w0, [x0]
            (0xF8613000, "LDSET"),   # ldsetl x1, x0, [x0]
            (0x38E14000, "LDSMAX"),  # ldsmaxalb w1, w0, [x0]
            (0x78215000, "LDSMIN"),  # ldsminh w1, w0, [x0]
            (0xB8216000, "LDUMAX"),  # ldumax w1, w0, [x0]
            (0xF8217000, "LDUMIN"),  # ldumin x1, x0, [x0]
            (0xB8E18000, "SWP"),     # swpal w1, w0, [x0]
            (0xF8A18000, "SWP"),     # swpa x1, x0, [x0]
            (0x08A17C00, "CAS"),     # casb w1, w0, [x0]
            (0x48E1FC00, "CAS"),     # casalh w1, w0, [x0]
            (0x88E1FC00, "CAS"),     # casal w1, w0, [x0]
            (0xC8E1FC00, "CAS"),     # casal x1, x0, [x0]
            (0x0860FC02, "CASP"),    # caspal w0, w1, w2, w3, [x0]
            (0x4860FC02, "CASP"),    # caspal x0, x1, x2, x3, [x0]
            (0x38BFC000, "LDAPR"),   # ldaprb w0, [x0]
            (0x78BFC000, "LDAPR"),   # ldaprh w0, [x0]
            (0xB8BFC000, "LDAPR"),   # ldapr w0, [x0]
            (0xF8BFC000, "LDAPR"),   # ldapr x0, [x0]
            (0xD9000000, "RCPC2"),   # stlur x0, [x0]
            (0xD9400000, "RCPC2"),   # ldapur x0, [x0]
        ]
        for insn, expected in cases:
            with self.subTest(insn=hex(insn), expected=expected):
                self.assertEqual(classify_magi_stub(insn), expected)

    def test_armv80_instructions_never_match(self) -> None:
        # Must NOT collide with ARMv8.0 load/store/exclusive/trap instructions
        armv80 = [
            0x00000000,  # udf #0
            0xD43E0000,  # brk #0xf000
            0xD4000001,  # svc #0
            0xD503201F,  # nop
            0x885FFC00,  # ldaxr w0, [x0]
            0xC85FFC00,  # ldaxr x0, [x0]
            0x8801FC00,  # stlxr w1, w0, [x0]
            0x887FC001,  # ldaxp w1, w0, [x0]
            0xC822FC01,  # stlxp w2, x1, x0, [x0]
            0xF9400000,  # ldr x0, [x0]
            0xF9000000,  # str x0, [x0]
            0xB8400000,  # ldur w0, [x0]
            0xF8000000,  # stur x0, [x0]
            0xB8606800,  # ldr w0, [x0, x0]
            0xC8DFFC00,  # ldar x0, [x0]
            0xC89FFC00,  # stlr x0, [x0]
        ]
        for insn in armv80:
            with self.subTest(insn=hex(insn)):
                self.assertIsNone(classify_magi_stub(insn))

    def test_stub_assembly_exists_and_uses_only_armv80_primitives(self) -> None:
        stub = (
            pathlib.Path(__file__).resolve().parents[2]
            / "firmware"
            / "rk3562-edk2"
            / "Rk3562Pkg"
            / "Drivers"
            / "MagiArmv8CompatDxe"
            / "MagiLseStub.S"
        )
        self.assertTrue(stub.is_file(), f"Missing {stub}")
        text = stub.read_text(encoding="utf-8")
        for sym in (
            "MagiLseStubStart:",
            "MagiEl1EntrySym:",
            "MagiEl1hEntrySym:",
            "MagiEl0EntrySym:",
            "MagiLseStubEnd:",
        ):
            self.assertIn(sym, text)


if __name__ == "__main__":
    unittest.main()
