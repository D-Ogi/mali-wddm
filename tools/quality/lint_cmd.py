#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Static syntax and footgun linter for Windows cmd.exe (.cmd / .bat) scripts.

Catches real WinPE / Windows batch failures before packing or flashing:
  CMD001  Unbalanced parentheses across multi-line blocks
  CMD002  Unbalanced double quotes on a non-comment line
  CMD003  Unescaped ampersand (&) hazards in nested loops, quote-stripping
          (%%~X), for /f ('...') command strings, or unquoted Enum/PnP vars
  CMD004  Immediate %ERRORLEVEL% expansion inside a parenthesized block
  CMD005  Delayed !VAR! expansion used without setlocal enabledelayedexpansion
  CMD006  goto / call targeting an undefined :label
  CMD007  Unescaped redirection (>, <, |) inside for /f ('...') command string
  CMD008  UTF-8 BOM or non-ASCII bytes in a .cmd/.bat script
  CMD009  External command unavailable in WinPE ARM64 (e.g. findstr, timeout,
          powershell, wmic, certutil, sc, where, sort, curl, tar, tasklist)
"""

from __future__ import annotations

import argparse
import dataclasses
import pathlib
import re
import sys
from typing import Iterable, List, Optional, Sequence, Set, Tuple


@dataclasses.dataclass(frozen=True)
class Finding:
    path: str
    line: int
    code: str
    message: str

    def format(self) -> str:
        return f"{self.path}:{self.line}: {self.code}: {self.message}"


_RE_COMMENT = re.compile(r"^\s*(?:@?rem(?:\s|$)|::)", re.IGNORECASE)
_RE_LABEL = re.compile(r"^\s*:([A-Za-z0-9_.-]+)(?:\s|$)")
_RE_GOTO_CALL = re.compile(
    r"(?:^|[\s&(])(?:goto\s+:?([A-Za-z0-9_.-]+)|call\s+:([A-Za-z0-9_.-]+))",
    re.IGNORECASE,
)
_RE_SETLOCAL_DELAYED = re.compile(r"\bsetlocal\b[^\r\n]*\benabledelayedexpansion\b", re.IGNORECASE)
_RE_FOR_F_CMD = re.compile(
    r"\bfor\s+/f\b(?:\s+\"[^\"]*\")?\s+%%([A-Za-z])\s+in\s*\(\s*'([^']*)'\s*\)\s+do\b",
    re.IGNORECASE,
)
_RE_FOR_START = re.compile(
    r"\bfor\b(?:\s+/[a-z](?:\s+\"[^\"]*\")?)*\s+%%([A-Za-z])\s+in\s*\(",
    re.IGNORECASE,
)
_RE_DELAYED_VAR = re.compile(r"![A-Za-z_][A-Za-z0-9_]*(?::[^!]+)?!")
_RE_PERCENT_ERR = re.compile(r"%ERRORLEVEL%", re.IGNORECASE)
_RE_QUOTE_SUBST = re.compile(r'![A-Za-z_][A-Za-z0-9_]*:"=[^!]*!|%[A-Za-z_][A-Za-z0-9_]*:"=[^%]*%')
_RE_WINPE_MARKER = re.compile(r"\b(?:wpeinit|wpeutil|drvload)\b", re.IGNORECASE)
_WINPE_MISSING_CMDS = (
    "findstr", "powershell", "pwsh", "wmic", "certutil", "sc",
    "timeout", "choice", "more", "sort", "curl", "tar", "where",
    "tasklist", "taskkill",
)
_RE_WINPE_MISSING_CMD = re.compile(
    r"(?:^|[&|(']|\b(?:do|else)\s+)\s*@?(" + "|".join(_WINPE_MISSING_CMDS) + r")(?:\.exe)?(?=$|[\s/&|>)'])",
    re.IGNORECASE,
)



def _strip_comment_prefix(line: str) -> bool:
    return bool(_RE_COMMENT.match(line))


def _scan_parens_and_quotes(line: str) -> Tuple[int, int, bool]:
    """Return (delta_depth, min_delta, unbalanced_quotes) for one non-comment line."""
    cleaned = _RE_QUOTE_SUBST.sub("", line)
    in_quote = False
    escaped = False
    depth_delta = 0
    min_delta = 0

    for ch in cleaned:
        if escaped:
            escaped = False
            continue
        if ch == "^" and not in_quote:
            escaped = True
            continue
        if ch == '"':
            in_quote = not in_quote
            continue
        if not in_quote:
            if ch == "(":
                depth_delta += 1
            elif ch == ")":
                depth_delta -= 1
                if depth_delta < min_delta:
                    min_delta = depth_delta
    return depth_delta, min_delta, in_quote


def _has_unescaped_char(text: str, targets: str, respect_quotes: bool) -> Optional[str]:
    in_quote = False
    escaped = False
    for ch in text:
        if escaped:
            escaped = False
            continue
        if ch == "^" and (not respect_quotes or not in_quote):
            escaped = True
            continue
        if respect_quotes and ch == '"':
            in_quote = not in_quote
            continue
        if (not respect_quotes or not in_quote) and ch in targets:
            return ch
    return None


def _is_var_unquoted(line: str, var_name: str) -> bool:
    """True if %%X or %%~...X appears outside double quotes on a non-comment line."""
    in_quote = False
    escaped = False
    i = 0
    n = len(line)
    pat = re.compile(rf"^%%(?:~[fdpnxsatz]*)?{re.escape(var_name)}\b")
    while i < n:
        ch = line[i]
        if escaped:
            escaped = False
            i += 1
            continue
        if ch == "^" and not in_quote:
            escaped = True
            i += 1
            continue
        if ch == '"':
            in_quote = not in_quote
            i += 1
            continue
        if not in_quote and ch == "%" and i + 1 < n and line[i + 1] == "%":
            if pat.match(line[i:]):
                return True
        i += 1
    return False


def lint_cmd_bytes(raw: bytes, path_label: str = "<input>") -> List[Finding]:
    findings: List[Finding] = []

    if raw.startswith(b"\xef\xbb\xbf"):
        findings.append(Finding(path_label, 1, "CMD008", "UTF-8 BOM breaks cmd.exe execution of line 1"))
        raw = raw[3:]

    non_ascii_lines: Set[int] = set()
    for idx, bline in enumerate(raw.splitlines(), start=1):
        if any(b > 0x7F for b in bline):
            non_ascii_lines.add(idx)
    for ln in sorted(non_ascii_lines):
        findings.append(Finding(path_label, ln, "CMD008", "Non-ASCII byte(s) in .cmd/.bat script"))

    text = raw.decode("utf-8", errors="replace")
    lines = text.splitlines()

    # Pre-collect all defined labels (case-insensitive in cmd.exe).
    labels: Set[str] = set()
    for line in lines:
        if _strip_comment_prefix(line):
            continue
        m = _RE_LABEL.match(line)
        if m:
            labels.add(m.group(1).lower())

    is_winpe = any(_RE_WINPE_MARKER.search(l) for l in lines if not _strip_comment_prefix(l))

    depth = 0
    delayed_enabled = False
    # Track active loops whose variable values may contain '&':
    # list of (var_name, block_depth_at_do, reason)
    amp_vars: List[Tuple[str, int, str]] = []
    # Track multiline `for %%V in (` header collection
    pending_for: Optional[Tuple[str, int, List[str]]] = None

    for lineno, line in enumerate(lines, start=1):
        if _strip_comment_prefix(line):
            continue

        if _RE_SETLOCAL_DELAYED.search(line):
            delayed_enabled = True

        # Check delayed expansion without setlocal enabledelayedexpansion
        if not delayed_enabled and _RE_DELAYED_VAR.search(line):
            findings.append(
                Finding(
                    path_label,
                    lineno,
                    "CMD005",
                    "Delayed !VAR! expansion used before 'setlocal enabledelayedexpansion'",
                )
            )

        # Check immediate %ERRORLEVEL% inside a parenthesized block
        if depth > 0 and _RE_PERCENT_ERR.search(line):
            findings.append(
                Finding(
                    path_label,
                    lineno,
                    "CMD004",
                    "Immediate %ERRORLEVEL% inside parenthesized block freezes value; use !ERRORLEVEL!",
                )
            )

        # Check commands unavailable in WinPE ARM64 (unless invoked by explicit full path)
        if is_winpe and not re.match(r"^\s*@?echo\b", line, re.IGNORECASE):
            unquoted = re.sub(r'"[^"]*"', '""', line)
            for wm in _RE_WINPE_MISSING_CMD.finditer(unquoted):
                start_idx = wm.start(1)
                if start_idx > 0 and unquoted[start_idx - 1] in ('\\', '/', ':'):
                    continue
                cmd_name = wm.group(1).lower()
                findings.append(
                    Finding(
                        path_label,
                        lineno,
                        "CMD009",
                        f"Command '{cmd_name}' is not present in WinPE ARM64; use a WinPE-native tool (find.exe, reg.exe, ping) or explicit C:\\Windows\\System32\\{cmd_name}.exe",
                    )
                )

        # Check goto / call label targets
        for gm in _RE_GOTO_CALL.finditer(line):
            target = (gm.group(1) or gm.group(2) or "").lower()
            if not target or target == "eof":
                continue
            if target not in labels:
                findings.append(
                    Finding(
                        path_label,
                        lineno,
                        "CMD006",
                        f"Jump/call target ':{target}' is not defined in script",
                    )
                )

        # CMD010: trailing odd backslash(es) immediately before a closing quote in findstr /C:"...\"
        # (Windows CRT argv parser treats \" as an escaped literal quote, swallowing subsequent args and hanging on stdin)
        if re.search(r"\bfindstr(?:\.exe)?\b", line, re.IGNORECASE):
            for qm in re.finditer(r'/[Cc]:"([^"]*)"', line):
                inner = qm.group(1)
                bs = 0
                for ch in reversed(inner):
                    if ch == "\\":
                        bs += 1
                    else:
                        break
                if (bs % 2) == 1:
                    findings.append(
                        Finding(
                            path_label,
                            lineno,
                            "CMD010",
                            'findstr /C:"...\\" ends with an odd number of backslashes before closing quote (escapes quote in CRT argv and hangs on stdin)',
                        )
                    )

        # Check `for /f ... in ('...') do` command string hazards
        for fm in _RE_FOR_F_CMD.finditer(line):
            fvar = fm.group(1)
            fcmd = fm.group(2)
            # CMD007: unescaped >, <, | outside quotes inside ('...')
            bad_redir = _has_unescaped_char(fcmd, "><|", respect_quotes=True)
            if bad_redir is not None:
                findings.append(
                    Finding(
                        path_label,
                        lineno,
                        "CMD007",
                        f"Unescaped '{bad_redir}' inside for /f ('...') command; escape with '^{bad_redir}'",
                    )
                )
            # CMD003: unescaped & anywhere inside for /f ('...') (cmd /c re-parses &)
            bad_amp = _has_unescaped_char(fcmd, "&", respect_quotes=False)
            if bad_amp is not None:
                findings.append(
                    Finding(
                        path_label,
                        lineno,
                        "CMD003",
                        "Unescaped '&' inside for /f ('...') command string; cmd /c parses '&' as command separator",
                    )
                )
            # CMD003: expanding a known &-bearing outer loop var into for /f ('...')
            for avar, _adepth, areason in amp_vars:
                if re.search(rf"%%(?:~[fdpnxsatz]*)?{re.escape(avar)}\b", fcmd):
                    findings.append(
                        Finding(
                            path_label,
                            lineno,
                            "CMD003",
                            f"Outer loop variable '%%{avar}' ({areason}) expanded inside nested for /f ('...') command string",
                        )
                    )
            # If this for /f queries PnP Enum registry keys, its output lines may contain '&'
            if re.search(r"\breg\s+query\b.*\bEnum\\", fcmd, re.IGNORECASE):
                amp_vars.append((fvar, depth, "reg query Enum\\ output may contain '&'"))

        # Check active &-bearing loop variables used dangerously on this line
        for avar, _adepth, areason in amp_vars:
            # Skip the header line that introduced the outer loop itself
            if re.search(rf"\bfor\b.*\b%%{re.escape(avar)}\s+in\b", line, re.IGNORECASE):
                continue
            if re.search(rf"%%~[fdpnxsatz]*{re.escape(avar)}\b", line):
                findings.append(
                    Finding(
                        path_label,
                        lineno,
                        "CMD003",
                        f"Quote-stripping '%%~{avar}' strips quotes around value that may contain '&' ({areason})",
                    )
                )
            elif _is_var_unquoted(line, avar):
                findings.append(
                    Finding(
                        path_label,
                        lineno,
                        "CMD003",
                        f"Unquoted '%%{avar}' used where value may contain '&' ({areason}); quote it or avoid pipelines",
                    )
                )

        # Detect start of a `for %%V in (` list (possibly multi-line)
        if pending_for is None and not _RE_FOR_F_CMD.search(line):
            mfor = _RE_FOR_START.search(line)
            if mfor:
                pending_for = (mfor.group(1), depth, [line[mfor.end():]])
        elif pending_for is not None:
            pending_for[2].append(line)

        delta, min_delta, bad_quote = _scan_parens_and_quotes(line)
        if bad_quote:
            findings.append(Finding(path_label, lineno, "CMD002", "Unbalanced double quotes on line"))
        if depth + min_delta < 0:
            findings.append(
                Finding(path_label, lineno, "CMD001", "Unexpected closing parenthesis ')' with no matching '('")
            )
            depth = max(0, depth + delta)
        else:
            depth += delta

        # Close pending_for header once its `)` closes back to header depth and `do` appears
        if pending_for is not None:
            pvar, pdepth, pbuf = pending_for
            joined = "\n".join(pbuf)
            if re.search(r"\)\s+do\b", joined, re.IGNORECASE) or (
                depth <= pdepth and re.search(r"\bdo\b", line, re.IGNORECASE)
            ):
                header_items = re.split(r"\)\s+do\b", joined, maxsplit=1, flags=re.IGNORECASE)[0]
                if "&" in header_items:
                    amp_vars.append((pvar, pdepth, "loop list contains '&'"))
                pending_for = None

        # Pop amp_vars whose enclosing block ended
        amp_vars = [(v, d, r) for (v, d, r) in amp_vars if depth > d or (
            re.search(rf"\bfor\b.*\b%%{re.escape(v)}\s+in\b", line, re.IGNORECASE)
        )]

    if depth != 0:
        findings.append(
            Finding(
                path_label,
                len(lines) if lines else 1,
                "CMD001",
                f"Unclosed parenthesis block(s) at EOF (open depth={depth})",
            )
        )

    return findings


def lint_cmd_file(path: pathlib.Path) -> List[Finding]:
    return lint_cmd_bytes(path.read_bytes(), str(path))


def discover_cmd_files(root: pathlib.Path) -> List[pathlib.Path]:
    out: List[pathlib.Path] = []
    skip = {".git", "build", "toolchain", "__pycache__"}
    for p in sorted(root.rglob("*")):
        if any(part in skip for part in p.parts) or not p.is_file():
            continue
        if p.suffix.lower() in {".cmd", ".bat"}:
            out.append(p)
    return out


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Lint Windows cmd.exe (.cmd/.bat) scripts for syntax and quoting bugs.")
    ap.add_argument("paths", nargs="*", help="Files or directories to lint (default: repository root)")
    args = ap.parse_args(argv)

    repo_root = pathlib.Path(__file__).resolve().parents[2]
    targets: List[pathlib.Path] = []
    if not args.paths:
        targets = discover_cmd_files(repo_root)
    else:
        for raw_p in args.paths:
            p = pathlib.Path(raw_p)
            if p.is_dir():
                targets.extend(discover_cmd_files(p))
            else:
                targets.append(p)

    all_findings: List[Finding] = []
    for t in targets:
        if not t.exists():
            print(f"ERROR: file not found: {t}", file=sys.stderr)
            return 2
        all_findings.extend(lint_cmd_file(t))

    if all_findings:
        for f in all_findings:
            print(f.format(), file=sys.stderr)
        print(f"FAIL: {len(all_findings)} cmd.exe lint finding(s) across {len(targets)} file(s).", file=sys.stderr)
        return 1

    print(f"OK: linted {len(targets)} .cmd/.bat file(s) with 0 findings.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
