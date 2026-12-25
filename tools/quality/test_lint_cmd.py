#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Unit tests for tools/quality/lint_cmd.py."""

import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import lint_cmd  # noqa: E402


class TestLintCmd(unittest.TestCase):
    def _codes(self, script: str) -> list[str]:
        return [f.code for f in lint_cmd.lint_cmd_bytes(script.encode("utf-8"), "test.cmd")]

    def test_clean_script_passes(self) -> None:
        script = (
            "@echo off\r\n"
            "setlocal enabledelayedexpansion\r\n"
            "for %%K in (\r\n"
            '    "HKLM\\OFFSYS\\ControlSet001\\Enum\\ACPI\\RKCP3673\\0"\r\n'
            '    "HKLM\\OFFSYS\\ControlSet001\\Enum\\ACPI\\RKCP0D10\\0"\r\n'
            ") do (\r\n"
            "    reg query %%K >nul 2>&1\r\n"
            "    if !ERRORLEVEL! EQU 0 (\r\n"
            "        reg add %%K /v ConfigFlags /t REG_DWORD /d 0x20 /f >nul 2>&1\r\n"
            "    )\r\n"
            ")\r\n"
            "goto :done\r\n"
            ":done\r\n"
            "exit /b 0\r\n"
        )
        self.assertEqual(self._codes(script), [])

    def test_catches_r14_r15_nested_ampersand_bugs(self) -> None:
        # Exact regression for R14 (%%~U strips quotes around '&') and R15 (echo %%I | findstr with '&')
        r14_bug = (
            "@echo off\n"
            "setlocal enabledelayedexpansion\n"
            "for %%U in (\n"
            '    "HKLM\\OFFSYS\\ControlSet001\\Enum\\URS\\VEN_RKCP&DEV_0D10&FUNCTION"\n'
            '    "HKLM\\OFFSYS\\ControlSet001\\Enum\\URS\\VEN_RKCP&DEV_0D10&HOST"\n'
            ") do (\n"
            '    for /f "delims=" %%I in (\'reg query %%~U 2^>nul\') do (\n'
            '        echo %%I | findstr /i /c:"ControlSet001\\Enum\\URS\\" >nul 2>&1\n'
            "    )\n"
            ")\n"
        )
        codes = self._codes(r14_bug)
        self.assertIn("CMD003", codes)

        r15_bug = (
            "@echo off\n"
            "setlocal enabledelayedexpansion\n"
            "for %%U in (\n"
            '    "HKLM\\OFFSYS\\ControlSet001\\Enum\\URS\\VEN_RKCP&DEV_0D10&FUNCTION"\n'
            ") do (\n"
            '    for /f "delims=" %%I in (\'reg query %%U 2^>nul\') do (\n'
            '        echo %%I | findstr /i /c:"ControlSet001\\Enum\\URS\\" >nul 2>&1\n'
            "    )\n"
            ")\n"
        )
        self.assertIn("CMD003", self._codes(r15_bug))

    def test_catches_unescaped_amp_and_redir_in_for_f_cmd(self) -> None:
        script = (
            "@echo off\n"
            'for /f "delims=" %%I in (\'reg query "HKLM\\Enum\\VEN_A&DEV_B" 2>nul\') do echo "%%I"\n'
        )
        codes = self._codes(script)
        self.assertIn("CMD003", codes)
        self.assertIn("CMD007", codes)

    def test_catches_unbalanced_parens_and_quotes(self) -> None:
        self.assertIn("CMD001", self._codes("@echo off\nif 1==1 (\n    echo hi\n"))
        self.assertIn("CMD001", self._codes("@echo off\necho hi)\n"))
        self.assertIn("CMD002", self._codes('@echo off\nset "A=hello\n'))

    def test_catches_errorlevel_in_block_and_missing_delayed_expansion(self) -> None:
        self.assertIn("CMD004", self._codes("@echo off\nif 1==1 (\n    if %ERRORLEVEL% NEQ 0 echo bad\n)\n"))
        self.assertIn("CMD005", self._codes("@echo off\nif !ERRORLEVEL! NEQ 0 echo bad\n"))

    def test_catches_missing_label(self) -> None:
        self.assertIn("CMD006", self._codes("@echo off\ngoto :nowhere\n"))
        self.assertEqual(self._codes("@echo off\ngoto :eof\n"), [])

    def test_catches_utf8_bom_and_non_ascii(self) -> None:
        raw = b"\xef\xbb\xbf@echo off\necho ok\n"
        codes = [f.code for f in lint_cmd.lint_cmd_bytes(raw, "bom.cmd")]
        self.assertIn("CMD008", codes)
        self.assertIn("CMD008", self._codes("@echo off\necho zazolc \xc3\xb3\n"))

    def test_catches_winpe_missing_commands(self) -> None:
        bad_winpe = (
            "@echo off\n"
            "wpeinit >nul\n"
            "reg query HKLM\\O /s > X:\\q.txt\n"
            'findstr /I /C:"Service" X:\\q.txt >> X:\\out.txt\n'
            "timeout /t 2 >nul\n"
            "wpeutil reboot\n"
        )
        codes = self._codes(bad_winpe)
        self.assertEqual(codes.count("CMD009"), 2)

        ok_winpe = (
            "@echo off\n"
            "wpeinit >nul\n"
            'C:\\Windows\\System32\\findstr.exe /I /C:"Service" X:\\q.txt >> X:\\out.txt\n'
            'find /I "Service" X:\\q.txt >> X:\\out.txt\n'
            "ping -n 3 127.0.0.1 >nul\n"
            "wpeutil reboot\n"
        )
        self.assertEqual(self._codes(ok_winpe), [])

        ok_desktop = "@echo off\nfindstr /I Service foo.txt\n"
        self.assertEqual(self._codes(ok_desktop), [])

    def test_repo_cmd_files_pass(self) -> None:
        repo_root = pathlib.Path(__file__).resolve().parents[2]
        files = lint_cmd.discover_cmd_files(repo_root)
        self.assertGreaterEqual(len(files), 2)
        for p in files:
            self.assertEqual(lint_cmd.lint_cmd_file(p), [], msg=f"Unexpected findings in {p}")


    def test_cmd010_findstr_trailing_backslash_quote(self) -> None:
        bad = b'@echo off\r\nC:\\Windows\\System32\\findstr.exe /I /C:"Enum\\URS\\" X:\\qu.txt\r\n'
        codes = [f.code for f in lint_cmd.lint_cmd_bytes(bad, "bad_fs.cmd")]
        self.assertIn("CMD010", codes)

        ok = b'@echo off\r\nC:\\Windows\\System32\\findstr.exe /I /C:"Enum\\URS" X:\\qu.txt\r\n'
        self.assertEqual(lint_cmd.lint_cmd_bytes(ok, "ok_fs.cmd"), [])


if __name__ == "__main__":
    unittest.main()
