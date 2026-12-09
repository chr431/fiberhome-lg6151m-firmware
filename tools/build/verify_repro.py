#!/usr/bin/env python3
"""Verify bit-for-bit reproducibility across two V5 build output directories.

Host-only. Compares rootfs-*.squashfs, boot-*-unsigned.img (when present), and
sbom.spdx.json between --a and --b, failing closed if any artifact differs or
if no comparable artifacts are found.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def collect_targets(directory: Path) -> dict[str, Path]:
    targets: dict[str, Path] = {}
    for pattern in ("rootfs-*.squashfs", "boot-*-unsigned.img", "sbom.spdx.json"):
        for path in sorted(directory.glob(pattern)):
            if path.is_file():
                targets[path.name] = path
    return targets


def compare_dirs(dir_a: Path, dir_b: Path) -> tuple[bool, list[dict[str, object]], list[str]]:
    a_map = collect_targets(dir_a)
    b_map = collect_targets(dir_b)
    errors: list[str] = []
    rows: list[dict[str, object]] = []
    names = sorted(set(a_map) | set(b_map))
    if not names:
        return False, [], [f"no comparable artifacts found in {dir_a} or {dir_b}"]
    for name in names:
        pa = a_map.get(name)
        pb = b_map.get(name)
        if pa is None or pb is None:
            errors.append(f"{name}: present in {'a' if pa else 'b'} only")
            rows.append({"name": name, "match": False})
            continue
        sa, sb = pa.stat().st_size, pb.stat().st_size
        ha, hb = sha256_file(pa), sha256_file(pb)
        match = (sa == sb and ha == hb)
        if not match:
            errors.append(f"{name}: mismatch (a={ha[:16]}:{sa} B, b={hb[:16]}:{sb} B)")
        rows.append({"name": name, "bytes": sa, "sha256_a": ha, "sha256_b": hb, "match": match})
    return len(errors) == 0, rows, errors


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--a", required=True, type=Path, help="first build output directory")
    ap.add_argument("--b", required=True, type=Path, help="second build output directory")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)

    for label, d in (("--a", args.a), ("--b", args.b)):
        if not d.is_dir():
            print(f"verify_repro: {label} is not a directory: {d}", file=sys.stderr)
            return 2

    ok, rows, errors = compare_dirs(args.a, args.b)
    if args.json:
        print(json.dumps({"ok": ok, "artifacts": rows, "errors": errors}, indent=2))
    else:
        for row in rows:
            if "sha256_a" in row:
                tag = "MATCH" if row["match"] else "DIFF "
                print(f"{tag}  {row['name']}  {row['bytes']} B  {row['sha256_a']}")
        for err in errors:
            print(f"verify_repro: {err}", file=sys.stderr)
        if ok:
            print(f"verify_repro: OK ({len(rows)} artifact(s) bit-for-bit identical)")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
