#!/usr/bin/env python3
"""Record and check the V6 cross toolchain's identity (ADR-0066 decision 2).

The base tree builds its own toolchain under `staging_dir/toolchain-<target>_
gcc-<gcc>_musl`, and that directory name was the only place the compiler which
produced an image was recorded (ADR-0066 finding 5). This tool reads the
identity from the prepared tree - the directory name, the gcc and musl versions
from its `info.mk`, the binutils version from its cross `ld` - and records it in
`toolchain.lock`, where `openwrt/scripts/v6_build_fast.sh` takes the directory
from and `tools/check/v6_pin_check.py` refuses it when absent. Nothing is typed
by hand.

  v6_toolchain_identity.py --build-root DIR --print   what the tree says (default)
  v6_toolchain_identity.py --build-root DIR --write   record it in the lock
  v6_toolchain_identity.py --build-root DIR --check   refuse a difference
  v6_toolchain_identity.py --dir-name                 the lock alone, no tree

Exit 2 when the tree cannot answer: no `staging_dir`, no `toolchain-*`
directory, more than one (an ambiguous identity), or an `info.mk` without the
versions this row set records.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LOCK = Path("toolchain.lock")
HEADER = ("name", "version", "source", "sha256", "notes")
DIR_ROW = "v6-toolchain-dir"
ROWS = (DIR_ROW, "v6-gcc", "v6-binutils", "v6-musl")
NOTES = {
    DIR_ROW: "the directory the V6 build takes its cross compiler from; read from here, never embedded (ADR-0066 decision 2)",
    "v6-gcc": "the V6 cross compiler; written from the prepared tree by this tool, refused when absent by tools/check/v6_pin_check.py",
    "v6-binutils": "the V6 cross linker, written and refused the same way",
    "v6-musl": "the V6 C library, written and refused the same way",
}


class Refusal(RuntimeError):
    """The tree cannot answer: no toolchain directory, or no version in it."""


def toolchain_dir(root: Path) -> Path:
    """The tree's one `staging_dir/toolchain-*` directory."""
    staging = root / "staging_dir"
    if not staging.is_dir():
        raise Refusal("%s has no staging_dir: prepare the tree first "
                      "(openwrt/scripts/v6_prepare_tree.sh)" % root)
    found = sorted(p for p in staging.iterdir() if p.is_dir() and p.name.startswith("toolchain-"))
    if not found:
        raise Refusal("%s holds no toolchain-* directory: the tree was never built" % staging)
    if len(found) > 1:
        raise Refusal("%s holds %d toolchain directories (%s): the identity is ambiguous"
                      % (staging, len(found), ", ".join(p.name for p in found)))
    return found[0]


def read_info(directory: Path) -> dict[str, str]:
    path = directory / "info.mk"
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise Refusal("%s: cannot read it: %s" % (path, exc.strerror or exc)) from exc
    info: dict[str, str] = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep:
            info[key.strip()] = value.strip()
    return info


def read_binutils(directory: Path, cross: str) -> str:
    """The version line of the tree's own cross linker."""
    exe = directory / "bin" / (cross + "ld")
    if not exe.is_file():
        raise Refusal("%s: no cross linker there" % exe)
    try:
        out = subprocess.run([str(exe), "--version"], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError) as exc:
        raise Refusal("%s: cannot run it: %s" % (exe, exc)) from exc
    if out.returncode != 0 or not out.stdout.strip():
        raise Refusal("%s --version failed: %s" % (exe, (out.stderr or "").strip()))
    words = out.stdout.splitlines()[0].split()
    return words[-1] if words else ""


def identity(root: Path) -> list[tuple[str, str, str]]:
    """(name, version, source) for each row, read from the tree."""
    directory = toolchain_dir(root)
    info = read_info(directory)
    gcc = info.get("GCC_VERSION", "")
    musl = info.get("LIBC_VERSION", "")
    cross = info.get("TARGET_CROSS", "")
    for label, value in (("GCC_VERSION", gcc), ("LIBC_VERSION", musl), ("TARGET_CROSS", cross)):
        if not value:
            raise Refusal("%s: info.mk carries no %s" % (directory / "info.mk", label))
    rel = "staging_dir/%s" % directory.name
    return [
        (DIR_ROW, directory.name, rel),
        ("v6-gcc", gcc, "%s/info.mk (GCC_VERSION)" % rel),
        ("v6-binutils", read_binutils(directory, cross), "%s/bin/%sld --version" % (rel, cross)),
        ("v6-musl", musl, "%s/info.mk (LIBC_VERSION)" % rel),
    ]


def read_lock(path: Path) -> tuple[str, list[list[str]]]:
    """The header line and every data row, in file order."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise Refusal("%s: cannot read it: %s" % (path, exc.strerror or exc)) from exc
    lines = [line for line in text.splitlines() if line.strip()]
    if not lines:
        raise Refusal("%s: empty" % path)
    if tuple(lines[0].split("\t")) != HEADER:
        raise Refusal("%s: header must be %s, got %s" % (path, "\t".join(HEADER), lines[0]))
    return lines[0], [line.split("\t") for line in lines[1:]]


def lock_values(path: Path) -> dict[str, str]:
    """name -> version for every row of the lock."""
    _, rows = read_lock(path)
    return {row[0]: row[1] for row in rows if len(row) > 1}


def write_rows(path: Path, rows: list[tuple[str, str, str]]) -> None:
    """Replace this tool's rows in place, keeping every other row and its order."""
    header, existing = read_lock(path)
    wanted = {name: (name, version, source, "-", NOTES[name]) for name, version, source in rows}
    out = [header]
    written: set[str] = set()
    for cells in existing:
        name = cells[0] if cells else ""
        if name in wanted:
            out.append("\t".join(wanted[name]))
            written.add(name)
        else:
            out.append("\t".join(cells))
    for name, _version, _source in rows:
        if name not in written:
            out.append("\t".join(wanted[name]))
    path.write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")


def compare(path: Path, rows: list[tuple[str, str, str]]) -> list[str]:
    """Every difference between the lock and the tree."""
    try:
        have = lock_values(path)
    except Refusal as exc:
        return [str(exc)]
    findings: list[str] = []
    for name, version, _source in rows:
        if name not in have:
            findings.append("%s: no %s row: the V6 toolchain identity is not recorded" % (path.name, name))
        elif have[name] != version:
            findings.append("%s: %s is %r, the tree builds %r" % (path.name, name, have[name], version))
    return findings


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-root", type=Path,
                    default=Path(os.environ["OWRT_DIR"]) if os.environ.get("OWRT_DIR") else None,
                    help="the prepared tree (default: $OWRT_DIR)")
    ap.add_argument("--lock", type=Path, default=ROOT / LOCK, help="the lock to read or write")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--print", dest="show", action="store_true", help="what the tree says (default)")
    mode.add_argument("--write", action="store_true", help="record it in the lock")
    mode.add_argument("--check", action="store_true", help="refuse a difference")
    mode.add_argument("--dir-name", action="store_true", help="the lock's v6-toolchain-dir, no tree needed")
    args = ap.parse_args(argv)

    if args.dir_name:
        try:
            value = lock_values(args.lock).get(DIR_ROW, "")
        except Refusal as exc:
            sys.stderr.write("v6_toolchain_identity: %s\n" % exc)
            return 2
        if not value:
            sys.stderr.write("v6_toolchain_identity: %s has no %s row: record one with "
                             "--build-root <tree> --write\n" % (args.lock, DIR_ROW))
            return 2
        print(value)
        return 0

    if args.build_root is None:
        sys.stderr.write("v6_toolchain_identity: pass --build-root <prepared tree> (or set OWRT_DIR)\n")
        return 2
    try:
        rows = identity(args.build_root)
    except Refusal as exc:
        sys.stderr.write("v6_toolchain_identity: %s\n" % exc)
        return 2

    if args.write:
        write_rows(args.lock, rows)
        print("v6_toolchain_identity: recorded %d rows in %s" % (len(rows), args.lock))
        return 0
    if args.check:
        findings = compare(args.lock, rows)
        if findings:
            for item in findings:
                sys.stderr.write("v6_toolchain_identity: FAIL: %s\n" % item)
            return 1
        print("v6_toolchain_identity: OK (%s, %s)" % (rows[0][1], rows[1][1]))
        return 0
    for name, version, source in rows:
        print("%s\t%s\t%s" % (name, version, source))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
