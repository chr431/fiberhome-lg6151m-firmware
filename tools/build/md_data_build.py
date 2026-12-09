#!/usr/bin/env python3
"""Generate deterministic, open-source /vendor/etc/md modem operator data.

Replaces the legacy stock-rootfs extract (vendor-md.sq, ADR-0049/ADR-0059)
with build-time generated data from sources.lock-pinned upstream inputs:

  1. apncfg/<mcc>_<mnc>.conf  <- LineageOS android_vendor_apn (Apache-2.0),
                                 filtered to ims/emergency/ia/xcap with all
                                 user/password/authtype fields stripped.
  2. plmn/TS25/               <- GNOME mobile-broadband-provider-info (CC0-1.0),
                                 raw_ts25.txt + TS25/<d1>/<d2><d3>.txt shards.
  3. cacerts/{tls,ikev2}/     <- DER-encoded X.509 roots extracted from the
                                 pinned ca-certificates PEM bundle.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import io
import os
import re
import sys
import tarfile
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LOCK = ROOT / "sources.lock"
DEFAULT_APNS_TAR = ROOT / "_local" / "sources" / "pins" / "lineage-apn-2842825e.gz"
DEFAULT_MBPI_TAR = ROOT / "_local" / "sources" / "pins" / "mbpi-20261111.gz"

ALL_BEARERS = "|".join(str(i) for i in range(1, 21))
ALLOWED_APN_TYPES = {"ims", "emergency", "ia", "xcap"}
CURATED_CA_TOKENS = (
    b"digicert",
    b"globalsign",
    b"go daddy",
    b"godaddy",
    b"usertrust",
    b"entrust",
    b"certum",
    b"isrg root",
    b"gts root",
    b"amazon root",
    b"starfield",
    b"quovadis",
    b"swisssign",
    b"aaa certificate services",
    b"certsign",
    b"staat der nederlanden",
    b"sectigo",
)


class MdDataError(RuntimeError):
    """Raised when pinned inputs are missing, corrupt, or invalid."""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_lock_pins(lock_path: Path) -> dict[str, str]:
    if not lock_path.is_file():
        raise MdDataError(f"missing sources.lock: {lock_path}")
    pins: dict[str, str] = {}
    for line in lock_path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) >= 4 and fields[0] != "name":
            pins[fields[0]] = fields[3].strip()
    return pins


def verify_pin(path: Path, name: str, pins: dict[str, str]) -> None:
    if name not in pins:
        raise MdDataError(f"sources.lock has no row for {name}")
    if not path.is_file():
        raise MdDataError(f"missing input {name}: {path}")
    got = sha256_file(path)
    want = pins[name]
    if got != want:
        raise MdDataError(f"{name} sha256 mismatch: got {got}, want {want}")


def _clean_field(val: str | None) -> str:
    if not val:
        return ""
    return val.replace(":", "").replace("\r", "").replace("\n", "").strip()


def parse_apns_tar(tar_path: Path) -> dict[tuple[str, str], list[str]]:
    by_plmn: dict[tuple[str, str], set[str]] = {}
    with tarfile.open(tar_path, "r:*") as tf:
        xml_members = [
            m for m in tf.getmembers()
            if m.isfile() and m.name.endswith(".xml")
        ]
        # Process upstream/ first, then country XMLs in sorted order.
        xml_members.sort(key=lambda m: (0 if "/upstream/" in m.name else 1, m.name))
        for m in xml_members:
            fh = tf.extractfile(m)
            if fh is None:
                continue
            try:
                root = ET.parse(io.BytesIO(fh.read())).getroot()
            except ET.ParseError:
                continue
            for apn_el in root.iter("apn"):
                mcc = (apn_el.attrib.get("mcc") or "").strip()
                mnc = (apn_el.attrib.get("mnc") or "").strip()
                if not (re.fullmatch(r"\d{3}", mcc) and re.fullmatch(r"\d{2,3}", mnc)):
                    continue
                raw_types = _clean_field(apn_el.attrib.get("type")).lower()
                if not raw_types:
                    continue
                type_set = {t.strip() for t in raw_types.split(",") if t.strip()}
                if not (type_set & ALLOWED_APN_TYPES):
                    continue
                apn_name = _clean_field(apn_el.attrib.get("apn"))
                if not apn_name and "ia" not in type_set:
                    continue
                proto = _clean_field(apn_el.attrib.get("protocol")).upper() or "IPV4V6"
                roam = _clean_field(apn_el.attrib.get("roaming_protocol")).upper() or proto
                bearers = _clean_field(apn_el.attrib.get("bearer_bitmask"))
                if not bearers or bearers == "0":
                    bearers = ALL_BEARERS
                mvno_type = _clean_field(apn_el.attrib.get("mvno_type"))
                mvno_match = _clean_field(apn_el.attrib.get("mvno_match_data"))
                # Fields 5, 6, 7 (user, password, authtype) intentionally empty.
                line = (
                    f"{apn_name}:{raw_types}:{proto}:{roam}::::"
                    f"{bearers}:{mvno_type}:{mvno_match}:"
                )
                by_plmn.setdefault((mcc, mnc), set()).add(line)

    return {k: sorted(v) for k, v in sorted(by_plmn.items())}


def parse_mbpi_tar(tar_path: Path) -> list[tuple[str, str, str]]:
    seen: dict[str, tuple[str, str]] = {}
    with tarfile.open(tar_path, "r:*") as tf:
        xml_members = [
            m for m in tf.getmembers()
            if m.isfile() and m.name.endswith("serviceproviders.xml")
        ]
        if not xml_members:
            raise MdDataError(f"no serviceproviders.xml found in {tar_path}")
        for m in sorted(xml_members, key=lambda x: x.name):
            fh = tf.extractfile(m)
            if fh is None:
                continue
            root = ET.parse(io.BytesIO(fh.read())).getroot()
            for provider in root.iter("provider"):
                name_el = provider.find("name")
                raw_name = (name_el.text or "").strip() if name_el is not None else ""
                long_name = re.sub(r"[\r\n,]+", " ", raw_name).strip()
                if not long_name:
                    continue
                short_name = long_name[:16].strip()
                for gsm in provider.findall("gsm"):
                    for nid in gsm.findall("network-id"):
                        mcc = (nid.attrib.get("mcc") or "").strip()
                        mnc = (nid.attrib.get("mnc") or "").strip()
                        if not (re.fullmatch(r"\d{3}", mcc) and re.fullmatch(r"\d{2,3}", mnc)):
                            continue
                        plmn = f"{mcc}{mnc}"
                        if plmn not in seen:
                            seen[plmn] = (long_name, short_name)
    return [(k, seen[k][0], seen[k][1]) for k in sorted(seen)]


def parse_ca_bundle_der(pem_path: Path) -> list[tuple[str, bytes]]:
    if not pem_path.is_file():
        raise MdDataError(f"missing ca-certificates bundle: {pem_path}")
    text = pem_path.read_text(encoding="utf-8", errors="replace")
    blocks = re.findall(
        r"-----BEGIN CERTIFICATE-----\s*(.*?)\s*-----END CERTIFICATE-----",
        text,
        flags=re.DOTALL,
    )
    if not blocks:
        raise MdDataError(f"no PEM certificates found in {pem_path}")

    all_certs: list[tuple[str, bytes]] = []
    curated: list[tuple[str, bytes]] = []
    seen_hashes: set[str] = set()
    for blk in blocks:
        der = base64.b64decode(blk)
        digest = hashlib.sha256(der).hexdigest()[:12]
        if digest in seen_hashes:
            continue
        seen_hashes.add(digest)
        all_certs.append((digest, der))
        low = der.lower()
        if any(tok in low for tok in CURATED_CA_TOKENS):
            curated.append((digest, der))

    selected = curated if curated else all_certs[:32]
    selected.sort(key=lambda item: item[0])
    return selected[:36]


def build_md_data(
    apns_tar: Path,
    mbpi_tar: Path,
    ca_bundle: Path,
    out_dir: Path,
    sources_lock: Path,
) -> dict[str, int]:
    pins = load_lock_pins(sources_lock)
    verify_pin(apns_tar, "lineage-apn-2842825e", pins)
    verify_pin(mbpi_tar, "mbpi-20261111", pins)

    apns = parse_apns_tar(apns_tar)
    plmns = parse_mbpi_tar(mbpi_tar)
    certs = parse_ca_bundle_der(ca_bundle)

    if not apns:
        raise MdDataError("parsed 0 apncfg entries from lineage-apn tarball")
    if not plmns:
        raise MdDataError("parsed 0 PLMN entries from mbpi tarball")

    md_root = out_dir / "vendor" / "etc" / "md"
    apn_dir = md_root / "apncfg"
    ts25_dir = md_root / "plmn" / "TS25"
    custom_dir = ts25_dir / "custom"
    tls_dir = md_root / "cacerts" / "tls"
    ikev2_dir = md_root / "cacerts" / "ikev2"

    for d in (apn_dir, ts25_dir, custom_dir, tls_dir, ikev2_dir):
        d.mkdir(parents=True, exist_ok=True)

    for (mcc, mnc), lines in apns.items():
        (apn_dir / f"{mcc}_{mnc}.conf").write_text(
            "\n".join(lines) + "\n", encoding="utf-8"
        )

    raw_lines: list[str] = []
    shards: dict[tuple[str, str], list[str]] = {}
    for plmn, long_name, short_name in plmns:
        row = f"{plmn},{long_name},{short_name}\r\n"
        raw_lines.append(row)
        shards.setdefault((plmn[0], plmn[1:3]), []).append(row)

    (ts25_dir / "raw_ts25.txt").write_bytes("".join(raw_lines).encode("utf-8"))
    for (d1, d23), rows in sorted(shards.items()):
        shard_dir = ts25_dir / d1
        shard_dir.mkdir(parents=True, exist_ok=True)
        (shard_dir / f"{d23}.txt").write_bytes("".join(rows).encode("utf-8"))
    (custom_dir / "custm.txt").write_bytes(b"")

    for idx, (digest, der) in enumerate(certs):
        fname = f"ca_{idx:02d}_{digest}.der"
        (tls_dir / fname).write_bytes(der)
        (ikev2_dir / fname).write_bytes(der)

    sum_lines: list[str] = []
    for p in sorted(md_root.rglob("*")):
        if p.is_file() and p.name != "SHA256SUMS":
            rel = p.relative_to(md_root).as_posix()
            sum_lines.append(f"{sha256_file(p)}  {rel}\n")
    (md_root / "SHA256SUMS").write_text("".join(sum_lines), encoding="utf-8")

    return {
        "apncfg": len(apns),
        "plmn": len(plmns),
        "tls": len(certs),
        "ikev2": len(certs),
    }


def make_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--apns-tar", type=Path, default=DEFAULT_APNS_TAR)
    p.add_argument("--mbpi-tar", type=Path, default=DEFAULT_MBPI_TAR)
    p.add_argument("--ca-bundle", type=Path, required=True)
    p.add_argument("--sources-lock", type=Path, default=DEFAULT_LOCK)
    p.add_argument("--out", type=Path, required=True)
    return p


def main(argv: list[str] | None = None) -> int:
    args = make_parser().parse_args(argv)
    try:
        stats = build_md_data(
            apns_tar=args.apns_tar,
            mbpi_tar=args.mbpi_tar,
            ca_bundle=args.ca_bundle,
            out_dir=args.out,
            sources_lock=args.sources_lock,
        )
    except MdDataError as exc:
        print(f"md_data_build: {exc}", file=sys.stderr)
        return 1
    print(
        f"MD_DATA_OK out={args.out} apncfg={stats['apncfg']} "
        f"plmn={stats['plmn']} tls={stats['tls']} ikev2={stats['ikev2']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
