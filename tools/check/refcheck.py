#!/usr/bin/env python3
"""Refuse a document path named outside docs/ when the tree has no such file.

A document that moves (charter 3.5: a retired one goes to `docs/archive/`)
leaves every mention outside `docs/` behind. `linkcheck` judges Markdown
links, and no gate looked at a path in a source comment, a `note` field, a
Python docstring, a Makefile echo or a `TOOLS.tsv` note. When 46 documents
moved to `docs/archive/` (#22), 42 references outside `docs/` had to be
retargeted by hand.

**What is judged:** a tracked file outside `docs/` that spells a document
path - `docs/<path>.md`, `.tsv` or `.json`, optionally preceded by `./` or
`../` pieces - when that path is not a file in this tree.

**How each file is read**, because a path means different things in different
places:

  * Markdown: inline link targets only, `](docs/<page>.md)` or
    `](<docs/<page>.md>)`. A path in prose is a mention, and a mention explicitly qualified as another branch's - the
    maintenance policy "on branch `release/5.0`" - is not a file here.
    `linkcheck` already owns the links inside `docs/`, so this gate judges
    the Markdown outside it.
  * Python: comments and docstrings only. A string literal is a value the
    code builds - a test's fixture under `mkdtemp` names a file it creates -
    so it is not a reference to this tree.
  * Every other text file: every line (C comments, shell, TSV `note` fields,
    JSON notes, Makefile recipes).

**What is not judged:** a bare file name such as `p1-build.md` (without a
directory it cannot be resolved; the tree spells those as prose), a URL (its
path is not this tree's), binary suffixes, files git does not track, and
`docs/` itself. A shallow clone is not an issue: the set is the worktree git
tracks, not the history.

**Two exceptions**, each the tree's own shape:

  * `releases/baseline/`: a published baseline is pinned by its own
    `SHA256SUMS`; its documents live on `release/5.0`, and editing them would
    break the published digest.
  * `patches/`: a patch message names documents by their `release/5.0` path,
    and the series is kept byte-identical to that branch.

usage: refcheck.py [--root DIR] [--quiet]
"""
from __future__ import annotations

import argparse
import ast
import io
import re
import sys
import tokenize
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import BIN_EXT, ROOT, TrackedSetRefused, tracked_files_or_refuse  # noqa: E402

# A document path with a directory: `docs/...`, `./docs/...`, `../docs/...`.
# The character before it must not continue a word, a path or a URL.
PATH_RE = re.compile(r"(?<![\w/.:-])((?:\.\.?/)*docs/[A-Za-z0-9_./-]+\.(?:md|tsv|json))")
# A Markdown inline link's target: `](docs/<page>.md)` or `](<docs/<page>.md>)`.
LINK_RE = re.compile(r"\]\(\s*<?([^)\s>]+)")

SKIP_EXT = BIN_EXT | {
    ".png", ".jpg", ".jpeg", ".gif", ".pdf", ".woff", ".woff2", ".ico",
    ".pyc", ".pyo", ".ttf", ".otf", ".webp",
}

# The two directories whose documents deliberately live on release/5.0.
EXCEPTIONS = {
    "releases/baseline/":
        "a published baseline is pinned by its own SHA256SUMS and its documents"
        " live on release/5.0",
    "patches/":
        "a patch message names documents by their release/5.0 path; the series"
        " is kept byte-identical to that branch",
}


def exception_for(rel_path: str) -> str | None:
    for prefix, reason in EXCEPTIONS.items():
        if rel_path.startswith(prefix):
            return reason
    return None


def resolve(ref: str, rel_path: str, root: Path) -> Path:
    """A reference starting with `../` or `./` is relative to its file;
    anything else is repository-relative (`docs/...`)."""
    base = (root / rel_path).parent if ref.startswith(("../", "./")) else root
    return (base / ref).resolve()


def python_refs(text: str) -> list[tuple[int, str]]:
    """(line, text) for comments and docstrings only - never a string value."""
    out: list[tuple[int, str]] = []
    try:
        tree = ast.parse(text)
    except SyntaxError:
        tree = None
    if tree is not None:
        for node in ast.walk(tree):
            if not isinstance(node, (ast.Module, ast.FunctionDef, ast.AsyncFunctionDef,
                                     ast.ClassDef)):
                continue
            body = node.body
            if (body and isinstance(body[0], ast.Expr)
                    and isinstance(body[0].value, ast.Constant)
                    and isinstance(body[0].value.value, str)):
                string = body[0].value
                for match in PATH_RE.finditer(string.value):
                    line = string.lineno + string.value[:match.start()].count("\n")
                    out.append((line, match.group(1)))
    try:
        for token in tokenize.generate_tokens(io.StringIO(text).readline):
            if token.type == tokenize.COMMENT:
                for match in PATH_RE.finditer(token.string):
                    out.append((token.start[0], match.group(1)))
    except (tokenize.TokenError, IndentationError):
        pass
    return out


def markdown_refs(text: str) -> list[tuple[int, str]]:
    """(line, target) for inline link targets only."""
    out: list[tuple[int, str]] = []
    for number, line in enumerate(text.splitlines(), 1):
        for link in LINK_RE.finditer(line):
            for match in PATH_RE.finditer(link.group(1)):
                out.append((number, match.group(1)))
    return out


def line_refs(rel_path: str, text: str) -> list[tuple[int, str]]:
    """Every spelled path in a text file, by the file's own convention."""
    if rel_path.endswith(".md"):
        return markdown_refs(text)
    if rel_path.endswith(".py"):
        return python_refs(text)
    out: list[tuple[int, str]] = []
    for number, line in enumerate(text.splitlines(), 1):
        for match in PATH_RE.finditer(line):
            out.append((number, match.group(1)))
    return out


def judge(root: Path) -> tuple[list[str], int]:
    """(findings, paths judged) for every tracked text file outside docs/."""
    try:
        tracked = tracked_files_or_refuse(root)
    except TrackedSetRefused as exc:
        return [str(exc)], 0
    findings: list[str] = []
    judged = 0
    for rel_path in tracked:
        if rel_path == "docs" or rel_path.startswith("docs/"):
            continue
        if exception_for(rel_path):
            continue
        if Path(rel_path).suffix.lower() in SKIP_EXT:
            continue
        path = root / rel_path
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            continue
        for number, ref in line_refs(rel_path, text):
            judged += 1
            if not resolve(ref, rel_path, root).is_file():
                findings.append(f"{rel_path}:{number}: {ref} is not a file in the tree")
    return findings, judged


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    ap.add_argument("--quiet", action="store_true", help="only print failures")
    args = ap.parse_args(argv)
    root = args.root.resolve()
    findings, judged = judge(root)
    if findings:
        for finding in findings:
            print(f"ERROR {finding}")
        print(f"refcheck: FAIL ({len(findings)} findings)")
        return 1
    if not args.quiet:
        print(f"refcheck: OK ({judged} document paths outside docs/ resolve)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
