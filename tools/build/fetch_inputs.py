#!/usr/bin/env python3
"""Fetch and install every declared build input a clone needs.

Three classes have owners but no single fetch path:

  sources   sources.lock rows that are plain tarballs (OpenSSL, Lua, BusyBox...)
  toolchain the musl cross compiler in toolchain.lock
  baseline  the published onboarding package: base rootfs, MTK-signed p25,
            the prebuilt WiFi set and the mt7996 firmware (baseline_publish.py)

stage_inputs.py still owns the two trees whose layout it knows (Dropbear,
wireless-regdb); --stage runs it. Everything is hash-checked before it lands.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))
import stage_inputs  # noqa: E402

SCHEMA = "v5.baseline.v1"
NAMESPACE = "v5-release"
SIGNERS = ROOT / "docs" / "reference" / "release_allowed_signers"
ARCHIVE_SUFFIXES = (".tar.gz", ".tgz", ".tar.xz", ".tar.bz2", ".tar.zst")
LINUX_FIRMWARE_COMMIT = "dcf330c88b44b9ab3748323a03e4cbb4501843ec"
LINUX_FIRMWARE_BASE = (
    f"https://gitlab.com/kernel-firmware/linux-firmware/-/raw/{LINUX_FIRMWARE_COMMIT}/mediatek/mt7996"
)


class FetchError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def download(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(dest.suffix + ".part")
    with urllib.request.urlopen(url, timeout=180) as src, tmp.open("wb") as out:
        shutil.copyfileobj(src, out)
    tmp.replace(dest)


def verify_manifest(directory: Path, no_signature: bool) -> dict:
    path = directory / "manifest.json"
    if not path.is_file():
        raise FetchError("%s: no manifest.json" % directory)
    manifest = json.loads(path.read_text(encoding="utf-8"))
    if manifest.get("schema") != SCHEMA:
        raise FetchError("%s: schema %r is not %s" % (path, manifest.get("schema"), SCHEMA))
    sig = directory / "manifest.json.sig"
    if sig.is_file() and not no_signature:
        res = subprocess.run(["ssh-keygen", "-Y", "verify", "-f", str(SIGNERS),
                              "-I", "release@v5", "-n", NAMESPACE, "-s", str(sig)],
                             stdin=path.open("rb"), capture_output=True, text=True)
        if res.returncode != 0:
            raise FetchError("%s: signature does not verify: %s"
                             % (sig, (res.stderr or res.stdout).strip()))
    elif not sig.is_file() and not no_signature:
        print("fetch_inputs: warning: %s has no manifest.json.sig" % directory,
              file=sys.stderr)
    for entry in manifest.get("entries", []):
        for key in ("file", "dest", "bytes", "sha256"):
            if key not in entry:
                raise FetchError("%s: entry lacks %s" % (path, key))
    return manifest


def install_baseline(directory: Path, repo: Path, force: bool,
                     no_signature: bool) -> int:
    manifest = verify_manifest(directory, no_signature)
    installed = 0
    for entry in manifest["entries"]:
        src = directory / entry["file"]
        if not src.is_file():
            raise FetchError("%s: missing" % src)
        if src.stat().st_size != int(entry["bytes"]) or sha256(src) != entry["sha256"]:
            raise FetchError("%s: does not match the manifest" % src)
        dest = repo / entry["dest"]
        if dest.exists() or dest.is_symlink():
            if dest.is_file() and not dest.is_symlink() and sha256(dest) == entry["sha256"]:
                print("keep    %s" % entry["dest"])
                continue
            if not force:
                raise FetchError("%s exists and differs (use --force)" % dest)
            if dest.is_dir() and not dest.is_symlink():
                shutil.rmtree(dest)
            else:
                dest.unlink()
        dest.parent.mkdir(parents=True, exist_ok=True)
        tmp = dest.with_name(dest.name + ".part")
        shutil.copyfile(src, tmp)
        os.chmod(tmp, int(entry.get("mode", "0644"), 8))
        tmp.replace(dest)
        if sha256(dest) != entry["sha256"]:
            raise FetchError("%s: installed copy does not hash" % dest)
        print("install %s" % entry["dest"])
        installed += 1
    print("fetch_inputs: baseline %s, %d installed, %d kept"
          % (manifest.get("id", "?"), installed, len(manifest["entries"]) - installed))
    return 0


def extract(tarball: Path, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tarball) as tar:
        # The musl.cc toolchain carries absolute symlinks to its own libc
        # (aarch64-linux-musl/lib/ld-musl-aarch64.so.1); data_filter refuses
        # them. The tarball's sha256 is the toolchain.lock pin, checked above.
        try:
            tar.extractall(dest.parent, filter="fully_trusted")
        except TypeError:
            tar.extractall(dest.parent)


def fetch_toolchain(repo: Path, name: str, force: bool) -> int:
    row = None
    with (repo / "toolchain.lock").open(encoding="utf-8", newline="") as fh:
        header = fh.readline().rstrip("\n").split("\t")
        for line in fh:
            cells = line.rstrip("\n").split("\t")
            if len(cells) == len(header) and cells[0] == name:
                row = dict(zip(header, cells))
                break
    if row is None:
        raise FetchError("toolchain.lock has no row %r" % name)
    url = row["source"]
    if not url.startswith("http"):
        raise FetchError("%s: source is not a URL (%r)" % (name, url))
    digest = row["sha256"]
    if len(digest) != 64:
        raise FetchError("%s: sha256 is not pinned" % name)
    dest = repo / "_local" / "toolchains" / name
    prefix = ("aarch64-linux-musl-gcc" if name == "aarch64-linux-musl-cross"
              else name + "-gcc")
    gcc = dest / "bin" / prefix
    sysroot = dest / "aarch64-linux-musl" / "include" / "stdio.h"
    # A previous extraction can abort on the toolchain's absolute libc symlink
    # after writing bin/gcc but before the sysroot: gcc alone is not a complete
    # toolchain, and "keep" made that partial tree permanent.
    if gcc.is_file() and sysroot.is_file() and not force:
        print("keep    _local/toolchains/%s" % name)
        return 0
    cache = repo / "_local" / "sources" / "toolchains" / Path(urlparse(url).path).name
    if not cache.is_file():
        print("fetch   %s" % url)
        download(url, cache)
    if sha256(cache) != digest:
        raise FetchError("%s: sha256 is not the toolchain.lock pin" % cache)
    if dest.exists() or dest.is_symlink():
        if dest.is_dir() and not dest.is_symlink():
            shutil.rmtree(dest)
        else:
            dest.unlink()
    print("extract %s -> %s" % (cache.name, dest))
    extract(cache, dest)
    if not gcc.is_file():
        raise FetchError("%s: no %s after extract" % (cache, gcc))
    print("install _local/toolchains/%s" % name)
    return 0


# The default image builds OpenSSL and Lua from source; the other rows are
# kernel/OpenWrt/package tarballs a kernel stage or a rebuild route stages.
DEFAULT_SOURCES = {"openssl-3.5.9", "lua-5.4.9"}


def fetch_sources(repo: Path, force: bool, everything: bool = False) -> int:
    count = 0
    with (repo / "sources.lock").open(encoding="utf-8", newline="") as fh:
        header = fh.readline().rstrip("\n").split("\t")
        rows = [dict(zip(header, line.rstrip("\n").split("\t")))
                for line in fh if line.strip()]
    for row in rows:
        if not everything and row["name"] not in DEFAULT_SOURCES:
            continue
        url = row["url"]
        path = urlparse(url).path
        if not path.endswith(ARCHIVE_SUFFIXES):
            continue
        digest = row["sha256"]
        if len(digest) != 64:
            print("skip    %s (no sha256 pin)" % row["name"])
            continue
        # two build scripts own a fixed path under _local/work; everything
        # else lands in the generic pins directory
        special = {
            "openssl-3.5.9": "_local/work/source-built/source-pins/openssl-3.5.9.tar.gz",
            "lua-5.4.9": "_local/work/source-built/source-pins/lua-5.4.9.tar.gz",
        }
        dest = repo / special.get(row["name"],
                                 "_local/sources/pins/" + row["name"] + Path(path).suffix)
        if dest.is_file() and not force:
            if sha256(dest) == digest:
                continue
        if not dest.is_file() or force:
            print("fetch   %s" % url)
            download(url, dest)
        if sha256(dest) != digest:
            raise FetchError("%s: sha256 is not the sources.lock pin" % dest)
        count += 1
    print("fetch_inputs: %d source tarball(s) pinned under _local/sources/pins" % count)
    return 0


def stage(repo: Path) -> int:
    return stage_inputs.main(["--repo", str(repo)])


def fetch_firmware(repo: Path, force: bool = False, base_url: str = LINUX_FIRMWARE_BASE,
                   fetcher=download) -> int:
    """Fetch redistributable mt7992_*.bin blobs from pinned linux-firmware commit."""
    inv = repo / "packages" / "p4-firmware-inventory.tsv"
    if not inv.is_file():
        raise FetchError("missing firmware inventory: %s" % inv)
    with inv.open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh, delimiter="\t"))
    dest_dir = repo / "_local" / "firmware" / "mt7996-upstream"
    dest_dir.mkdir(parents=True, exist_ok=True)
    fetched = 0
    kept = 0
    for row in rows:
        if row.get("redistributable") != "yes":
            raise FetchError("%s: not marked redistributable=yes" % row.get("name"))
        name = Path(row["path"]).name
        expected_bytes = int(row["bytes"])
        expected_sha = row["sha256"]
        dest = dest_dir / name
        if dest.is_file() and not force:
            if dest.stat().st_size == expected_bytes and sha256(dest) == expected_sha:
                kept += 1
                continue
        url = f"{base_url.rstrip('/')}/{name}"
        tmp = dest.with_name(dest.name + ".part")
        if tmp.exists():
            tmp.unlink()
        try:
            print("fetch   %s" % url)
            fetcher(url, tmp)
            if tmp.stat().st_size != expected_bytes or sha256(tmp) != expected_sha:
                raise FetchError("%s: downloaded bytes/sha256 do not match %s" % (name, inv.name))
            tmp.replace(dest)
        except Exception:
            if tmp.exists():
                tmp.unlink()
            raise
        fetched += 1
    print("fetch_inputs: firmware %d fetched, %d kept under _local/firmware/mt7996-upstream"
          % (fetched, kept))
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo", type=Path, default=ROOT)
    ap.add_argument("--baseline", action="append", default=[],
                    help="published baseline directory (or its manifest.json)")
    ap.add_argument("--toolchain", action="store_true",
                    help="fetch aarch64-linux-musl-cross from toolchain.lock")
    ap.add_argument("--toolchain-name", default="aarch64-linux-musl-cross")
    ap.add_argument("--sources", action="store_true",
                    help="download the source tarballs the default image builds "
                         "(OpenSSL, Lua)")
    ap.add_argument("--sources-all", action="store_true",
                    help="download every plain-tarball row in sources.lock")
    ap.add_argument("--firmware", action="store_true",
                    help="fetch redistributable mt7992_*.bin from pinned linux-firmware")
    ap.add_argument("--stage", action="store_true",
                    help="stage Dropbear and wireless-regdb trees")
    ap.add_argument("--from-zero", action="store_true",
                    help="fetch everything needed for a from-zero build (no baseline)")
    ap.add_argument("--all", action="store_true",
                    help="baseline + toolchain + sources + stage (or --from-zero)")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--no-signature", action="store_true",
                    help="install an unsigned baseline (tests only)")
    args = ap.parse_args(argv)
    if args.from_zero:
        args.toolchain = args.sources_all = args.stage = args.firmware = True
    if args.all:
        args.toolchain = args.sources = args.stage = True
        if not args.baseline and not args.from_zero:
            print("fetch_inputs: --all needs --baseline <dir> (see releases/baseline/) or --from-zero",
                  file=sys.stderr)
            return 2
    try:
        for item in args.baseline:
            path = Path(item)
            if path.name == "manifest.json":
                path = path.parent
            if not path.is_absolute():
                path = args.repo / path
            install_baseline(path, args.repo, args.force, args.no_signature)
        if args.toolchain:
            fetch_toolchain(args.repo, args.toolchain_name, args.force)
        if args.sources or args.sources_all:
            fetch_sources(args.repo, args.force, args.sources_all)
        if args.firmware:
            fetch_firmware(args.repo, args.force)
        if args.stage:
            rc = stage(args.repo)
            if rc != 0:
                return rc
    except (FetchError, stage_inputs.StageError) as exc:
        print("fetch_inputs: %s" % exc, file=sys.stderr)
        return 2
    if not any((args.baseline, args.toolchain, args.sources, args.sources_all, args.firmware, args.stage)):
        ap.print_help()
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
