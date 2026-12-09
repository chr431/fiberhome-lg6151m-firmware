#!/usr/bin/env python3
"""Create and verify V5 update bundles (ADR-0025, format v5.update.v1).

A bundle is a tar of flat key=value lines plus the three images it names:

    manifest            format/version/created_utc + per-artifact name, size, sha256
    manifest.sig        usign (ed25519) detached signature over the manifest
    boot.img            the target p25 image, 32 MiB padded, MTK-signed
    boot-update.img     the update kernel (phase 2), MTK-signed
    rootfs.squashfs     the target p26 image

Flat lines because the box parses this with busybox sh - the same format is
the contract between this signer and /usr/sbin/v5update, and the version
grammar/order below is the mirror of the one in that script (both sides are
tested against each other's edge cases).

Creating runs under WSL/Linux (it shells out to the host usign built by
tools/build/usign_build.sh); --verify is pure python plus usign and runs
anywhere the two exist. The private key lives under _local/ (AGENTS
invariant 4); the public half is tracked at rootfs/etc/v5/keys/update.pub.

The MTK RSA signature on the boot images cannot be checked here (the box's
LK is its verifier), so creation asserts the known cert1 bytes are present
in both boot images when --mtk-cert is given, and refuses to create without
that or an explicit --no-mtk-cert. It also refuses a bundle whose two boot
images carry different DTBs: phase 1 and phase 2 are one generation.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

FORMAT = "v5.update.v1"
FORMAT_V2 = "v5.update.v2"
BOOT_KEYS = ("boot", "boot-update", "rootfs")
BOOT_KEYS_V2 = ("boot", "rootfs")
FILE_NAMES = {"boot": "boot.img", "boot-update": "boot-update.img", "rootfs": "rootfs.squashfs"}
MANIFEST_KEYS = (
    "format", "version",
    "boot_img", "boot_size", "boot_sha256",
    "boot-update_img", "boot-update_size", "boot-update_sha256",
    "rootfs_img", "rootfs_size", "rootfs_sha256",
    "created_utc",
)
MANIFEST_KEYS_V2 = (
    "format", "version",
    "boot_img", "boot_size", "boot_sha256",
    "rootfs_img", "rootfs_size", "rootfs_sha256",
    "created_utc",
)

# A version is x.y.z with an optional pre-release - alpha.N, beta.N or rc.N -
# and an optional .dev.M after it: 5.0.0-alpha.31, 5.0.0-beta.1.dev.4, 5.0.0.
# The order is the charter's ladder (5.1): alpha.N < beta.N < rc.N < x.y.z,
# and a dev image is a pre-release of its own number (AGENTS section 5), so
# alpha.32.dev.4 < alpha.32 < beta.1.dev.1 < beta.1 (ADR-0052).
STAGES = {"alpha": 0, "beta": 1, "rc": 2}
VERSION_RE = re.compile(
    r"^(\d+)\.(\d+)\.(\d+)(?:-(alpha|beta|rc)\.(\d+)(?:\.dev\.(\d+))?)?$")


def parse_version(text: str) -> tuple[int, ...]:
    """The sort key of a version: (major, minor, patch, stage, number, plain, dev).

    The stage is 0 for alpha, 1 for beta, 2 for rc and 3 for no pre-release;
    `plain` is 1 without .dev.M and 0 with it, so a release ranks above its
    own dev pre-releases. The slots are the awk key's in v5update - the two
    are one grammar, and the tests hold them to one table of cases.
    """
    m = VERSION_RE.match(text.strip())
    if not m:
        raise ValueError("bad version: %r" % text)
    major, minor, patch, stage, number, dev = m.groups()
    return (int(major), int(minor), int(patch),
            3 if stage is None else STAGES[stage], int(number or 0),
            1 if dev is None else 0, 0 if dev is None else int(dev))


def version_cmp(a: str, b: str) -> int:
    ka, kb = parse_version(a), parse_version(b)
    return (ka > kb) - (ka < kb)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def parse_manifest(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key, sep, value = line.partition("=")
        if not sep:
            raise ValueError("manifest line without '=': %r" % line)
        if key in out:
            raise ValueError("duplicate manifest key: %s" % key)
        out[key] = value
    return out


def build_manifest(version: str, hashes: dict[str, tuple[str, int]],
                   created_utc: str, fmt: str = FORMAT) -> str:
    keys = BOOT_KEYS_V2 if fmt == FORMAT_V2 else BOOT_KEYS
    lines = ["format=%s" % fmt, "version=%s" % version]
    for key in keys:
        digest, size = hashes[key]
        lines.append("%s_img=%s" % (key, FILE_NAMES[key]))
        lines.append("%s_size=%d" % (key, size))
        lines.append("%s_sha256=%s" % (key, digest))
    lines.append("created_utc=%s" % created_utc)
    return "\n".join(lines) + "\n"


def check_manifest(manifest: dict[str, str]) -> tuple[str, dict[str, tuple[str, int]]]:
    """Validate everything a manifest can be judged on alone; return (version, hashes)."""
    fmt = manifest.get("format", "")
    if fmt == FORMAT:
        req_keys, boot_keys = MANIFEST_KEYS, BOOT_KEYS
    elif fmt == FORMAT_V2:
        req_keys, boot_keys = MANIFEST_KEYS_V2, BOOT_KEYS_V2
    else:
        raise ValueError("unknown manifest format: %s" % fmt)
    missing = [k for k in req_keys if k not in manifest]
    if missing:
        raise ValueError("manifest misses: %s" % ", ".join(missing))
    version = manifest["version"]
    parse_version(version)  # raises on anything the box would also refuse
    hashes: dict[str, tuple[str, int]] = {}
    for key in boot_keys:
        if manifest["%s_img" % key] != FILE_NAMES[key]:
            raise ValueError("%s_img must be %s" % (key, FILE_NAMES[key]))
        size = int(manifest["%s_size" % key])
        digest = manifest["%s_sha256" % key]
        if size <= 0 or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise ValueError("bad size/sha256 for %s" % key)
        hashes[key] = (digest, size)
    if hashes["boot"][1] != 32 * 1024 * 1024:
        raise ValueError("boot.img must be the full 32 MiB partition image")
    return version, hashes


def mtk_cert_present(image: Path, cert: Path) -> bool:
    return cert.read_bytes() in image.read_bytes()


BOOT_MAGIC = b"ANDROID!"
# Android boot v2 header, as tools/build/bootimg.py writes it: magic, 10 x u32,
# name(16), cmdline(512), id(32), extra cmdline(1024), dtbo size(u32), dtbo
# offset(u64), header size(u32), dtb size(u32), dtb addr(u64).
BOOT_V2_HEADER_SIZE = 1660
RECOVERY_DTBO_SIZE_OFFSET = 1632
DTB_SIZE_OFFSET = 1648
FDT_MAGIC = b"\xd0\x0d\xfe\xed"


def boot_dtb(image: Path) -> tuple[int, str]:
    """The board DTB a packed boot v2 image carries, as (bytes, sha256).

    Read from the header rather than from the end of the file, because a
    signed image has its signature appended *after* the DTB. This is what lets
    creation compare the two kernels of a bundle by the one thing that makes
    them the same generation.
    """
    raw = image.read_bytes()
    if len(raw) < BOOT_V2_HEADER_SIZE or raw[:8] != BOOT_MAGIC:
        raise ValueError("%s is not an Android boot v2 image" % image)
    (kernel_size, _ka, ramdisk_size, _ra, second_size, _sa, _ta, page_size,
     header_version, _os) = struct.unpack_from("<10I", raw, 8)
    if header_version != 2:
        raise ValueError("%s is boot header v%d, not v2" % (image, header_version))
    dtbo_size = struct.unpack_from("<I", raw, RECOVERY_DTBO_SIZE_OFFSET)[0]
    dtb_size = struct.unpack_from("<I", raw, DTB_SIZE_OFFSET)[0]

    def pages(n: int) -> int:
        return (n + page_size - 1) // page_size * page_size

    offset = (page_size + pages(kernel_size) + pages(ramdisk_size)
              + pages(second_size) + pages(dtbo_size))
    if dtb_size <= 0 or offset + dtb_size > len(raw):
        raise ValueError("%s declares a %d B DTB at %d" % (image, dtb_size, offset))
    dtb = raw[offset:offset + dtb_size]
    if dtb[:4] != FDT_MAGIC:
        raise ValueError("%s has no FDT where its header says it does" % image)
    return dtb_size, hashlib.sha256(dtb).hexdigest()


def usign(args: list[str], binary: str) -> None:
    result = subprocess.run([binary, *args], capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("usign %s failed: %s" % (" ".join(args[:2]), (result.stderr or result.stdout).strip()))


def write_deterministic_tar(out_path: Path, members: list[tuple[str, Path]],
                            mtime: int) -> None:
    # mtime is the build's creation epoch, not 0: still deterministic per
    # build, and busybox tar restores member mtimes on extraction, so a 0
    # would date the staged bundle 1970 on the box and put it first in line
    # for every mtime-ordered eviction (measured 2026-11-19).
    with tarfile.open(out_path, "w", format=tarfile.GNU_FORMAT) as tar:
        for name, path in members:
            info = tarfile.TarInfo(name)
            info.size = path.stat().st_size
            info.mtime = mtime
            info.mode = 0o644
            info.uid = info.gid = 0
            info.uname = info.gname = ""
            with path.open("rb") as fh:
                tar.addfile(info, fh)


def cmd_create(args: argparse.Namespace) -> int:
    repo = Path(__file__).resolve().parents[2]
    fmt = FORMAT_V2 if getattr(args, "format", "v1") == "v2" else FORMAT
    keys = BOOT_KEYS_V2 if fmt == FORMAT_V2 else BOOT_KEYS
    if fmt == FORMAT and not args.boot_update:
        print("update_bundle: --boot-update is required for v5.update.v1 (or pass --format v2)",
              file=sys.stderr)
        return 2
    images = {k: Path(getattr(args, k.replace("-", "_"))) for k in keys}
    for key, path in images.items():
        if not path.is_file():
            print("update_bundle: no such %s image: %s" % (key, path), file=sys.stderr)
            return 2
    parse_version(args.version)  # refuse before touching anything
    boot_check_keys = ("boot",) if fmt == FORMAT_V2 else ("boot", "boot-update")
    for key in boot_check_keys:
        if args.mtk_cert:
            cert = Path(args.mtk_cert)
            if not cert.is_file() or not mtk_cert_present(images[key], cert):
                print("update_bundle: %s does not carry the MTK cert1 bytes (%s)"
                      % (key, args.mtk_cert), file=sys.stderr)
                return 2
        elif not args.no_mtk_cert:
            print("update_bundle: pass --mtk-cert <cert1.der> or --no-mtk-cert explicitly",
                  file=sys.stderr)
            return 2

    hashes = {k: (sha256_file(p), p.stat().st_size) for k, p in images.items()}
    if hashes["boot"][1] != 32 * 1024 * 1024:
        print("update_bundle: boot.img must be the 32 MiB padded partition image",
              file=sys.stderr)
        return 2

    try:
        boot_dtb_entry = boot_dtb(images["boot"])
        if fmt == FORMAT:
            update_dtb_entry = boot_dtb(images["boot-update"])
            if boot_dtb_entry != update_dtb_entry:
                print("update_bundle: boot.img carries a %d B DTB (%s...) and boot-update.img a"
                      " %d B DTB (%s...): the two kernels of a bundle must be one generation"
                      " - rebuild the update kernel from the same DTB"
                      " (tools/build/image_build.py --stages kernel,boot,update-kernel)"
                      % (boot_dtb_entry[0], boot_dtb_entry[1][:16],
                         update_dtb_entry[0], update_dtb_entry[1][:16]), file=sys.stderr)
                return 2
    except (OSError, ValueError) as exc:
        print("update_bundle: %s" % exc, file=sys.stderr)
        return 2

    now_epoch = (int(os.environ["SOURCE_DATE_EPOCH"]) if os.environ.get("SOURCE_DATE_EPOCH")
                 else int(dt.datetime.now(dt.timezone.utc).timestamp()))
    created = dt.datetime.fromtimestamp(now_epoch, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    manifest = build_manifest(args.version, hashes, created, fmt=fmt)

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="v5bundle-") as tmp:
        tmp = Path(tmp)
        (tmp / "manifest").write_text(manifest, encoding="utf-8")
        usign(["-S", "-s", args.key, "-m", str(tmp / "manifest"),
               "-x", str(tmp / "manifest.sig")], args.usign)
        pub = Path(args.pubkey) if args.pubkey else repo / "rootfs/etc/v5/keys/update.pub"
        usign(["-V", "-q", "-p", str(pub), "-m", str(tmp / "manifest"),
               "-x", str(tmp / "manifest.sig")], args.usign)
        for key, path in images.items():
            shutil.copyfile(path, tmp / FILE_NAMES[key])
        members = [
            ("manifest", tmp / "manifest"),
            ("manifest.sig", tmp / "manifest.sig"),
        ] + [(FILE_NAMES[k], tmp / FILE_NAMES[k]) for k in keys]
        write_deterministic_tar(out, members, now_epoch)
    print("bundle %s (%s)" % (out, fmt))
    print("  version %s, %s" % (args.version, created))
    for key in keys:
        print("  %-15s %10d B  %s" % (FILE_NAMES[key], hashes[key][1], hashes[key][0][:16] + "..."))
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    repo = Path(__file__).resolve().parents[2]
    pub = Path(args.pubkey) if args.pubkey else repo / "rootfs/etc/v5/keys/update.pub"
    bundle = Path(args.bundle)
    if not bundle.is_file():
        print("update_bundle: no such bundle: %s" % bundle, file=sys.stderr)
        return 2
    with tempfile.TemporaryDirectory(prefix="v5verify-") as tmp:
        tmp = Path(tmp)
        with tarfile.open(bundle, "r") as tar:
            bad = [m.name for m in tar.getmembers() if m.name not in
                   ("manifest", "manifest.sig", *FILE_NAMES.values())]
            if bad:
                print("update_bundle: unexpected members: %s" % ", ".join(bad), file=sys.stderr)
                return 1
            try:
                tar.extractall(tmp, filter="data")
            except TypeError:  # python < 3.12 has no filter kwarg
                tar.extractall(tmp)
        try:
            usign(["-V", "-q", "-p", str(pub), "-m", str(tmp / "manifest"),
                   "-x", str(tmp / "manifest.sig")], args.usign)
        except RuntimeError as exc:
            print("update_bundle: %s" % exc, file=sys.stderr)
            return 1
        manifest = parse_manifest((tmp / "manifest").read_text(encoding="utf-8"))
        version, hashes = check_manifest(manifest)
        for key, (digest, size) in hashes.items():
            path = tmp / manifest["%s_img" % key]
            if not path.is_file() or sha256_file(path) != digest or path.stat().st_size != size:
                print("update_bundle: %s fails its manifest entry" % FILE_NAMES[key], file=sys.stderr)
                return 1
        if args.mtk_cert:
            cert = Path(args.mtk_cert)
            for key in [k for k in ("boot", "boot-update") if k in hashes]:
                if not cert.is_file() or not mtk_cert_present(tmp / FILE_NAMES[key], cert):
                    print("update_bundle: %s does not carry the MTK cert1 bytes" % FILE_NAMES[key],
                          file=sys.stderr)
                    return 1
    print("verify ok: %s (version %s, format %s)" % (bundle, version, manifest["format"]))
    for key in hashes:
        print("  %-15s %10d B  %s..." % (FILE_NAMES[key], hashes[key][1], hashes[key][0][:16]))
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    create = sub.add_parser("create", help="assemble and sign a bundle")
    create.add_argument("--version", required=True)
    create.add_argument("--format", choices=("v1", "v2"), default="v1",
                        help="v1 (legacy 3-image with boot-update.img) or v2 (symmetric A/B, boot+rootfs only)")
    create.add_argument("--boot", required=True, help="target boot image (32 MiB padded, MTK-signed)")
    create.add_argument("--boot-update", default="", help="the update kernel image (MTK-signed; v1 only)")
    create.add_argument("--rootfs", required=True, help="target rootfs squashfs")
    create.add_argument("--key", default="_local/keys/v5-update/update.key")
    create.add_argument("--pubkey", default=None, help="verify the signature against this key (default: the tracked update.pub)")
    create.add_argument("--usign", default="_local/build/usign/host/usign")
    create.add_argument("--mtk-cert", default=None, help="cert1.der; assert both boot images carry it")
    create.add_argument("--no-mtk-cert", action="store_true")
    create.add_argument("--out", required=True)
    create.set_defaults(fn=cmd_create)

    verify = sub.add_parser("verify", help="verify a bundle (recovery pre-flight, row 62)")
    verify.add_argument("bundle")
    verify.add_argument("--pubkey", default=None)
    verify.add_argument("--usign", default="_local/build/usign/host/usign")
    verify.add_argument("--mtk-cert", default=None)
    verify.set_defaults(fn=cmd_verify)

    args = ap.parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
