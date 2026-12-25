#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Machine-checked facts graph generator and validator for Magi (mali-wddm).

Standard-library only. Parses the strict YAML subset under docs/facts/data/*.yaml,
validates IDs, statuses, edges, and relative links, and generates docs/facts.md
and docs/facts/<area>.md.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path

VALID_STATUSES = {"HYPOTHESIS", "MEASURED", "CONFIRMED", "REFUTED"}
ID_RE = re.compile(r"^([MSR])([1-9][0-9]*)$")
LINK_RE = re.compile(r"\[[^\]]+\]\(([^)]+)\)")


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def parse_scalar(raw: str) -> str:
    raw = raw.strip()
    if raw.startswith('"') and raw.endswith('"'):
        return json.loads(raw)
    return raw


def parse_area_yaml(path: Path) -> dict:
    area_doc: dict = {"facts": []}
    current_fact: dict | None = None
    open_list_key: str | None = None

    for lineno, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw_line.rstrip()
        if not line or line.lstrip().startswith("#"):
            continue

        if not line.startswith(" "):
            open_list_key = None
            key, sep, val = line.partition(":")
            if not sep:
                raise ValueError(f"{path}:{lineno}: expected top-level key: value")
            key = key.strip()
            val = val.strip()
            if key == "facts":
                if val == "[]":
                    area_doc["facts"] = []
                elif val == "":
                    area_doc["facts"] = []
                else:
                    raise ValueError(f"{path}:{lineno}: unexpected facts value {val!r}")
            elif key == "order":
                area_doc["order"] = int(val)
            else:
                area_doc[key] = parse_scalar(val)
            continue

        if line.startswith("  - "):
            open_list_key = None
            current_fact = {"edges": [], "measurements": []}
            area_doc["facts"].append(current_fact)
            k, sep, v = line[4:].partition(":")
            if not sep:
                raise ValueError(f"{path}:{lineno}: expected fact key: value")
            current_fact[k.strip()] = parse_scalar(v)
            continue

        if line.startswith("      - ") and open_list_key in ("edges", "measurements") and current_fact is not None:
            item = json.loads(line[8:].strip())
            current_fact[open_list_key].append(item)
            continue

        if line.startswith("    ") and current_fact is not None:
            k, sep, v = line[4:].partition(":")
            if not sep:
                raise ValueError(f"{path}:{lineno}: expected fact property")
            k = k.strip()
            v = v.strip()
            if k in ("edges", "measurements"):
                open_list_key = k
                if v == "[]":
                    current_fact[k] = []
                    open_list_key = None
            else:
                open_list_key = None
                current_fact[k] = parse_scalar(v)
            continue

        raise ValueError(f"{path}:{lineno}: unexpected indentation: {raw_line!r}")

    if area_doc.get("area") != path.stem:
        raise ValueError(f"{path}: area={area_doc.get('area')!r} must match filename {path.stem!r}")
    return area_doc


def id_sort_key(fact_id: str) -> tuple[int, int]:
    m = ID_RE.match(fact_id)
    if not m:
        return (99, 0)
    prefix_order = {"M": 0, "S": 1, "R": 2}[m.group(1)]
    return (prefix_order, int(m.group(2)))


def load_all(root: Path) -> list[dict]:
    data_dir = root / "docs" / "facts" / "data"
    areas = [parse_area_yaml(p) for p in sorted(data_dir.glob("*.yaml"))]
    areas.sort(key=lambda a: (a.get("order", 999), a["area"]))
    return areas


def rewrite_links_down_one(text: str) -> str:
    """Links in YAML are relative to docs/. Area pages sit in docs/facts/, one dir deeper."""
    def repl(m: re.Match[str]) -> str:
        target = m.group(1)
        if target.startswith(("http://", "https://", "#")):
            return m.group(0)
        return m.group(0).replace(f"({target})", f"(../{target})")
    return LINK_RE.sub(repl, text)


def validate(root: Path, areas: list[dict]) -> list[str]:
    errors: list[str] = []
    docs_dir = root / "docs"
    seen: dict[str, str] = {}

    for area in areas:
        aname = area["area"]
        for fact in area["facts"]:
            fid = fact.get("id", "")
            if not ID_RE.match(fid):
                errors.append(f"{aname}: invalid fact id {fid!r}")
                continue
            if fid in seen:
                errors.append(f"duplicate fact id {fid} in {seen[fid]} and {aname}")
            seen[fid] = aname

            st = fact.get("status", "")
            if st not in VALID_STATUSES:
                errors.append(f"{fid}: invalid status {st!r}")
            if not fact.get("date"):
                errors.append(f"{fid}: missing date")
            if not fact.get("claim"):
                errors.append(f"{fid}: missing claim")

            for field in ("claim", "detail", "evidence", "source", "why"):
                val = fact.get(field, "")
                for target in LINK_RE.findall(val):
                    if target.startswith(("http://", "https://", "#")):
                        continue
                    rel_path = target.split("#", 1)[0]
                    resolved = (docs_dir / rel_path).resolve()
                    if not resolved.exists():
                        errors.append(f"{fid}.{field}: broken link {target!r} -> {resolved}")

    for area in areas:
        for fact in area["facts"]:
            fid = fact.get("id", "?")
            for edge in fact.get("edges", []):
                to_id = edge.get("to", "")
                if to_id not in seen:
                    errors.append(f"{fid}: edge target {to_id!r} does not exist")

    return errors


def render_index(areas: list[dict]) -> str:
    lines = [
        "<!-- GENERATED by tools/facts/gen_facts.py - do not edit by hand -->",
        "# Facts index",
        "",
        "Machine-checked facts for Magi (`mali-wddm`). Edit `docs/facts/data/*.yaml` and run",
        "`python tools/facts/gen_facts.py --write`.",
        "",
        "| Area | Description |",
        "|---|---|",
    ]
    for area in areas:
        aname = area["area"]
        title = area.get("title", aname)
        desc = area.get("description", "")
        lines.append(f"| [{title}](facts/{aname}.md) | {desc} |")
    lines.append("")
    return "\n".join(lines)


def render_area(area: dict, id_to_area: dict[str, str]) -> str:
    aname = area["area"]
    title = area.get("title", aname)
    desc = area.get("description", "")
    facts = sorted(area["facts"], key=lambda f: id_sort_key(f["id"]))

    lines = [
        "<!-- GENERATED by tools/facts/gen_facts.py - do not edit by hand -->",
        f"# {title}",
        "",
        desc,
        "",
    ]
    if not facts:
        lines.append("*No facts recorded in this area yet.*")
        lines.append("")
        return "\n".join(lines)

    for fact in facts:
        fid = fact["id"]
        st = fact.get("status_text") or fact["status"]
        lines.append(f"## {fid}")
        lines.append("")
        lines.append(f"- **Status:** `{st}` ({fact['date']})")
        lines.append(f"- **Claim:** {rewrite_links_down_one(fact['claim'])}")
        if fact.get("detail"):
            lines.append(f"- **Detail:** {rewrite_links_down_one(fact['detail'])}")
        if fact.get("evidence"):
            lines.append(f"- **Evidence:** {rewrite_links_down_one(fact['evidence'])}")
        if fact.get("edges"):
            refs = []
            for e in fact["edges"]:
                to_id = e["to"]
                to_area = id_to_area[to_id]
                refs.append(f"{e['type']} [{to_id}]({to_area}.md#{to_id.lower()})")
            lines.append(f"- **Edges:** {', '.join(refs)}")
        lines.append("")

    return "\n".join(lines)


def next_id(areas: list[dict], prefix: str = "M") -> str:
    mx = 0
    for area in areas:
        for fact in area["facts"]:
            m = ID_RE.match(fact["id"])
            if m and m.group(1) == prefix:
                mx = max(mx, int(m.group(2)))
    return f"{prefix}{mx + 1}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate and validate Magi facts graph.")
    parser.add_argument("--write", action="store_true", help="Write generated docs/facts.md and docs/facts/*.md")
    parser.add_argument("--check", action="store_true", help="Verify YAML validity, links, and up-to-date generated docs")
    parser.add_argument("cmd", nargs="?", choices=["next-id"], help="Optional subcommand")
    args = parser.parse_args(argv)

    root = repo_root()
    areas = load_all(root)

    if args.cmd == "next-id":
        print(next_id(areas, "M"))
        return 0

    errors = validate(root, areas)
    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1

    id_to_area = {f["id"]: a["area"] for a in areas for f in a["facts"]}
    outputs: dict[Path, str] = {root / "docs" / "facts.md": render_index(areas)}
    for area in areas:
        outputs[root / "docs" / "facts" / f"{area['area']}.md"] = render_area(area, id_to_area)

    if args.write:
        for path, content in outputs.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8", newline="\n")
        print(f"Wrote {len(outputs)} facts pages ({len(id_to_area)} facts).")
        return 0

    if args.check:
        stale = []
        for path, expected in outputs.items():
            if not path.is_file() or path.read_text(encoding="utf-8") != expected:
                stale.append(str(path.relative_to(root)))
        if stale:
            print("ERROR: generated facts pages are stale; run gen_facts.py --write:", file=sys.stderr)
            for s in stale:
                print(f"  - {s}", file=sys.stderr)
            return 1
        print(f"OK: {len(id_to_area)} facts across {len(areas)} areas verified.")
        return 0

    parser.print_help()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
