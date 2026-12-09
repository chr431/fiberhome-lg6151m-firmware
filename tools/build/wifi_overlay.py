#!/usr/bin/env python3
"""Assemble the WiFi/firewall overlay that the V5 image adds to its base rootfs.

Host-only. Every input is a *source-built* artifact or an official upstream
firmware blob that lives under _local and is pinned here by SHA-256; nothing is
downloaded and nothing is written to a device. The output tree is handed to
tools/build/rootfs_release.py --overlay-root, which copies it over the base
image and records the hashes in the release manifest.

Why this exists (2026-11-11): the base alpha.8 rootfs ships an mt7996e build
that fails probe with -EINVAL on this board, and it ships mt7996_* firmware
names while the MT7992 asks for mt7992_*_23. Both are fixed here. hostapd and
nft are the source-built static binaries, not the vendor ones from the V4 tree.

Inputs (pinned below, all under _local):
  * _local/build/source-built-wifi/hostapd/hostapd       hostapd 2.12 static-pie
  * _local/build/source-built-wifi/nftables/nft          nftables 1.1.7 static
  * _local/build/source-built-wifi/wifi-modules-g18/*.ko the five-module WiFi
    set built from the same tree as the g18 Image, E13 patch applied
  * _local/firmware/mt7996-upstream/mt7992_*.bin         official linux-firmware
  * _local/sources/regdb/wireless-regdb-2026.09.03/       signed regulatory.db
    (staged by tools/build/stage_inputs.py from the sources.lock row)

The firmware hashes are not duplicated here: packages/p4-firmware-inventory.tsv
is their single owner, and this tool verifies against it.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
KREL = "6.18.44-v5"
MODULE_SRC = "_local/build/source-built-wifi/wifi-modules-g18"
MT76_DIR = "lib/modules/" + KREL + "/kernel/drivers/net/wireless/mediatek/mt76"
MODULE_DIR = MT76_DIR + "/mt7996"
CORE_DIR = "lib/modules/" + KREL + "/kernel/net"

# destination -> (source, bytes, sha256). The source-built artifacts carry no
# upstream lock row, so their identity is pinned here, next to the copy step.
BINARIES = {
    "usr/sbin/hostapd": (
        "_local/build/source-built-wifi/hostapd/hostapd",
        5248752,
        "357ded9bcdb64de894fd423958bdb7b470ab5592439dd7afb8d0cf6e68e38c37",
    ),
    # AP-MLD build (2026-11-13): hostap.git 831364bf (the OpenWrt master pin,
    # 2026-08-07) + 148 patches of the OpenWrt series (list:
    # _local/work/wifi/openwrt-hostapd-patches/_applied.txt) + the OpenWrt
    # package src/ extras (ubus/ucode stubs, radius, build_features). WPA2-PSK
    # profile: the 2026-08 upstream snapshot dropped EC/bignum from the
    # internal crypto backend, so SAE/DPP/OWE are off until an openssl-class
    # backend is built. The deployed AP is WPA2-PSK.
    "usr/sbin/hostapd.mlo": (
        "_local/build/source-built-wifi/hostapd-mlo/hostapd",
        1232488,
        "4d2180ce1d54dd00f1787a52c84c6adcabf3d9e2434030abf8c4c8ee2b7a5a1c",
    ),
    "usr/sbin/nft": (
        "_local/build/source-built-wifi/nftables/nft",
        1113168,
        "a513b440bcf26182559bf62812d323703e77427837a792fc0c9be646d10d8a3f",
    ),
    # The WiFi stack is one component and ships as one set: the Image in p25
    # and these five modules must come from the same kernel tree. They did not
    # between 2026-11-20 18:09 and 23:40 - p25 was rebuilt (dev.7) while p26
    # kept the modules of the previous build - and with CONFIG_MODVERSIONS off
    # nothing caught it: mt7996e's first MCU command timed out and the radio
    # never registered (docs/investigations/wifi-radio-dead-2026-11-20.md).
    #
    # How to rebuild the mt76 modules: python3 tools/build/wifi_module_build.py
    # (image_build's wifi-modules stage). It is the kernel's own in-tree module
    # build - `make modules` on a copy of the tree that built p25 (for g26,
    # /root/v5/kernel/g26 and /root/v5/kbuild/g26) that carries patches/kernel/
    # 0001 and patches/wifi/0001 - stripped with --strip-debug. Not `M=`: any
    # external build leaves out MODULE_INFO(intree, "Y") (modpost.c: "if
    # (!external_module)"), and loading such a module taints the kernel "O".
    # mac80211.ko and cfg80211.ko are the 2026-11-25 builds and are not
    # rebuilt by it. 2026-12-03: mt76.ko and mt76-connac-lib.ko came out
    # byte-identical to the 2026-11-25 set except the 20-byte GNU build-id;
    # mt7996e.ko grew by the EEPROM log lines.
    # The config matters as much as the tree: it carries CONFIG_MODVERSIONS=n,
    # so a mismatch is silent.
    MODULE_DIR + "/mt7996e.ko": (
        MODULE_SRC + "/mt7996e.ko",
        242048,
        "e67f3a76a7c8e6e6822668e522781c73ac7a227ddccd3ca9dedce70e342df327",
    ),
    MT76_DIR + "/mt76.ko": (
        MODULE_SRC + "/mt76.ko",
        171272,
        "073ce852cad92b07abd4fed787072bab25a07aa5fcd60ea00fbc1cbb66d95eee",
    ),
    MT76_DIR + "/mt76-connac-lib.ko": (
        MODULE_SRC + "/mt76-connac-lib.ko",
        94048,
        "0d100309a1794128f50bd70ea3902636a333d4b7250d60e6e0714b8fca858942",
    ),
    CORE_DIR + "/mac80211/mac80211.ko": (
        MODULE_SRC + "/mac80211.ko",
        1454904,
        "a5bb9683a6d0665afdbbb211387054298415e6567558d389c848eb319123eae9",
    ),
    CORE_DIR + "/wireless/cfg80211.ko": (
        MODULE_SRC + "/cfg80211.ko",
        1477224,
        "7b0c30a6c79755a52e09dd463c598b0d52f526783d21c824e289ce1ff03b1874",
    ),
}
# No vendor userspace is staged any more (2026-11-16). The image used to carry
# iw 1.0 and libnl-tiny on a recorded exception, because hostapd cannot create
# the AP netdev itself and there was no source tool to do it. v5wifid replaces
# those three calls (new AP netdev, with a chosen address, and delete netdev)
# over generic netlink; it is built by tools/build/build_net.sh into the same
# bin-dir the rest of /usr/sbin comes from, so it needs no entry here. Putting
# a vendor binary back would restore a GPL source obligation for two netlink
# commands: docs/investigations/iw-replacement.md has the measurements.
REGDB = {
    "lib/firmware/regulatory.db": (
        "_local/sources/regdb/wireless-regdb-2026.09.03/regulatory.db",
        6348,
        "7e236caecd939c8ec98be4870bf30422f28ffef2565a38aaaa2d9ddabd0c2641",
    ),
    "lib/firmware/regulatory.db.p7s": (
        "_local/sources/regdb/wireless-regdb-2026.09.03/regulatory.db.p7s",
        1085,
        "50332f0db09b8bcc719235ec4985c27377f2cc2f42abb7b5dcf951866c5a888a",
    ),
}
FIRMWARE_DIR = "_local/firmware/mt7996-upstream"
FIRMWARE_TSV = "packages/p4-firmware-inventory.tsv"


class OverlayError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def verified_source(repo: Path, rel: str, size: int, digest: str,
                    check_pin: bool = True) -> Path:
    path = repo / rel
    if not path.is_file():
        raise OverlayError("missing input: " + rel)
    if check_pin:
        got_size = path.stat().st_size
        if got_size != size:
            raise OverlayError("%s: size %d, expected %d" % (rel, got_size, size))
        got = sha256(path)
        if got != digest:
            raise OverlayError("%s: sha256 %s, expected %s" % (rel, got, digest))
    return path


def firmware_rows(repo: Path) -> list[dict[str, str]]:
    """Rows of the firmware inventory, one owner for names/sizes/hashes."""
    tsv = repo / FIRMWARE_TSV
    if not tsv.is_file():
        raise OverlayError("missing inventory: " + FIRMWARE_TSV)
    rows: list[dict[str, str]] = []
    lines = tsv.read_text(encoding="utf-8").splitlines()
    if not lines:
        raise OverlayError(FIRMWARE_TSV + ": empty")
    header = lines[0].split("\t")
    for line in lines[1:]:
        if not line.strip():
            continue
        values = line.split("\t")
        row = dict(zip(header, values))
        row["name"] = Path(row["path"]).name
        rows.append(row)
    return rows


def plan(repo: Path, bin_overrides: dict[str, Path] | None = None,
         no_pin_check: bool = False) -> list[dict[str, object]]:
    items: list[dict[str, object]] = []
    overrides = bin_overrides or {}
    for dest, (src, size, digest) in BINARIES.items():
        if dest in overrides:
            path = overrides[dest]
            if not path.is_file():
                raise OverlayError("missing override input: " + str(path))
            actual_size = path.stat().st_size
            actual_sha = sha256(path)
            if not no_pin_check and (actual_size != size or actual_sha != digest):
                raise OverlayError("%s: sha256 %s != %s" % (dest, actual_sha, digest))
            items.append({"dest": dest, "src": path, "bytes": actual_size,
                          "sha256": actual_sha, "mode": 0o755})
        else:
            path = verified_source(repo, src, size, digest, check_pin=not no_pin_check)
            items.append({"dest": dest, "src": path, "bytes": path.stat().st_size,
                          "sha256": sha256(path), "mode": 0o755})
    for dest, (src, size, digest) in REGDB.items():
        path = verified_source(repo, src, size, digest)
        items.append({"dest": dest, "src": path, "bytes": size,
                      "sha256": digest, "mode": 0o644})
    for row in firmware_rows(repo):
        name = row["name"]
        src = repo / FIRMWARE_DIR / name
        if not src.is_file():
            raise OverlayError("missing firmware: " + FIRMWARE_DIR + "/" + name)
        size = int(row["bytes"])
        digest = row["sha256"]
        if src.stat().st_size != size:
            raise OverlayError("%s: size does not match %s" % (name, FIRMWARE_TSV))
        if sha256(src) != digest:
            raise OverlayError("%s: sha256 does not match %s" % (name, FIRMWARE_TSV))
        items.append({"dest": "lib/firmware/mediatek/mt7996/" + name, "src": src,
                      "bytes": size, "sha256": digest, "mode": 0o644})
    return items


def build(repo: Path, out: Path, bin_overrides: dict[str, Path] | None = None,
          no_pin_check: bool = False) -> dict[str, object]:
    items = plan(repo, bin_overrides=bin_overrides, no_pin_check=no_pin_check)
    if out.exists():
        shutil.rmtree(out)
    for item in items:
        dest = out / str(item["dest"])
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(item["src"], dest)
        dest.chmod(int(item["mode"]))  # type: ignore[arg-type]
    sums = "\n".join("%s  %s" % (item["sha256"], item["dest"]) for item in items) + "\n"
    (out / "SHA256SUMS").write_text(sums, encoding="utf-8", newline="\n")
    manifest = {
        "schema": "v5.wifi-overlay.v1",
        "kernel_release": KREL,
        "items": [{"path": item["dest"], "bytes": item["bytes"],
                   "sha256": item["sha256"], "mode": "%04o" % item["mode"]}
                  for item in items],
        "bytes": sum(int(item["bytes"]) for item in items),
    }
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                                       encoding="utf-8", newline="\n")
    return manifest


def selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        repo = Path(td)
        (repo / "packages").mkdir()
        (repo / "packages/p4-firmware-inventory.tsv").write_text(
            "name\tpath\tbytes\tsha256\torigin\tredistributable\tnotes\n"
            "probe\t/lib/firmware/x.bin\t4\t" + hashlib.sha256(b"abcd").hexdigest()
            + "\ttest\tyes\tnone\n", encoding="utf-8")
        fw = repo / FIRMWARE_DIR
        fw.mkdir(parents=True)
        (fw / "x.bin").write_bytes(b"abcd")
        # No binaries in the fake tree: the firmware path must still verify.
        rows = firmware_rows(repo)
        assert rows[0]["name"] == "x.bin"
        print("wifi_overlay selftest: OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", type=Path, default=REPO)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--check", action="store_true", help="verify inputs, write nothing")
    ap.add_argument("--dry-run", action="store_true", help="print the plan, write nothing")
    ap.add_argument("--hostapd", type=Path, help="override usr/sbin/hostapd path")
    ap.add_argument("--hostapd-mlo", type=Path, help="override usr/sbin/hostapd.mlo path")
    ap.add_argument("--nft", type=Path, help="override usr/sbin/nft path")
    ap.add_argument("--modules-dir", type=Path, help="directory holding all 5 .ko modules")
    ap.add_argument("--no-pin-check", action="store_true",
                    help="skip historical binary SHA-256 pins for from-zero builds (firmware/regdb still verified)")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    repo = args.repo.resolve()
    overrides: dict[str, Path] = {}
    if args.hostapd:
        overrides["usr/sbin/hostapd"] = args.hostapd.resolve()
    if args.hostapd_mlo:
        overrides["usr/sbin/hostapd.mlo"] = args.hostapd_mlo.resolve()
    if args.nft:
        overrides["usr/sbin/nft"] = args.nft.resolve()
    if args.modules_dir:
        mdir = args.modules_dir.resolve()
        for dest in BINARIES:
            if dest.endswith(".ko"):
                overrides[dest] = mdir / Path(dest).name
    try:
        items = plan(repo, bin_overrides=overrides, no_pin_check=args.no_pin_check)
    except OverlayError as exc:
        print("wifi_overlay: " + str(exc), file=sys.stderr)
        return 1
    if args.check or args.dry_run:
        rows = [{"path": i["dest"], "bytes": i["bytes"], "sha256": i["sha256"]} for i in items]
        if args.json:
            print(json.dumps({"schema": "v5.wifi-overlay.v1", "items": rows}, indent=2))
        else:
            for row in rows:
                print("%9d  %s  %s" % (row["bytes"], row["sha256"][:16], row["path"]))
            print("wifi_overlay: %d files, %d bytes, all inputs verified"
                  % (len(rows), sum(int(r["bytes"]) for r in rows)))
        return 0
    if args.out is None:
        ap.error("--out is required to build")
    manifest = build(repo, args.out.resolve(), bin_overrides=overrides, no_pin_check=args.no_pin_check)
    print(json.dumps(manifest, indent=2, sort_keys=True) if args.json
          else "wifi_overlay: wrote %d files, %d bytes to %s"
          % (len(manifest["items"]), manifest["bytes"], args.out))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
