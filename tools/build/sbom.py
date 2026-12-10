#!/usr/bin/env python3
"""Generate a minimal SPDX-style SBOM from source and toolchain locks."""
from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "check"))
from _common import ROOT


def read_tsv(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh, delimiter="\t"))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", default="out/sbom.spdx.json", help="output path (gitignored)")
    ap.add_argument("--created", default=None, help="ISO-8601 creation timestamp; defaults to SOURCE_DATE_EPOCH or now")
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
