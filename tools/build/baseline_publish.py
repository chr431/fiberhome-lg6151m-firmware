#!/usr/bin/env python3
"""Publish the onboarding baseline: base rootfs, signed boot, WiFi set, firmware.

A clone cannot build a bootable image without two artifacts this repository
does not build from nothing: a base rootfs and an MTK-signed p25. It also
cannot rebuild hostapd/nft/the five WiFi modules without a kernel tree and a
hostap.git checkout. Those four classes are published here, hash-pinned, with
one manifest that fetch_inputs.py --baseline installs into _local/.

The binaries stay out of git (releases/baseline/*/files/ is ignored); the
manifest, its signature and SHA256SUMS are text and are committed. Publishing
is a local act: this tool writes the package, it never uploads it.
"""
from __future__ import annotations

import argparse
import csv
import datetime as dt
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))
import wifi_overlay  # noqa: E402

SCHEMA = "v5.baseline.v1"
NAMESPACE = "v5-release"
DEFAULT_KEY = "_local/keys/release_ed25519"
DEFAULT_SIGNERS = "docs/reference/release_allowed_signers"


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


class PublishError(RuntimeError):
    pass


def firmware_rows(repo: Path) -> list[dict]:
    path = repo / "packages" / "p4-firmware-inventory.tsv"
    with path.open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh, delimiter="\t"))
    wanted = [r for r in rows
              if str(r.get("path", "")).startswith("/lib/firmware/mediatek/mt7996/")]
    if not wanted:
        raise PublishError("p4-firmware-inventory.tsv has no mt7996 rows")
    return wanted


def add(entries: list[dict], src: Path, dest: str, *, license: str,
        origin: str, mode: str = "0644", expect: str = "", file_name: str = "") -> None:
    if not src.is_file():
        raise PublishError("missing input: %s" % src)
    digest = sha256(src)
    if expect and digest != expect:
        raise PublishError("%s: sha256 %s is not the expected %s" % (src, digest, expect))
    entries.append({
        "file": "files/" + (file_name or src.name),
        "dest": dest,
        "bytes": src.stat().st_size,
        "sha256": digest,
        "mode": mode,
        "license": license,
        "origin": origin,
        "_src": str(src),
    })


def build_entries(repo: Path, args) -> tuple[list[dict], dict]:
    entries: list[dict] = []
    add(entries, Path(args.base_image), "_local/baseline/base.squashfs",
        license="GPL-2.0 AND MIT (V5 image; see NOTICE and sources.lock)",
        origin="V5 base rootfs %s" % args.base_version)
    boot = Path(args.boot)
    add(entries, boot, "_local/baseline/" + boot.name,
        license="GPL-2.0 (kernel) with the device signing chain",
        origin="MTK-signed boot image, generation %s" % args.generation)
    for dest, (src, size, digest) in sorted(wifi_overlay.BINARIES.items()):
        path = repo / src
        if path.stat().st_size != size or sha256(path) != digest:
            raise PublishError("%s: content does not match wifi_overlay.py" % src)
        add(entries, path, src,
            license="GPL-2.0 (kernel modules) / BSD-3-Clause (hostapd) / GPL-2.0-or-later (nftables)",
            origin="source-built WiFi set, pinned by wifi_overlay.py",
            mode="0755" if "/sbin/" in dest else "0644", expect=digest,
            file_name=dest.rsplit("/", 1)[-1])
    for row in firmware_rows(repo):
        name = str(row["name"])
        path = repo / "_local" / "firmware" / "mt7996-upstream" / (name + ".bin")
        add(entries, path, "_local/firmware/mt7996-upstream/" + name + ".bin",
            license=str(row.get("license", "unknown")),
            origin="%s (redistributable=%s)" % (row.get("origin", ""),
                                                row.get("redistributable", "")),
            expect=str(row["sha256"]))
    return entries, {"base_version": args.base_version, "generation": args.generation}


def sign_manifest(manifest: Path, key: Path, signers: Path) -> Path:
    sig = manifest.with_name(manifest.name + ".sig")
    if sig.exists():
        sig.unlink()
    res = subprocess.run(["ssh-keygen", "-Y", "sign", "-f", str(key),
                          "-n", NAMESPACE, str(manifest)], capture_output=True, text=True)
    if res.returncode != 0:
        raise PublishError("signing failed: " + (res.stderr or res.stdout).strip())
    with manifest.open("rb") as fh:
        res = subprocess.run(["ssh-keygen", "-Y", "verify", "-f", str(signers),
                              "-I", "release@v5", "-n", NAMESPACE, "-s", str(sig)],
                             stdin=fh, capture_output=True, text=True)
    if res.returncode != 0:
        raise PublishError("signature does not verify: " + (res.stderr or res.stdout).strip())
    return sig


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo", type=Path, default=ROOT)
    ap.add_argument("--id", required=True, help="baseline id, e.g. 2026.12")
    ap.add_argument("--base-image", required=True)
    ap.add_argument("--base-version", required=True)
    ap.add_argument("--boot", required=True)
    ap.add_argument("--generation", required=True)
    ap.add_argument("--out", default="", help="default releases/baseline/<id>")
    ap.add_argument("--key", default=DEFAULT_KEY)
    ap.add_argument("--allowed-signers", default=DEFAULT_SIGNERS)
    ap.add_argument("--no-sign", action="store_true")
    args = ap.parse_args(argv)
    repo = args.repo
    out = Path(args.out) if args.out else repo / "releases" / "baseline" / args.id
    out = out if out.is_absolute() else repo / out
    try:
        entries, meta = build_entries(repo, args)
    except (PublishError, OSError) as exc:
        print("baseline_publish: %s" % exc, file=sys.stderr)
        return 2
    files = out / "files"
    if files.exists():
        shutil.rmtree(files)
    files.mkdir(parents=True)
    for entry in entries:
        src = Path(entry.pop("_src"))
        target = out / entry["file"]
        shutil.copyfile(src, target)
        os.chmod(target, int(entry["mode"], 8))
        if sha256(target) != entry["sha256"]:
            print("baseline_publish: copy of %s does not hash" % src, file=sys.stderr)
            return 2
    manifest = {
        "schema": SCHEMA,
        "id": args.id,
        "created_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "base_version": meta["base_version"],
        "generation": meta["generation"],
        "entries": entries,
    }
    manifest_path = out / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    # The package redistributes GPL/BSD/MIT/LGPL/Apache/ISC/MPL binaries and
    # libraries: ship LICENSE, NOTICE, and every text under LICENSES/.
    licence_files = []
    license_sources = [repo / "LICENSE", repo / "NOTICE"]
    if (repo / "LICENSES").is_dir():
        license_sources += sorted((repo / "LICENSES").glob("*"))
    for src in license_sources:
        if src.is_file():
            target = out / src.name
            shutil.copyfile(src, target)
            licence_files.append(target)
    sums = "".join("%s  %s\n" % (e["sha256"], e["file"]) for e in entries)
    sums += "".join("%s  %s\n" % (sha256(p), p.name) for p in licence_files)
    (out / "SHA256SUMS").write_text(sums, encoding="utf-8", newline="\n")
    if not args.no_sign:
        key = Path(args.key) if Path(args.key).is_absolute() else repo / args.key
        signers = (Path(args.allowed_signers) if Path(args.allowed_signers).is_absolute()
                   else repo / args.allowed_signers)
        try:
            sig = sign_manifest(manifest_path, key, signers)
        except PublishError as exc:
            print("baseline_publish: %s" % exc, file=sys.stderr)
            return 2
        print("baseline_publish: signed %s" % sig.name)
    total = sum(e["bytes"] for e in entries)
    print("baseline_publish: %d entries, %d bytes -> %s" % (len(entries), total, out))
    print("baseline_publish: install with python3 tools/build/fetch_inputs.py --baseline %s" % out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
