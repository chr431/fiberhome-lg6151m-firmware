#!/usr/bin/env python3
"""Repository hygiene: tracked size, binary extensions, untracked files."""
from __future__ import annotations

import argparse
import json
import subprocess
from pathlib import Path

from _common import BIN_EXT, ROOT, TrackedSetRefused, tracked_files_or_refuse


def git(args: list[str]) -> str:
    try:
        return subprocess.check_output(["git", "-C", str(ROOT)] + args, text=True, errors="replace", stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return ""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    args = ap.parse_args()
    try:
        tracked = tracked_files_or_refuse()
    except TrackedSetRefused as exc:
        print(f"hygiene: FAIL {exc}")
        return 1
    large = []
    binary = []
    for rel in tracked:
        path = ROOT / rel
        try:
            size = path.stat().st_size
        except OSError:
            continue
        if size > 10 * 1024 * 1024:
            large.append((rel, size))
        if path.suffix.lower() in BIN_EXT:
            binary.append(rel)
    untracked = [l for l in git(["status", "--porcelain"]).splitlines() if l.startswith("??")]
    report = {
        "tracked": len(tracked),
        "large": large,
        "binary": binary,
        "untracked": untracked,
    }
    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2))
    else:
        print(f"hygiene: {len(tracked)} tracked files, {len(large)} >10MB, {len(binary)} binary extensions, {len(untracked)} untracked")
        for rel, size in large:
            print(f"  LARGE {rel} {size}")
        for rel in binary:
            print(f"  BINARY {rel}")
    if large or binary:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
