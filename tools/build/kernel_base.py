#!/usr/bin/env python3
"""kernel_base.py - the kernel's base tree: derived, compared, registered, extracted.

The base is linux-6.18.44 plus the fork's overlaid files and its patches:
the tree `patches/kernel/` applies to. Until ADR-0046 it was one directory
(`/root/v5-kernel`) made by a V4 script that tolerated a failing patch and
deleted every `.rej`, with a board DT and a DTB hook of its own. Nothing in
this repository could remake it, so nothing could prove it.

    python3 tools/build/kernel_base.py derive   --fork <tarball> --kernel <tarball> --out <dir> [--on-failure stop|record]
    python3 tools/build/kernel_base.py compare  --a <tree> --b <tree> --report <json>
    python3 tools/build/kernel_base.py register --tree <dir> --report <json> [--derivation <tsv>] [--archive <file>]
    python3 tools/build/kernel_base.py extract  --to <dir> [--archive <file>]
    python3 tools/build/kernel_base.py verify   --dir <dir>

- `derive` checks both tarballs against sources.lock, extracts the kernel,
  copies the overlays in OpenWrt's order and applies the fork's patches in
  OpenWrt's order, as OpenWrt's own build applies them (`kernel_identity.run_fork_patch`
  says why they are not held to fuzz 0; the series this repository owns is).
  `stop` (the default) removes everything at the first patch that does not
  apply. `record` is for the one-time comparison with the old base only: it
  notes the failure and goes on, as the V4 script did. `derive.json` records
  every patch patch(1) placed by judgement, with its fuzz and offsets.
- `compare` lists every path by mode and digest: only in A, only in B, or
  different.
- `register` refuses until `configs/kernel/base-derivation.tsv` attributes
  every difference, then writes a deterministic archive, its row in
  sources.lock, and the archive under `_local/sources/`.
- `extract` verifies the archive against the lock, unpacks it read-only and
  writes its manifest; `verify` recomputes the whole-tree digest.

Host-only: no device write, no network. Runs in WSL/Linux. A tree this tool
made is the only tree a generation is prepared from.
"""
from __future__ import annotations

import argparse
import datetime as dt
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kernel_identity as ki  # noqa: E402  (the digests and the tables: one owner)

FORK_ROW = "openwrt-mt6990"
KERNEL_ROW = "linux-6.18.44"
# OpenWrt's own order (V4 prep_tree.sh steps 2 and 3): files first, then
# backport, pending, hack, platform.
OVERLAYS = ("target/linux/generic/files", "target/linux/mediatek/files",
            "target/linux/mediatek/files-6.18")
PATCH_SETS = ("target/linux/generic/backport-6.18", "target/linux/generic/pending-6.18",
              "target/linux/generic/hack-6.18", "target/linux/mediatek/patches-6.18")
DERIVATION_HEADER = ("kind", "pattern", "note")
KINDS = ("leftover", "patch-failure", "environment")
ARCHIVE_MEMBER = "base"
# patch(1)'s own words for a hunk it placed by judgement rather than exactly
HUNK = re.compile(r"Hunk #\d+ succeeded at \d+(?: \(offset (-?\d+) lines\))?(?: with fuzz (\d))?\.")


class BaseError(RuntimeError):
    """A refusal: nothing is left behind that could be mistaken for a tree."""


def say(message: str) -> None:
    print(f"kernel_base: {message}", file=sys.stderr, flush=True)


def lock_row(repo: Path, name: str) -> list[str]:
    for row in ki.lock_rows(repo, "sources.lock", ki.SOURCES_HEADER):
        if row[0] == name:
            return row
    raise BaseError(f"sources.lock has no row {name}")


def top_level(directory: Path) -> Path:
    entries = [p for p in directory.iterdir() if p.name != "pax_global_header"]
    if len(entries) != 1 or not entries[0].is_dir():
        raise BaseError(f"{directory} does not hold exactly one top-level directory")
    return entries[0]


def derive(repo: Path, fork: Path, kernel: Path, out: Path, on_failure: str, report_dir: Path) -> int:
    for path, name in ((kernel, KERNEL_ROW), (fork, FORK_ROW)):
        if not path.is_file():
            raise BaseError(f"no tarball {path}")
        got, want = ki.sha256_file(path), lock_row(repo, name)[3]
        if got != want:
            raise BaseError(f"{path.name} is {got[:16]}, sources.lock pins {want[:16]}:"
                            " not the locked tarball")
    out = out.resolve()
    if out.exists():
        raise BaseError(f"{out} exists: derive into a new directory")
    scratch = out.parent / (out.name + ".partial")
    if scratch.exists():
        raise BaseError(f"{scratch} is in the way: an earlier derive did not finish;"
                        " remove it by hand")
    out.parent.mkdir(parents=True, exist_ok=True)
    scratch.mkdir()
    applied, failures, notes = 0, [], {}
    try:
        for tarball, into in ((kernel, "kernel"), (fork, "fork")):
            (scratch / into).mkdir()
            subprocess.run(["tar", "-xf", str(tarball), "-C", str(scratch / into)], check=True)
        tree = top_level(scratch / "kernel")
        fork_root = top_level(scratch / "fork")
        for rel in OVERLAYS:
            if not (fork_root / rel).is_dir():
                raise BaseError(f"the fork tarball has no {rel}: not the pinned layout")
            subprocess.run(["cp", "-a", str(fork_root / rel) + "/.", str(tree)], check=True)
        for rel in PATCH_SETS:
            for patch_file in sorted((fork_root / rel).glob("*.patch")):
                result = ki.run_fork_patch(tree, patch_file)
                fuzz = [int(m.group(2)) for m in HUNK.finditer(result.stdout) if m.group(2)]
                offset = [m.group(1) for m in HUNK.finditer(result.stdout) if m.group(1)]
                if fuzz or offset:
                    notes[patch_file.name] = {"fuzz_hunks": len(fuzz), "max_fuzz": max(fuzz, default=0),
                                              "offset_hunks": len(offset)}
                if result.returncode == 0:
                    applied += 1
                    continue
                detail = (result.stdout + result.stderr).strip().splitlines()
                if on_failure == "stop":
                    raise BaseError(f"{patch_file.name} ({rel}) does not apply: "
                                    + " | ".join(line.strip() for line in detail[-3:]))
                say(f"PATCH FAILED [{rel}]: {patch_file.name}")
                failures.append(f"PATCH FAILED [{rel}]: {patch_file.name}\n" + "\n".join(detail[:8]))
        # what the V4 script did next, and for the same reason: patch(1) leaves
        # an .orig beside a file it changed by judgement (measured 2026-11-29:
        # one, drivers/net/pcs/Kconfig.orig) and a .rej beside a hunk it
        # refused. Neither is source.
        leftovers = [left for pattern in ("*.rej", "*.orig") for left in tree.rglob(pattern)]
        if failures:
            report_dir.mkdir(parents=True, exist_ok=True)
            (report_dir / "patch-failures.txt").write_text("\n".join(failures) + "\n", encoding="utf-8")
        for left in leftovers:
            left.unlink()
        tree.rename(out)
    except (BaseError, subprocess.CalledProcessError, OSError) as exc:
        raise BaseError(str(exc)) from exc
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    report_dir.mkdir(parents=True, exist_ok=True)
    report = {"schema": "v5.base-derive.v1", "fork": str(fork), "kernel": str(kernel), "out": str(out),
              "on_failure": on_failure, "applied": applied, "failed": len(failures),
              "fuzz_hunks": sum(note["fuzz_hunks"] for note in notes.values()),
              "max_fuzz": max((note["max_fuzz"] for note in notes.values()), default=0),
              "offset_hunks": sum(note["offset_hunks"] for note in notes.values()),
              "patches": notes, "patch_leftovers_removed": len(leftovers)}
    (report_dir / "derive.json").write_text(json.dumps(report, indent=1, sort_keys=True) + "\n",
                                            encoding="utf-8")
    print(f"kernel_base: OK derived {out.name}: {applied} fork patch(es) applied, {len(failures)} failed"
          f" ({on_failure}); {report['fuzz_hunks']} hunk(s) in"
          f" {sum(1 for note in notes.values() if note['fuzz_hunks'])} patch(es) placed with fuzz"
          f" (max {report['max_fuzz']}), {report['offset_hunks']} with an offset,"
          f" {len(leftovers)} .orig/.rej removed; report"
          f" {report_dir / 'derive.json'}; tree {out}")
    return 0


def entry(path: Path, root: Path) -> tuple[str, str]:
    rel = path.relative_to(root).as_posix()
    mode = path.lstat().st_mode & 0o7777
    if path.is_symlink():
        return rel, f"l{mode:04o} {hashlib.sha256(os.readlink(path).encode()).hexdigest()}"
    if path.is_dir():
        return rel, f"d{mode:04o} -"
    return rel, f"f{mode:04o} {ki.sha256_file(path)}"


def listing(tree: Path) -> dict[str, str]:
    paths = [Path(dirpath) / name
             for dirpath, _dirnames, filenames in os.walk(tree, followlinks=False)
             for name in _dirnames + filenames]
    with ThreadPoolExecutor(max_workers=min(32, (os.cpu_count() or 2) * 4)) as pool:
        return dict(pool.map(lambda path: entry(path, tree), paths))


def compare_report(a: Path, b: Path) -> dict:
    left, right = listing(a), listing(b)
    report = {"schema": "v5.base-compare.v1", "a": str(a), "b": str(b), "entries": [len(left), len(right)]}
    for key, paths in (("only_a", set(left) - set(right)), ("only_b", set(right) - set(left)),
                       ("differs", [p for p in set(left) & set(right) if left[p] != right[p]])):
        report[key] = sorted(paths)
    report["total"] = len(report["only_a"]) + len(report["only_b"]) + len(report["differs"])
    return report


def attribute(report: dict, rows: list[list[str]]) -> list[tuple[str, str]]:
    """One kind per difference. Refuses a path with no row or two, and a row nothing matches, together."""
    differences = report["only_a"] + report["only_b"] + report["differs"]
    hits = {path: [row[0] for row in rows if fnmatch.fnmatchcase(path, row[1])] for path in differences}
    none = [path for path, found in hits.items() if not found]
    many = [path for path, found in hits.items() if len(found) > 1]
    stale = [row for row in rows if not any(fnmatch.fnmatchcase(path, row[1]) for path in differences)]
    if none or many or stale:
        problems = [f"{len(none)} difference(s) no row matches: {' '.join(none[:5])}" if none else "",
                    f"{len(many)} difference(s) more than one row matches: {' '.join(many[:5])}" if many else "",
                    f"{len(stale)} row(s) match no difference: {' '.join(row[1] for row in stale)}" if stale else ""]
        raise BaseError("; ".join(text for text in problems if text)
                        + " - every difference gets exactly one row, and every row a difference")
    return sorted((path, found[0]) for path, found in hits.items())


def make_archive(tree: Path, archive: Path) -> None:
    """Sorted names, owner 0, mtime 0: the same tree gives the same bytes."""
    archive.parent.mkdir(parents=True, exist_ok=True)
    partial = archive.with_name(archive.name + ".partial")
    if partial.exists():
        partial.unlink()
    tar = subprocess.Popen(
        ["tar", "--sort=name", "--owner=0", "--group=0", "--numeric-owner", "--mtime=@0",
         "--format=gnu", "--transform", f"s,^{tree.name},{ARCHIVE_MEMBER},",
         "-cf", "-", "-C", str(tree.parent), tree.name], stdout=subprocess.PIPE)
    zstd = subprocess.run(["zstd", "-q", "-f", "-3", "-T0", "-o", str(partial)], stdin=tar.stdout)
    tar.stdout.close()
    if tar.wait() != 0 or zstd.returncode != 0:
        partial.unlink(missing_ok=True)
        raise BaseError("tar or zstd failed while writing the archive")
    partial.rename(archive)


def register(repo: Path, tree: Path, report_path: Path, derivation: Path, archive: Path) -> int:
    if not tree.is_dir():
        raise BaseError(f"no tree {tree}")
    report = json.loads(report_path.read_text(encoding="utf-8"))
    if Path(report["a"]).resolve() != tree:
        raise BaseError(f"the report compares {report['a']}, not {tree}: compare this tree first")
    rows = ki.read_tsv_rows(derivation, header=DERIVATION_HEADER)
    for row in rows:
        if row[0] not in KINDS:
            raise BaseError(f"{derivation.name}: kind {row[0]!r} is not one of {', '.join(KINDS)}"
                            f" ({row[1]})")
    matched = attribute(report, rows)
    if archive.exists():
        raise BaseError(f"{archive} exists: the registered base is immutable;"
                        " a different base is a different row")
    fork = lock_row(repo, FORK_ROW)
    lock = repo / "sources.lock"
    if any(row[0] == ki.BASE_ROW for row in ki.lock_rows(repo, "sources.lock", ki.SOURCES_HEADER)):
        raise BaseError(f"sources.lock already has a row {ki.BASE_ROW}: the registered base is immutable")
    make_archive(tree, archive)
    digest = ki.sha256_file(archive)
    note = ("derived archive, not a download: linux-6.18.44 plus this fork's overlaid files and"
            " patches, by tools/build/kernel_base.py derive from the two rows above;"
            f" {report['total']} difference(s) against the lab tree of 2026-11-01, each attributed in"
            f" {ki.BASE_DERIVATION}")
    row = [ki.BASE_ROW, fork[1], f"linux-6.18.44+{fork[2]}", digest, fork[4], note]
    for cell in row:
        if "\t" in cell or "\n" in cell:
            raise BaseError("a sources.lock cell carries a tab or a newline")
    lock.write_text(lock.read_text(encoding="utf-8").rstrip("\n") + "\n" + "\t".join(row) + "\n",
                    encoding="utf-8", newline="\n")
    print(f"kernel_base: OK registered {ki.BASE_ROW}: {archive.name} sha256 {digest[:16]}..., "
          f"{report['entries'][0]} entries, {len(matched)} difference(s) attributed; row in sources.lock")
    return 0


def read_only(tree: Path) -> None:
    for dirpath, dirnames, filenames in os.walk(tree):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            if not path.is_symlink():
                os.chmod(path, path.lstat().st_mode & ~0o222)


def extract(repo: Path, to: Path, archive: Path) -> int:
    want = lock_row(repo, ki.BASE_ROW)[3]
    got = ki.sha256_file(archive)
    if got != want:
        raise BaseError(f"{archive.name} is {got[:16]}, sources.lock pins {want[:16]}")
    to = to.resolve()
    if to.exists():
        raise BaseError(f"{to} exists: extract into a new directory")
    to.parent.mkdir(parents=True, exist_ok=True)
    to.mkdir()
    zstd = subprocess.Popen(["zstd", "-dc", str(archive)], stdout=subprocess.PIPE)
    try:
        subprocess.run(["tar", "-x", "--strip-components=1", "-C", str(to)],
                       stdin=zstd.stdout, check=True)
    except subprocess.CalledProcessError as exc:
        shutil.rmtree(to, ignore_errors=True)
        raise BaseError(f"tar failed while reading the archive: {exc}") from exc
    finally:
        zstd.stdout.close()
    if zstd.wait() != 0:
        shutil.rmtree(to, ignore_errors=True)
        raise BaseError("zstd failed while reading the archive")
    read_only(to)
    digest, entries = ki.tree_digest(to)
    manifest = {"schema": "v5.tree.v1", "role": "base", "base": want, "archive": archive.name,
                "tree_digest": digest, "entries": entries,
                "extracted": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")}
    manifest_path = to / ki.TREE_MANIFEST
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.chmod(manifest_path, 0o444)
    print(f"kernel_base: OK extracted {to.name}: base {want[:16]}..., {entries} entries,"
          f" tree digest {digest[:16]}..., read-only")
    return 0


def verify(directory: Path) -> int:
    manifest_path = directory / ki.TREE_MANIFEST
    if not manifest_path.is_file():
        raise BaseError(f"{directory} has no {ki.TREE_MANIFEST}: not an extracted base")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("role") != "base":
        raise BaseError(f"{directory} is a {manifest.get('role')} tree, not the base")
    digest, entries = ki.tree_digest(directory)
    if digest != manifest["tree_digest"]:
        raise BaseError(f"{directory} differs from its manifest ({entries} entries now,"
                        f" {manifest['entries']} registered): extract it again, never repair it")
    print(f"kernel_base: OK {directory} is the registered base ({digest[:16]}..., {entries} entries)")
    return 0


def make_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo", type=Path, default=ki.ROOT,
                    help="the repository (default: the one this tool is in)")
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("derive", help="derive the base from the two pinned tarballs")
    p.add_argument("--fork", type=Path, required=True)
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--on-failure", choices=("stop", "record"), default="stop")
    p.add_argument("--report-dir", type=Path, help="where record mode writes patch-failures.txt"
                    " (default: beside --out)")
    p = sub.add_parser("compare", help="list what two trees differ by")
    p.add_argument("--a", type=Path, required=True, help="the derived tree")
    p.add_argument("--b", type=Path, required=True, help="the tree it is compared with")
    p.add_argument("--report", type=Path, required=True)
    p = sub.add_parser("register", help="archive the tree and write its sources.lock row")
    p.add_argument("--tree", type=Path, required=True)
    p.add_argument("--report", type=Path, required=True)
    p.add_argument("--derivation", type=Path, default=Path(ki.BASE_DERIVATION))
    p.add_argument("--archive", type=Path, help=f"default {ki.BASE_ARCHIVE} under the repository")
    p = sub.add_parser("extract", help="unpack the registered base, read-only")
    p.add_argument("--to", type=Path, required=True)
    p.add_argument("--archive", type=Path)
    p = sub.add_parser("verify", help="recompute a base tree's digest")
    p.add_argument("--dir", type=Path, required=True)
    return ap


def main(argv: list[str] | None = None) -> int:
    args = make_parser().parse_args(argv)
    repo = args.repo.resolve()
    archive = getattr(args, "archive", None) or repo / ki.BASE_ARCHIVE
    try:
        if args.command == "derive":
            report_dir = args.report_dir or args.out.resolve().parent
            return derive(repo, args.fork, args.kernel, args.out, args.on_failure, report_dir)
        if args.command == "compare":
            report = compare_report(args.a.resolve(), args.b.resolve())
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8")
            print(f"kernel_base: {report['total']} difference(s), a = {report['a']}, b = {report['b']}:"
                  f" {len(report['only_a'])} only in a, {len(report['only_b'])} only in b,"
                  f" {len(report['differs'])} differ; report {args.report}")
            return 0
        if args.command == "register":
            derivation = args.derivation if args.derivation.is_absolute() else repo / args.derivation
            return register(repo, args.tree.resolve(), args.report, derivation, archive)
        if args.command == "extract":
            return extract(repo, args.to, archive)
        return verify(args.dir.resolve())
    except (BaseError, ki.IdentityError) as exc:
        say(f"FAIL {exc}")
        return 1
    except (OSError, ValueError, KeyError, IndexError, subprocess.CalledProcessError) as exc:
        say(f"FAIL {type(exc).__name__}: {exc}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
