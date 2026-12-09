#!/usr/bin/env python3
"""Generate or validate docs/README.md catalog from docs/ directory structure."""
from __future__ import annotations

import argparse
from pathlib import Path

from _common import DOCS, docs_markdown, rel, title_of

BEGIN = "<!-- DOCINDEX:BEGIN -->"
END = "<!-- DOCINDEX:END -->"


def section_for(path: Path) -> str:
    parts = path.relative_to(DOCS).parts
    if parts[0] == "adr":
        return "Decisions"
    if parts[0] == "runbooks":
        return "Runbooks"
    if parts[0] == "reference":
        return "Reference"
    if parts[0] == "releases":
        return "Releases"
    if parts[0] == "investigations":
        return "Investigations"
    if parts[0] == "incidents":
        return "Incidents"
    if parts[0] == "archive":
        return "Archive"
    return "Start here"


def build() -> str:
    groups: dict[str, list[tuple[str, str, str]]] = {}
    for path in docs_markdown():
        if path == DOCS / "README.md" or "archive" in path.parts:
            continue
        body = path.read_text(encoding="utf-8")
        title = title_of(body, path.stem)
        groups.setdefault(section_for(path), []).append((title.casefold(), title, rel(path)))
    order = ["Start here", "Decisions", "Runbooks", "Reference", "Investigations", "Incidents", "Releases"]
    lines: list[str] = []
    for section in order:
        items = sorted(groups.get(section, []))
        if not items:
            continue
        lines.append(f"### {section}")
        lines.append("")
        for _, title, path in items:
            lines.append(f"- [{title}]({path.removeprefix('docs/')})")
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true", help="verify the catalog is current")
    ap.add_argument("--write", action="store_true", help="rewrite the catalog")
    args = ap.parse_args()
    index = DOCS / "README.md"
    text = index.read_text(encoding="utf-8")
    if BEGIN not in text or END not in text:
        raise SystemExit("docs/README.md is missing DOCINDEX markers")
    current = text.split(BEGIN, 1)[1].split(END, 1)[0].strip()
    generated = build().strip()
    if args.write:
        new = text.split(BEGIN, 1)[0] + BEGIN + "\n" + generated + "\n" + END + text.split(END, 1)[1]
        index.write_text(new, encoding="utf-8", newline="\n")
        print(f"wrote {rel(index)}")
        return 0
    if args.check or not args.write:
        if current != generated:
            print("docindex: catalog is stale; run python tools/check/docindex.py --write")
            return 1
        print(f"docindex: OK ({len(generated.splitlines())} lines)")
        return 0
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
