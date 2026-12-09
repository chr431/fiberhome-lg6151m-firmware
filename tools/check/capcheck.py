#!/usr/bin/env python3
"""Check the three-way capability inventory against the rules it states.

The page (docs/reference/capability-inventory.md) compares the vendor image,
V4 and V5 row by row. A table like that rots in one direction: someone marks a
row shipped that the checklist still calls todo, or points an evidence link at
a file that has moved. Both are mechanical, so they are a gate.

Four rules, all from section 1 of the page:
  1. every row has eight cells, a state word that starts the V5 cell, and two
     verdict glyphs from the fixed vocabulary;
  2. the numbering is contiguous from 1, and one capability appears once;
  3. every evidence link resolves, and every c<N> names a checklist row;
  4. the join rule - a row may not claim more than its checklist row allows:
     todo/blocked caps at weaker // unmeasured // absent // n/a, na caps at
     n/a // absent, partial caps at parity (never stronger).

Why the join rule and not a review habit: the failure it prevents is a
document that quietly outruns the evidence it points at, which is exactly the
defect the page exists to expose.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, read_tsv_rows
DEFAULT_DOC = ROOT / "docs" / "reference" / "capability-inventory.md"
DEFAULT_CHECKLIST = ROOT / "docs" / "reference" / "checklist-state.tsv"

STATES = {"shipped", "partial", "unproven", "absent", "refused", "n/a"}
GLYPHS = {"=", "▲", "▼", "✗", "·", "?"}

ROW_RE = re.compile(r"^\|\s*(\d+)\s*\|")
SECTION_RE = re.compile(r"^##\s+(.+?)\s*$")
LINK_RE = re.compile(r"\[[^\]]*\]\(([^)\s]+)\)")
CREF_RE = re.compile(r"\bc(\d+)\b")
STATE_RE = re.compile(r"^`([a-z/]+)`(?:\s|$)")

# What a verdict may be, given the checklist rows a row cites.
CAP = {
    "todo": {"▼", "?", "✗", "·"},
    "blocked": {"▼", "?", "✗", "·"},
    "na": {"·", "✗"},
    "partial": {"▼", "=", "?", "✗", "·"},
}


def load_checklist(path: Path) -> dict[int, str]:
    """id -> state, read through the shared table reader (audit W7)."""
    out: dict[int, str] = {}
    for cells in read_tsv_rows(path, header=("id", "state", "evidence", "note")):
        try:
            out[int(cells[0])] = cells[1]
        except (ValueError, IndexError):
            continue
    return out


def cells_of(line: str) -> list[str]:
    return [c.strip() for c in line.strip().strip("|").split("|")]


def parse(doc: Path) -> tuple[list[tuple[int, str, list[str]]], list[str]]:
    """Rows as (lineno, section, cells), and the section titles in order."""
    rows: list[tuple[int, str, list[str]]] = []
    sections: list[str] = []
    section = ""
    for n, line in enumerate(doc.read_text(encoding="utf-8").splitlines(), 1):
        m = SECTION_RE.match(line)
        if m:
            section = m.group(1)
            sections.append(section)
            continue
        if ROW_RE.match(line):
            rows.append((n, section, cells_of(line)))
    return rows, sections


def check(doc: Path, checklist: Path) -> tuple[list[str], list[tuple[int, str, list[str]]]]:
    problems: list[str] = []
    states = load_checklist(checklist)
    rows, _ = parse(doc)
    if not rows:
        return [f"{doc.name}: no inventory rows found"], rows

    seen_caps: dict[str, int] = {}
    for expect, (lineno, _section, cells) in enumerate(rows, 1):
        where = f"{doc.name}:{lineno}"
        if len(cells) != 8:
            problems.append(f"{where}: {len(cells)} cells, expected 8")
            continue
        ident = int(cells[0])
        capability, v5, verdict, v5_v4, evidence = cells[1], cells[4], cells[5], cells[6], cells[7]
        if ident != expect:
            problems.append(f"{where}: row {ident} where {expect} was expected")
        key = capability.lower()
        if key in seen_caps:
            problems.append(f"{where}: capability already on row {seen_caps[key]}: {capability}")
        seen_caps[key] = ident

        m = STATE_RE.match(v5)
        if not m:
            problems.append(f"{where}: the V5 cell must start with a state word in backticks")
        elif m.group(1) not in STATES:
            problems.append(f"{where}: unknown state word {m.group(1)}")

        for label, cell in (("V5/vendor", verdict), ("V5/V4", v5_v4)):
            if cell not in GLYPHS:
                problems.append(f"{where}: {label} is not a verdict glyph: {cell}")

        links = LINK_RE.findall(evidence)
        refs = [int(x) for x in CREF_RE.findall(evidence)]
        if not links and not refs:
            problems.append(f"{where}: no evidence pointer")
        for target in links:
            if target.startswith(("http://", "https://", "mailto:")):
                problems.append(f"{where}: external link {target}")
                continue
            rel = target.split("#", 1)[0]
            if not (doc.parent / rel).exists():
                problems.append(f"{where}: evidence link does not resolve: {target}")
        for r in refs:
            if r not in states:
                problems.append(f"{where}: c{r} is not a checklist row")
        known = [r for r in refs if r in states]
        caps = [CAP[states[r]] for r in known if states[r] in CAP]
        if caps and verdict in GLYPHS:
            allowed = set.intersection(*caps)
            if verdict not in allowed:
                cited = ", ".join(f"c{r}={states[r]}" for r in known)
                allowed_txt = " ".join(sorted(allowed))
                problems.append(f"{where}: verdict {verdict} outruns {cited}; allowed {allowed_txt}")
    return problems, rows


def stats(doc: Path) -> dict[str, dict[str, int]]:
    rows, _ = parse(doc)
    out: dict[str, dict[str, int]] = {"verdict": {}, "state": {}, "domain": {}}
    for _n, section, cells in rows:
        if len(cells) != 8:
            continue
        m = STATE_RE.match(cells[4])
        state = m.group(1) if m else "?"
        for bucket, key in (("verdict", cells[5]), ("state", state), ("domain", section)):
            out[bucket][key] = out[bucket].get(key, 0) + 1
    return out


def main(argv: list[str] | None = None) -> int:
    # The verdict glyphs are not ASCII; a Windows console defaults to a code page
    # that cannot carry them, and a gate must not fail on its own output.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description="Check the capability inventory.")
    ap.add_argument("--doc", type=Path, default=DEFAULT_DOC)
    ap.add_argument("--checklist", type=Path, default=DEFAULT_CHECKLIST)
    ap.add_argument("--stats", action="store_true", help="print the counts and exit")
    args = ap.parse_args(argv)

    if args.stats:
        for bucket, counts in stats(args.doc).items():
            total = sum(counts.values())
            print(f"{bucket} ({total}):")
            for key, n in sorted(counts.items(), key=lambda kv: (-kv[1], kv[0])):
                print(f"  {n:3d}  {key}")
        return 0

    problems, rows = check(args.doc, args.checklist)
    if problems:
        for p in problems:
            print(f"capcheck: {p}", file=sys.stderr)
        print(f"capcheck: FAIL ({len(problems)} problems, {len(rows)} rows)", file=sys.stderr)
        return 1
    domains = len({s for _n, s, _c in rows})
    print(f"capcheck: OK ({len(rows)} rows, {domains} domains)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
