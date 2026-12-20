#!/usr/bin/env python3
"""Minimal living-documentation gate.

Enforces UTF-8 without BOM, LF-only line endings, trailing newline, ASCII
filenames, no YAML front matter, and English `# Title` headings across root
and `docs/` Markdown files (localized `README.<lang>.md` exempt from language).
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

from _common import DOCS, ROOT, TITLE_RE, has_front_matter

CJK_RE = re.compile(r"[\u4e00-\u9fff]")
LOCALIZED_README_RE = re.compile(r"^README\.[A-Za-z0-9-]+\.md$")
MAX_CJK_RATIO = 0.05


def target_files(root: Path = ROOT) -> list[Path]:
    files = [
        p for p in (
            root / "README.md",
            root / "README.zh-CN.md",
            root / "AGENTS.md",
            root / "CONTRIBUTING.md",
            root / "COMPATIBILITY.md",
            root / "SECURITY.md",
            root / "CHANGELOG.md",
        )
        if p.is_file()
    ]
    docs_dir = root / "docs"
    if docs_dir.is_dir():
        files.extend(sorted(docs_dir.rglob("*.md")))
    return files


def check_file(path: Path, root: Path = ROOT) -> list[str]:
    name = path.relative_to(root).as_posix()
    raw = path.read_bytes()
    out: list[str] = []
    if not name.isascii():
        out.append(f"{name}: non-ASCII path")
    if raw.startswith(b"\xef\xbb\xbf"):
        out.append(f"{name}: UTF-8 BOM is forbidden")
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        return [f"{name}: not valid UTF-8"]
    if b"\r" in raw:
        out.append(f"{name}: CRLF/CR line endings are forbidden (use LF)")
    if raw and not raw.endswith(b"\n"):
        out.append(f"{name}: missing trailing newline")
    if name.startswith("docs/") and has_front_matter(text):
        out.append(f"{name}: YAML front matter is forbidden")
    if name.startswith("docs/") and not TITLE_RE.search(text):
        out.append(f"{name}: missing top-level '# Title'")
    if not LOCALIZED_README_RE.match(path.name):
        m = TITLE_RE.search(text)
        if m and CJK_RE.search(m.group(1)):
            out.append(f"{name}: title must be English/ASCII")
        if text and (len(CJK_RE.findall(text)) / len(text)) >= MAX_CJK_RATIO:
            out.append(f"{name}: CJK ratio exceeds {MAX_CJK_RATIO:.0%}")
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=ROOT)
    args = ap.parse_args(argv)
    root = args.root.resolve()
    files = target_files(root)
    if not (root / DOCS.name).is_dir():
        print("doccheck: FAIL missing docs/")
        return 1
    errors: list[str] = []
    for path in files:
        errors.extend(check_file(path, root))
    if errors:
        for err in errors:
            print(f"ERROR {err}")
        print(f"doccheck: FAIL ({len(errors)} errors)")
        return 1
    print(f"doccheck: OK ({len(files)} docs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
