#!/usr/bin/env python3
"""Generate and verify a V6 image-package CVE view TSV from v6-image-audit.json."""

from __future__ import annotations

import argparse
import csv
import io
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
COLUMNS = ("package", "version", "licenses", "source_pin")


def _source_pin(name: str) -> str:
    if name == "luci-theme-aurora" or name.startswith("luci-theme-aurora-"):
        return "luci-theme-aurora-1e0488f3"
    if name.startswith("lg6151m") or name.startswith("luci-app-lg6151m") or name == "luci.lg6151m":
        return "repo-feed"
    return "openwrt-upstream"


def extract_rows(audit_path: Path) -> list[dict[str, str]]:
    """Extract sorted package rows from a v6-image-audit.json document."""
    if not audit_path.is_file():
        raise FileNotFoundError(f"v6-image-audit.json not found: {audit_path}")
    doc = json.loads(audit_path.read_text(encoding="utf-8"))
    sections = doc.get("sections", {})
    lic_entries = sections.get("licenses", {}).get("entries")
    pkg_list = sections.get("list", {}).get("packages")

    rows: list[dict[str, str]] = []
    if isinstance(lic_entries, list) and lic_entries:
        for entry in lic_entries:
            name = str(entry.get("name", "")).strip()
            version = str(entry.get("version", "")).strip()
            licenses = entry.get("licenses") or []
            if not name or not version:
                raise ValueError(f"v6-image-audit package missing name/version: {entry!r}")
            lic_str = ", ".join(str(x).strip() for x in licenses if str(x).strip()) or "NOASSERTION"
            rows.append({
                "package": name,
                "version": version,
                "licenses": lic_str,
                "source_pin": _source_pin(name),
            })
    elif isinstance(pkg_list, list) and pkg_list:
        for entry in pkg_list:
            if isinstance(entry, dict):
                name = str(entry.get("name", "")).strip()
                version = str(entry.get("version", "")).strip()
            else:
                name = str(entry).strip()
                version = "unknown"
            if not name or not version:
                raise ValueError(f"v6-image-audit package missing name/version: {entry!r}")
            rows.append({
                "package": name,
                "version": version,
                "licenses": "NOASSERTION",
                "source_pin": _source_pin(name),
            })
    else:
        raise ValueError(f"v6-image-audit.json has no package entries: {audit_path}")

    rows.sort(key=lambda r: r["package"])
    return rows


def format_tsv(rows: list[dict[str, str]]) -> str:
    """Serialize package rows into a deterministic TSV string."""
    buf = io.StringIO()
    writer = csv.DictWriter(buf, fieldnames=list(COLUMNS), delimiter="\t", lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)
    return buf.getvalue()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--audit",
        default="_local/work/v6-stage/v6-image-audit.json",
        help="path to v6-image-audit.json",
    )
    ap.add_argument("--out", help="write TSV view to PATH (or compare when --check is set)")
    ap.add_argument(
        "--check",
        action="store_true",
        help="validate the audit package table (and compare against --out if given)",
    )
    args = ap.parse_args(argv)

    audit_path = Path(args.audit)
    if not audit_path.is_absolute():
        audit_path = ROOT / audit_path

    try:
        rows = extract_rows(audit_path)
    except (FileNotFoundError, ValueError, json.JSONDecodeError) as exc:
        print(f"v6_cve_view: ERROR {exc}", file=sys.stderr)
        return 1

    tsv = format_tsv(rows)
    if args.check:
        if args.out:
            out_path = Path(args.out)
            if not out_path.is_absolute():
                out_path = ROOT / out_path
            if not out_path.is_file():
                print(f"v6_cve_view: ERROR missing view file {out_path}", file=sys.stderr)
                return 1
            if out_path.read_text(encoding="utf-8") != tsv:
                print(f"v6_cve_view: ERROR view drift in {out_path}", file=sys.stderr)
                return 1
        print(f"v6_cve_view: OK ({len(rows)} packages)")
        return 0

    if args.out:
        out_path = Path(args.out)
        if not out_path.is_absolute():
            out_path = ROOT / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(tsv, encoding="utf-8")
        print(f"v6_cve_view: wrote {out_path} ({len(rows)} packages)")
    else:
        sys.stdout.write(tsv)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
