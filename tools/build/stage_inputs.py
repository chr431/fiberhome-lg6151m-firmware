#!/usr/bin/env python3
"""Stage pinned build inputs from sources.lock into their build locations.

The build scripts read a few inputs from fixed _local paths that are not git
trees: the signed regulatory database, the Dropbear source tree. This tool
owns the mapping, so a clean build does not depend on a previous workstation's
unpacked directory.

Every tarball is verified against its sources.lock SHA-256 before it is
unpacked; every staged file with a known digest is verified after.
"""
from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ROOT / "_local" / "sources"

# row name -> (destination, required files -> sha256 or None)
INPUTS = {
    "wireless-regdb-2026.09.03": (
        "_local/sources/regdb/wireless-regdb-2026.09.03",
        {
            "regulatory.db": "7e236caecd939c8ec98be4870bf30422f28ffef2565a38aaaa2d9ddabd0c2641",
            "regulatory.db.p7s": "50332f0db09b8bcc719235ec4985c27377f2cc2f42abb7b5dcf951866c5a888a",
        },
    ),
    "dropbear-2026.91": (
        "_local/build/dropbear-2026.91",
        {"configure": None},
    ),
}


class StageError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def lock_row(repo: Path, name: str) -> tuple[str, str]:
    path = repo / "sources.lock"
    with path.open(encoding="utf-8", newline="") as fh:
        header = fh.readline().rstrip("\n").split("\t")
        for line in fh:
            cells = line.rstrip("\n").split("\t")
            if len(cells) == len(header) and cells[0] == name:
                return cells[1], cells[3]
    raise StageError(f"sources.lock has no row {name!r}")


def download(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(dest.suffix + ".part")
    with urllib.request.urlopen(url, timeout=120) as src, tmp.open("wb") as out:
        shutil.copyfileobj(src, out)
    tmp.replace(dest)


def extract(tarball: Path, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="v5-stage-", dir=str(dest.parent)) as td:
        work = Path(td)
        with tarfile.open(tarball) as tar:
            try:
                tar.extractall(work, filter="data")
            except TypeError:  # Python < 3.12
                tar.extractall(work)
        roots = [p for p in work.iterdir() if p.is_dir()]
        if len(roots) != 1:
            raise StageError(f"{tarball.name}: expected one top-level directory, found {len(roots)}")
        if dest.exists():
            shutil.rmtree(dest)
        shutil.move(str(roots[0]), str(dest))


def verify(dest: Path, required: dict[str, str | None]) -> None:
    for rel, digest in required.items():
        path = dest / rel
        if not path.is_file():
            raise StageError(f"staged input is missing {path}")
        if digest and sha256(path) != digest:
            raise StageError(f"{path}: sha256 is not the source pin")


def stage(repo: Path, name: str, keep: bool = False) -> str:
    if name not in INPUTS:
        raise StageError(f"no staging rule for {name!r} (known: {', '.join(sorted(INPUTS))})")
    dest_rel, required = INPUTS[name]
    dest = repo / dest_rel
    if keep and dest.is_dir():
        verify(dest, required)
        return f"kept {dest_rel}"
    url, digest = lock_row(repo, name)
    tarball = SOURCES / Path(urlparse(url).path).name
    if not tarball.is_file():
        download(url, tarball)
    if sha256(tarball) != digest:
        raise StageError(f"{tarball}: sha256 is not the sources.lock pin")
    extract(tarball, dest)
    verify(dest, required)
    return f"staged {dest_rel}"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo", type=Path, default=ROOT)
    ap.add_argument("--row", action="append", default=[], help="sources.lock row (default: all)")
    ap.add_argument("--keep", action="store_true", help="verify and keep an existing staged tree")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args(argv)
    if args.list:
        for name in sorted(INPUTS):
            print(name, "->", INPUTS[name][0])
        return 0
    names = args.row or sorted(INPUTS)
    try:
        for name in names:
            print(stage(args.repo, name, keep=args.keep))
    except StageError as exc:
        print(f"stage_inputs: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
