#!/usr/bin/env python3
"""Assemble the P1 minimal V5 rootfs tree and optional squashfs.

This tool never downloads, compiles, or touches a device. It copies a
prebuilt BusyBox and prebuilt v5state/v5logd into the overlay, creates applet
symlinks, checks the 128 MiB budget, and writes a manifest.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LIMIT = 128 * 1024 * 1024
MARGIN = 0.10


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def read_applets(path: Path) -> list[str]:
    out = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        name = raw.strip()
        if not name or name.startswith("#"):
            continue
        if "/" in name or name in {".", ".."}:
            raise ValueError(f"invalid applet name {name!r}")
        out.append(name)
    if len(out) < 400:
        raise ValueError(f"only {len(out)} applets; full-function policy needs >=400")
    return sorted(set(out))


def install_busybox(out: Path, binary: Path, applets: list[str]) -> None:
    bin_dir = out / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    target = bin_dir / "busybox"
    shutil.copy2(binary, target)
    target.chmod(0o755)
    for name in applets:
        if name == "busybox":
            continue
        link = bin_dir / name
        if link.exists() or link.is_symlink():
            link.unlink()
        link.symlink_to("busybox")
    sbin = out / "sbin"
    sbin.mkdir(parents=True, exist_ok=True)
    init = sbin / "init"
    if init.exists() or init.is_symlink():
        init.unlink()
    init.symlink_to("../bin/busybox")


def install_service(out: Path, source: Path, name: str) -> None:
    dst = out / "usr" / "sbin" / name
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, dst)
    dst.chmod(0o755)


def tree_size(out: Path) -> tuple[int, int]:
    total = 0
    count = 0
    for path in out.rglob("*"):
        if path.is_file() and not path.is_symlink():
            total += path.stat().st_size
            count += 1
    return total, count


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--busybox", required=True, type=Path)
    ap.add_argument("--applet-list", required=True, type=Path)
    ap.add_argument("--v5state", required=True, type=Path)
    ap.add_argument("--v5logd", required=True, type=Path)
    ap.add_argument("--overlay", type=Path, default=ROOT / "rootfs")
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--profile", choices=["dev", "prod"], default="dev")
    ap.add_argument("--squashfs", type=Path, help="optional output .squashfs")
    ap.add_argument("--max-bytes", type=int, default=DEFAULT_LIMIT)
    ap.add_argument("--force", action="store_true", help="replace an existing output tree")
    args = ap.parse_args()

    for path in [args.busybox, args.applet_list, args.v5state, args.v5logd, args.overlay]:
        if not path.exists():
            ap.error(f"missing input: {path}")
    if args.out.exists():
        if not args.force:
            ap.error(f"output exists: {args.out} (use --force)")
        shutil.rmtree(args.out)
    applets = read_applets(args.applet_list)
    shutil.copytree(args.overlay, args.out)
    install_busybox(args.out, args.busybox, applets)
    install_service(args.out, args.v5state, "v5state")
    install_service(args.out, args.v5logd, "v5logd")
    (args.out / "etc" / "v5" / "profile").write_text(args.profile + "\n", encoding="utf-8")
    for script in (args.out / "etc" / "init.d").glob("*"):
        script.chmod(0o755)
    for script in (args.out / "etc" / "rc.d").glob("S*"):
        script.chmod(0o755)
    # Kernel init= can point at /init (lab DTB) or /etc/preinit (stock DTB).
    # Both shims must be executable even when the overlay is copied from a
    # Windows checkout that did not preserve the mode bit.
    for rel in ("init", "etc/preinit"):
        path = args.out / rel
        if path.is_file():
            path.chmod(0o755)

    used, files = tree_size(args.out)
    limit = args.max_bytes
    if used > int(limit * (1 - MARGIN)):
        print(f"rootfs budget: {used} bytes exceeds 90% of {limit}", file=sys.stderr)
        return 1
    manifest = {
        "schema": "v5.rootfs.p1",
        "profile": args.profile,
        "created_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "files": files,
        "bytes": used,
        "limit_bytes": limit,
        "margin_bytes": limit - used,
        "applets": len(applets),
        "inputs": {
            "busybox": {"sha256": sha256(args.busybox), "path": str(args.busybox)},
            "v5state": {"sha256": sha256(args.v5state), "path": str(args.v5state)},
            "v5logd": {"sha256": sha256(args.v5logd), "path": str(args.v5logd)},
        },
    }
    (args.out / "etc" / "v5" / "build.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    if args.squashfs:
        args.squashfs.parent.mkdir(parents=True, exist_ok=True)
        proc = subprocess.run(
            ["mksquashfs", str(args.out), str(args.squashfs), "-noappend", "-comp", "xz", "-b", "131072"],
            capture_output=True, text=True,
        )
        if proc.returncode != 0:
            print(proc.stdout, file=sys.stderr)
            print(proc.stderr, file=sys.stderr)
            return proc.returncode
        ssize = args.squashfs.stat().st_size
        manifest["squashfs"] = {"path": str(args.squashfs), "bytes": ssize, "sha256": sha256(args.squashfs)}
        if ssize > int(limit * (1 - MARGIN)):
            print(f"squashfs budget: {ssize} bytes exceeds 90% of {limit}", file=sys.stderr)
            return 1
    print(json.dumps(manifest, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
