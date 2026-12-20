#!/usr/bin/env python3
"""Generate a minimal SPDX-style SBOM from source and toolchain locks."""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "check"))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from _common import ROOT  # noqa: E402
from lglib.tsv import read_tsv_dicts  # noqa: E402


def read_tsv(path: Path) -> list[dict[str, str]]:
    return read_tsv_dicts(path, skip_comments=False)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", default="out/sbom.spdx.json", help="output path (gitignored)")
    ap.add_argument("--created", default=None, help="ISO-8601 creation timestamp; defaults to SOURCE_DATE_EPOCH or now")
    ap.add_argument("--v6-audit", default=None, help="optional v6-image-audit.json to include image packages")
    args = ap.parse_args()
    out = ROOT / args.out
    created = args.created
    if created is None:
        epoch = os.environ.get("SOURCE_DATE_EPOCH")
        if epoch:
            created = dt.datetime.fromtimestamp(int(epoch), dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        else:
            created = dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    out.parent.mkdir(parents=True, exist_ok=True)
    packages = []
    for row in read_tsv(ROOT / "sources.lock"):
        packages.append({
            "name": row["name"],
            "version": row["ref"],
            "downloadLocation": row["url"],
            "licenseConcluded": row["license"],
            "checksum": {"algorithm": "SHA256", "value": row["sha256"]},
            "sourceInfo": row["notes"],
        })
    if args.v6_audit:
        audit_path = Path(args.v6_audit)
        if not audit_path.is_absolute():
            audit_path = ROOT / audit_path
        audit_doc = json.loads(audit_path.read_text(encoding="utf-8"))
        sections = audit_doc.get("sections", {})
        seen = {(p["name"], p["version"]) for p in packages}
        v6_entries = []
        lic_entries = sections.get("licenses", {}).get("entries")
        if isinstance(lic_entries, list) and lic_entries:
            v6_entries.extend(lic_entries)
        list_pkgs = sections.get("list", {}).get("packages")
        if isinstance(list_pkgs, list):
            v6_entries.extend(list_pkgs)
        elif isinstance(list_pkgs, dict):
            for name, ver in list_pkgs.items():
                v6_entries.append({"name": name, "version": str(ver)})
        for entry in sorted(v6_entries, key=lambda x: (str(x.get("name", "")), str(x.get("version", "")))):
            name = str(entry.get("name", "")).strip()
            ver = str(entry.get("version", "")).strip()
            if not name or (name, ver) in seen:
                continue
            seen.add((name, ver))
            lics = entry.get("licenses") or []
            lic_str = " AND ".join(str(x) for x in lics) if isinstance(lics, list) and lics else "NOASSERTION"
            packages.append({
                "name": name,
                "version": ver or "unknown",
                "downloadLocation": "NOASSERTION",
                "licenseConcluded": lic_str,
                "sourceInfo": "v6-image-audit",
            })
    doc = {
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "name": "fiberhome-lg6151m-firmware",
        "documentNamespace": "https://example.invalid/spdx/fiberhome-lg6151m-firmware-" + created.replace(":", "").replace("-", ""),
        "creationInfo": {"created": created, "creators": ["Tool: tools/build/sbom.py"]},
        "packages": packages,
    }
    # Bytes are the release's identity: a Windows text-mode write would turn every
    # \n into \r\n and the manifest would hash a file git then normalises.
    out.write_text(json.dumps(doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8",
                   newline="\n")
    print(f"wrote {out} ({len(packages)} packages)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
