#!/usr/bin/env python3
"""Check relative Markdown links and reject absolute paths, line refs, and `_local/` links."""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
from urllib.parse import unquote

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT  # noqa: E402

LINK_RE = re.compile(r"\[[^\]]*\]\(([^)]+)\)")
ABS_WIN = re.compile(r"\b[A-Za-z]:[\\/]")
LINE_REF = re.compile(r"\b[\w./-]+\.md:\d+\b")


def rel_to(path: Path, root: Path) -> str:
    try:
        return path.relative_to(root).as_posix()
    except ValueError:
        return path.as_posix()


def inside_local(path: Path, root: Path) -> bool:
    try:
        path.relative_to(root / "_local")
    except ValueError:
        return False
    return True


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--quiet", action="store_true", help="only print failures")
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    args = ap.parse_args(argv)
    root = args.root.resolve()
    errors: list[str] = []
    external = 0
    checked = 0
    files = [
        p for p in (
            root / "README.md",
            root / "README.zh-CN.md",
            root / "AGENTS.md",
            root / "CONTRIBUTING.md",
            root / "COMPATIBILITY.md",
            root / "SECURITY.md",
            root / "CHANGELOG.md",
            root / "src" / "README.md",
            root / "packages" / "README.md",
        )
        if p.is_file()
    ]
    if (root / "docs").is_dir():
        files += sorted((root / "docs").rglob("*.md"))
    for path in files:
        text = path.read_text(encoding="utf-8")
        if ABS_WIN.search(text):
            errors.append(f"{rel_to(path, root)}: absolute Windows path")
        for m in LINE_REF.finditer(text):
            errors.append(f"{rel_to(path, root)}: line-number reference {m.group(0)}")
        for raw in LINK_RE.findall(text):
            target = raw.strip().strip("<>").split(" ", 1)[0]
            if not target or target.startswith(("#", "http://", "https://", "mailto:", "{{")):
                if target.startswith(("http://", "https://")):
                    external += 1
                continue
            if target.startswith("/"):
                errors.append(f"{rel_to(path, root)}: absolute link {target}")
                continue
            clean = unquote(target.split("#", 1)[0])
            if not clean:
                continue
            checked += 1
            resolved = (path.parent / clean).resolve()
            if inside_local(resolved, root):
                errors.append(f"{rel_to(path, root)}: link into _local/ (never tracked): {target}")
                continue
            if not resolved.exists():
                errors.append(f"{rel_to(path, root)}: broken link -> {target}")
    if errors:
        for err in errors:
            print(f"ERROR {err}")
        print(f"linkcheck: FAIL ({len(errors)} errors)")
        return 1
    if not args.quiet:
        print(f"linkcheck: OK ({checked} internal links, {external} external skipped)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
