#!/usr/bin/env python3
"""Validate the four-fold p26 boot gate.

Read-only. Accepts an extracted rootfs directory or a squashfs image. The
image path must be a regular file; device block nodes are intentionally not
accepted by this host-side tool. The on-device raw-shell path is covered by
the recovery runbook.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

GATE = {
    "rcs": "etc/init.d/rcS",
    "passwd": "etc/passwd",
    "shadow": "etc/shadow",
    "s98_glob": "etc/rc.d/S98",
    "s99_absent": "etc/rc.d/S99zmtk_boot_done",
}


def read_dir(root: Path, rel: str) -> bytes | None:
    path = root / rel
    if not path.is_file():
        return None
    return path.read_bytes()


def list_dir(root: Path, rel: str) -> list[str]:
    path = root / rel
    if not path.is_dir():
        return []
    return [p.name for p in path.iterdir()]


def unsquashfs_list(image: Path) -> list[str]:
    proc = subprocess.run(
        ["unsquashfs", "-no-progress", "-ll", str(image)],
        capture_output=True, text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip() or proc.stdout.strip() or "unsquashfs -ll failed")
    names = []
    for line in proc.stdout.splitlines():
        match = re.search(r"squashfs-root/(\S+)", line)
        if match:
            names.append(match.group(1).rstrip("/"))
    return names


def unsquashfs_cat(image: Path, rel: str) -> bytes | None:
    proc = subprocess.run(
        ["unsquashfs", "-no-progress", "-cat", str(image), rel],
        capture_output=True,
    )
    if proc.returncode != 0:
        return None
    return proc.stdout


def collect(root: Path | None, image: Path | None) -> tuple[dict[str, bytes | None], list[str], list[str]]:
    if root is not None:
        files = {
            "rcs": read_dir(root, GATE["rcs"]),
            "passwd": read_dir(root, GATE["passwd"]),
            "shadow": read_dir(root, GATE["shadow"]),
        }
        rcd = list_dir(root, "etc/rc.d")
        return files, rcd, []
    assert image is not None
    names = unsquashfs_list(image)
    rcd = [Path(n).name for n in names if n.startswith("etc/rc.d/")]
    files = {
        "rcs": unsquashfs_cat(image, GATE["rcs"]) if GATE["rcs"] in names else None,
        "passwd": unsquashfs_cat(image, GATE["passwd"]) if GATE["passwd"] in names else None,
        "shadow": unsquashfs_cat(image, GATE["shadow"]) if GATE["shadow"] in names else None,
    }
    return files, rcd, names


def has_toor(data: bytes | None) -> bool:
    if data is None:
        return False
    return re.search(rb"(?m)^toor:", data) is not None


def evaluate(files: dict[str, bytes | None], rcd: list[str], names: list[str]) -> dict[str, object]:
    checks = {
        "rcs": files["rcs"] is not None,
        "toor_passwd": has_toor(files["passwd"]),
        "toor_shadow": has_toor(files["shadow"]),
        "s98": any(name.startswith("S98") for name in rcd),
        "s99_absent": not any(name == "S99zmtk_boot_done" for name in rcd),
    }
    return {"checks": checks, "pass": all(checks.values()), "rc_d": sorted(rcd)}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path)
    ap.add_argument("--image", type=Path)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()
    if bool(args.root) == bool(args.image):
        ap.error("choose exactly one of --root or --image")
    if args.image and not args.image.is_file():
        ap.error("--image must be a regular file (block devices are not accepted)")
    try:
        files, rcd, names = collect(args.root, args.image)
    except (OSError, RuntimeError) as exc:
        print(f"p26_gate: ERROR {exc}", file=sys.stderr)
        return 2
    result = evaluate(files, rcd, names)
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        for key, value in result["checks"].items():
            print(f"{'PASS' if value else 'FAIL'} {key}")
        print("p26_gate: " + ("PASS" if result["pass"] else "FAIL"))
    return 0 if result["pass"] else 4


if __name__ == "__main__":
    raise SystemExit(main())
