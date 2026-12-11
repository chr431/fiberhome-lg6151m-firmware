#!/usr/bin/env python3
"""Refuse a second copy of an overlay source, or a registry row with no source.

Two rules, both about `openwrt/target/`:

1. Every tracked file under `openwrt/target/` is either the registry
   (`overlay.tsv`) or a file a registry row names as its `file:` source. A
   patch, a DTS or a `VERSION` that is a second copy of a tracked source has
   no row that names it, so it is refused here.
2. Every registry row has four cells, a non-empty path, kind, source and
   reason, and a source this tool can resolve: a `file:` that exists, a
   `lock:` row in `sources.lock` or `openwrt/feeds.lock`, a known
   `derived:` value, or a non-empty `pattern:`. A row that cannot be read is
   refused, not skipped.

Owner: `openwrt/target/overlay.tsv` owns the rows; this tool owns the
refusal. It reads the registry, the two lock files and the files the rows
name, and nothing else.
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, tracked_files  # noqa: E402

TARGET = Path("openwrt") / "target"
REGISTRY = TARGET / "overlay.tsv"
HEADER = ("path", "kind", "source", "reason")
LOCK_FILES = (Path("sources.lock"), Path("openwrt") / "feeds.lock")
DERIVED = {
    "version-from-pin",
    "feeds-conf",
    "feeds-from-lock",
    "defconfig-from-seed",
    "prune-empty",
}


class Refusal(RuntimeError):
    """A file the rules cannot even be applied to: missing, empty, no header."""


def data_rows(root: Path, rel: Path, header: tuple[str, ...]) -> list[tuple[int, list[str]]]:
    path = root / rel
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise Refusal("%s: cannot read it: %s" % (rel.as_posix(), exc.strerror or exc))
    rows = [(number, line.split("\t"))
            for number, line in enumerate(text.splitlines(), 1)
            if line.strip() and not line.startswith("#")]
    if not rows:
        raise Refusal("%s: empty: it declares no %s row" % (rel.as_posix(), header[0]))
    number, first = rows[0]
    if tuple(first) != header:
        raise Refusal("%s:%d: header must be %s, got %s"
                      % (rel.as_posix(), number, "\t".join(header), "\t".join(first)))
    return rows[1:]


def target_files(root: Path) -> list[str]:
    """The tracked files under openwrt/target/, or a walk when git cannot tell."""
    files = [name for name in tracked_files(root) if name.startswith(TARGET.as_posix() + "/")]
    if files:
        return files
    base = root / TARGET
    if not base.is_dir():
        return []
    return sorted(path.relative_to(root).as_posix() for path in base.rglob("*") if path.is_file())


def lock_names(root: Path) -> set[str]:
    names: set[str] = set()
    for rel in LOCK_FILES:
        path = root / rel
        if not path.is_file():
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            if line.strip() and not line.startswith("#"):
                names.add(line.split("\t", 1)[0])
    return names


def source_problem(root: Path, source: str, locks: set[str]) -> str:
    if source.startswith("file:"):
        rel = source[5:]
        if not rel:
            return "the file: source is empty"
        if not (root / rel).is_file():
            return "no such file: %s" % rel
        return ""
    if source.startswith("lock:"):
        name = source[5:]
        if not name:
            return "the lock: source is empty"
        if name not in locks:
            return "no lock row named %s" % name
        return ""
    if source.startswith("derived:"):
        derived = source[8:]
        if derived not in DERIVED:
            return "not a known derived value: %r" % derived
        return ""
    if source.startswith("pattern:"):
        if not source[8:].strip():
            return "the pattern: source is empty"
        return ""
    return "not a source form this tool knows: %r" % source


def check_registry(root: Path, errors: list[str]) -> tuple[set[str], int]:
    try:
        rows = data_rows(root, REGISTRY, HEADER)
    except Refusal as exc:
        errors.append(str(exc))
        return set(), 0
    locks = lock_names(root)
    named: set[str] = set()
    for number, cells in rows:
        if len(cells) != len(HEADER):
            errors.append("%s:%d: malformed row: %d fields, a row has %d"
                          % (REGISTRY.as_posix(), number, len(cells), len(HEADER)))
            continue
        path, kind, source, reason = cells
        for label, value in (("path", path), ("kind", kind), ("source", source), ("reason", reason)):
            if not value.strip():
                errors.append("%s:%d: %s is empty" % (REGISTRY.as_posix(), number, label))
        if not source.strip():
            continue
        problem = source_problem(root, source, locks)
        if problem:
            errors.append("%s:%d: %s: %s" % (REGISTRY.as_posix(), number, source, problem))
        if source.startswith("file:"):
            named.add(source[5:].replace("\\", "/"))
    return named, len(rows)


def check_target(root: Path, named: set[str], errors: list[str]) -> list[str]:
    files = target_files(root)
    for name in files:
        if name == REGISTRY.as_posix():
            continue
        if name not in named:
            errors.append("%s: this file has no row in %s naming it as a source"
                          % (name, REGISTRY.as_posix()))
    return files


def check(root: Path) -> int:
    errors: list[str] = []
    named, rows = check_registry(root, errors)
    files = check_target(root, named, errors)
    if errors:
        for error in errors:
            print("ERROR v6_single_source_check: " + error)
        print("v6_single_source_check: FAIL (%d errors)" % len(errors))
        return 1
    print("v6_single_source_check: OK (%d rows, %d files under openwrt/target)"
          % (rows, len(files)))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    args = ap.parse_args()
    return check(args.root.resolve())


if __name__ == "__main__":
    raise SystemExit(main())
