#!/usr/bin/env python3
"""Freeze docs/archive/: the tree must equal the manifest of its content hashes.

`docs/archive/` is where a retired document goes, and a document that moved
there is a record - it is not edited again (docs/charter.md 3.5). This gate
turns that rule into a refusal path instead of a memory:

  * `tools/check/archive_freeze.tsv` lists every file under `docs/archive/`
    with the SHA-256 of its content. The manifest lives outside the archive
    because a tree cannot contain its own hash.
  * The gate is red when the tree and the manifest disagree in either
    direction: a file added, removed or edited without the manifest, or a
    manifest row whose file is gone - or that names a path outside the
    archive. It is green when the two agree, and says how many files it pins.

A change to the archive is not forbidden; it must be deliberate and visible.
`--update` rewrites the manifest and prints its diff, so the pull request that
changes the archive carries the changed hashes and a reviewer reads them.

`docs/archive/README.md` is exempt by exact name, not by pattern: it states the
directory's semantics - what belongs here, and where the authoritative copy
lives - so it is the one file under the archive that may change without
pinning itself. Nothing else is exempt.

The hash is taken over LF-normalised bytes, so a Windows checkout with
`core.autocrlf=true` hashes the same content as a Linux one. `.gitattributes`
already forces LF; this is the belt to that brace.

usage: archive_freeze.py [--update] [--root DIR]
"""
from __future__ import annotations

import argparse
import difflib
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, read_tsv_rows  # noqa: E402

ARCHIVE = "docs/archive"
MANIFEST = "tools/check/archive_freeze.tsv"
HEADER = ("sha256", "path")

# The archive's one non-record: it explains the directory, so it must be
# editable without re-pinning itself. The value is the reason a reader needs.
EXEMPT = {"docs/archive/README.md": "states the directory's semantics, not a retired record"}

COMMENT = [
    "# The frozen content of docs/archive/: one row per file, sha256 then path.",
    "# Regenerate in the pull request that changes the archive, and read the",
    "# diff as that change's record:",
    "#   python3 tools/check/archive_freeze.py --update",
    "# docs/archive/README.md is exempt by name (it states the directory's",
    "# semantics, not a record). The hash reads CRLF as LF, so a checkout with",
    "# core.autocrlf=true hashes what a Linux one does.",
]


def digest(raw: bytes) -> str:
    """SHA-256 of the content, with CRLF read as LF: a checkout is not a change."""
    return hashlib.sha256(raw.replace(b"\r\n", b"\n")).hexdigest()


def frozen(root: Path) -> dict[str, str]:
    """Every file under docs/archive/, path -> digest, the exempt one left out."""
    out: dict[str, str] = {}
    base = root / ARCHIVE
    if not base.is_dir():
        return out
    for path in sorted(base.rglob("*")):
        if not path.is_file():
            continue
        name = path.relative_to(root).as_posix()
        if name in EXEMPT:
            continue
        out[name] = digest(path.read_bytes())
    return out


def pinned(root: Path) -> dict[str, str]:
    """The manifest's rows, path -> digest."""
    out: dict[str, str] = {}
    for cells in read_tsv_rows(root / MANIFEST, HEADER):
        if len(cells) != 2:
            raise ValueError("%s: a row is <sha256> <path>, got %r"
                             % (MANIFEST, "\t".join(cells)))
        sha, name = cells
        out[name] = sha
    return out


def compare(root: Path, have: dict[str, str]) -> list[str]:
    """Every way the tree and the manifest disagree."""
    try:
        want = pinned(root)
    except FileNotFoundError:
        return ["%s: missing - run python3 tools/check/archive_freeze.py --update" % MANIFEST]
    except (OSError, ValueError) as exc:
        return ["%s: %s" % (MANIFEST, exc)]
    out = ["%s: pinned by %s but outside %s/" % (name, MANIFEST, ARCHIVE)
           for name in sorted(want) if not name.startswith(ARCHIVE + "/")]
    inside = {name: sha for name, sha in want.items() if name.startswith(ARCHIVE + "/")}
    for name in sorted(set(inside) - set(have)):
        out.append("%s: in %s but not in the tree (removed without --update?)"
                   % (name, MANIFEST))
    for name in sorted(set(have) - set(inside)):
        out.append("%s: in the tree but not in %s (added without --update?)"
                   % (name, MANIFEST))
    for name in sorted(set(have) & set(inside)):
        if have[name] != inside[name]:
            out.append("%s: content changed (%s -> %s); --update records it"
                       % (name, inside[name][:12], have[name][:12]))
    return out


def rows(pins: dict[str, str]) -> list[str]:
    """The manifest's data lines, sorted by path so the diff stays readable."""
    return ["\t".join(HEADER)] + ["%s\t%s" % (sha, name) for name, sha in sorted(pins.items())]


def check(root: Path) -> int:
    have = frozen(root)
    problems = compare(root, have)
    if problems:
        for problem in problems:
            print("archive_freeze: FAIL %s" % problem)
        return 1
    print("archive_freeze: OK (%d files pinned)" % len(have))
    return 0


def update(root: Path) -> int:
    """Rewrite the manifest from the tree; the printed diff is the change's record."""
    have = frozen(root)
    try:
        before = rows(pinned(root))
    except (OSError, ValueError):
        before = []
    path = root / MANIFEST
    path.parent.mkdir(parents=True, exist_ok=True)
    after = rows(have)
    path.write_text("\n".join(COMMENT + after) + "\n", encoding="utf-8", newline="\n")
    for line in difflib.unified_diff(before, after, fromfile=MANIFEST, tofile=MANIFEST,
                                     lineterm=""):
        print(line)
    print("archive_freeze: %d files pinned in %s" % (len(have), MANIFEST))
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--update", action="store_true",
                    help="regenerate the manifest from the tree and print its diff")
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    args = ap.parse_args(argv)
    root = args.root.resolve()
    return update(root) if args.update else check(root)


if __name__ == "__main__":
    raise SystemExit(main())
