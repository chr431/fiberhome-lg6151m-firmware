#!/usr/bin/env python3
"""Check relative Markdown links and reject absolute/line-number references.

A link into `_local/` is rejected too: nothing there is tracked (AGENTS.md
section 2), so the link is dead for everyone but the machine that wrote it, and
CI proved it - two docs had linked their evidence and the gate had never run on
a clone without it.
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path
from urllib.parse import unquote

from _common import ROOT, rel

LINK_RE = re.compile(r"\[[^\]]*\]\(([^)]+)\)")
EVIDENCE = ROOT / "_local"


def inside_local(path: Path) -> bool:
    """True when a resolved link lands in _local/, which git never carries."""
    try:
        path.relative_to(EVIDENCE)
    except ValueError:
        return False
    return True
ABS_WIN = re.compile(r"\b[A-Za-z]:[\\/]")
LINE_REF = re.compile(r"\b[\w./-]+\.md:\d+\b")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--quiet", action="store_true", help="only print failures")
    args = ap.parse_args()
    errors: list[str] = []
    external = 0
    checked = 0
    files = [ROOT / "README.md", ROOT / "AGENTS.md", ROOT / "CHANGELOG.md"]
    files += sorted((ROOT / "docs").rglob("*.md"))
    for path in files:
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        if ABS_WIN.search(text):
            errors.append(f"{rel(path)}: absolute Windows path")
        for m in LINE_REF.finditer(text):
            errors.append(f"{rel(path)}: line-number reference {m.group(0)}")
        for raw in LINK_RE.findall(text):
            target = raw.strip().strip("<>").split(" ", 1)[0]
            if not target or target.startswith(("#", "http://", "https://", "mailto:", "{{")):
                if target.startswith(("http://", "https://")):
                    external += 1
                continue
            if target.startswith("/"):
                errors.append(f"{rel(path)}: absolute link {target}")
                continue
            clean = unquote(target.split("#", 1)[0])
            if not clean:
                continue
            checked += 1
            resolved = (path.parent / clean).resolve()
            if inside_local(resolved):
                errors.append(
                    f"{rel(path)}: link into _local/ (never tracked): name the "
                    f"evidence in code instead of linking it - {target}")
                continue
            if not resolved.exists():
                errors.append(f"{rel(path)}: missing link target {target}")
    if errors:
        for error in errors:
            print(f"ERROR {error}")
        print(f"linkcheck: FAIL ({len(errors)} errors)")
        return 1
    if not args.quiet:
        print(f"linkcheck: OK ({checked} relative links, {external} external links not fetched)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
