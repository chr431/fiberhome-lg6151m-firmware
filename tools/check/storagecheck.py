#!/usr/bin/env python3
"""Validate the /data storage budget table and that no writer escapes it.

Three rules, each one a defect that would otherwise reach a device:

1. The arithmetic holds: the class caps sum to no more than total_cap_bytes,
   and total_cap_bytes plus reserve_bytes fits inside the partition. A budget
   that does not fit the disk it describes is a wish, not a budget.
2. Every class is well formed: an absolute path under /data, a positive cap,
   and a rule for what happens when it is full (a cap alone, or keep_newest).
3. No writer escapes: every /data/v5/<segment> path that tracked code names is
   either a class in the table or in SMALL below, the directories whose files
   are tiny and bounded by their own logic. A new large writer therefore fails
   this check instead of filling the partition one release later.

Owner: docs/reference/storage-budget.md; the decision: ADR-0017.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT
TABLE = ROOT / "configs" / "storage" / "classes.tsv"

# /data/v5/<segment> paths that are not budget classes because every file in
# them is small and bounded by its own code: the runtime state directory, the
# secret, the daemon binaries and the config drop-ins. The incident ledger is
# NOT here any more: it has the `incidents` class, because retention owns it
# (ADR-0018 rule 7) and the class is the ceiling the writer stays under.
# Each entry is a writer that is small by construction, and the reason is the
# point: a new /data/v5 path has to be argued for here or given a class.
SMALL = {
    "run",            # tmpfs-backed runtime state, pidfiles, sockets
    "etc",            # config drop-ins written whole
    "cfg",            # v5cfg plans
    "state",          # v5netd's applied state file
    "net",            # v5nft's rendered ruleset
    "dropbear",       # host keys
    "secrets",        # the WiFi PSK and friends
    "bin",            # operator-staged binaries on /data
    "modem",          # the vendor bundle, fixed size by definition
    "modules",        # staged .ko set
    "firmware",       # staged firmware
    "tmp",            # scratch, emptied by tools
    "stage",          # transient push staging
    "dnsmasq.conf",   # one file, written whole
    "dnsmasq.d",
    "dnsmasq.leases",
    "storage.pin",
}
SMALL_FILES = {"storage.pin"}

PATH_RE = re.compile(r"/data/v5/([A-Za-z0-9_.-]+)")


def parse_table(path: Path = TABLE):
    reserve = total = partition = None
    classes = []
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        raw = line.rstrip("\n")
        if not raw.strip():
            continue
        if raw.startswith("#"):
            m = re.match(r"#\s*(reserve_bytes|total_cap_bytes|partition_bytes)\s+(\d+)", raw)
            if m:
                if m.group(1) == "reserve_bytes":
                    reserve = int(m.group(2))
                elif m.group(1) == "total_cap_bytes":
                    total = int(m.group(2))
                else:
                    partition = int(m.group(2))
            continue
        fields = raw.split("\t")
        if len(fields) != 7:
            raise SystemExit("storagecheck: line %d: a class row needs 7 fields" % number)
        if fields[0] == "class":
            continue
        classes.append({
            "name": fields[0], "path": fields[1], "glob": fields[2],
            "cap": int(fields[3]), "keep": int(fields[4]), "order": int(fields[5]),
            "owner": fields[6],
        })
    return reserve, total, partition, classes


def check(reserve, total, partition, classes) -> list[str]:
    errors: list[str] = []
    if not reserve:
        errors.append("no reserve_bytes line: the partition has no floor")
    if not total:
        errors.append("no total_cap_bytes line: /data/v5 has no ceiling")
    if not partition:
        errors.append("no partition_bytes line: the budget cannot be compared with the disk")
    if not classes:
        errors.append("no class rows")
        return errors

    names = set()
    for c in classes:
        if c["name"] in names:
            errors.append("class %s: duplicate name" % c["name"])
        names.add(c["name"])
        if not c["path"].startswith("/data/"):
            errors.append("class %s: path %s is not under /data" % (c["name"], c["path"]))
        if c["cap"] <= 0:
            errors.append("class %s: cap must be positive" % c["name"])
        if c["keep"] == 0 and c["order"] == 0:
            errors.append("class %s: uncounted and never yielding means unbounded" % c["name"])
        if c["order"] < 0:
            errors.append("class %s: evict_order must be >= 0" % c["name"])

    caps = sum(c["cap"] for c in classes)
    if total and caps > total:
        errors.append("the caps sum to %d B, past total_cap_bytes %d B" % (caps, total))
    if total and reserve and partition and total + reserve > partition:
        errors.append(
            "total_cap_bytes %d + reserve_bytes %d does not fit the %d B partition"
            % (total, reserve, partition))
    if reserve and partition and reserve >= partition // 4:
        errors.append("reserve_bytes is %d of a %d B partition: over a quarter"
                      % (reserve, partition))
    return errors


def uncovered_writers(classes, roots=("src", "rootfs")) -> list[str]:
    """Every /data/v5/<segment> named in tracked code must be accounted for."""
    covered = set(SMALL) | SMALL_FILES
    for c in classes:
        first = c["path"].split("/")[3] if c["path"].count("/") >= 3 else ""
        if first:
            covered.add(first)
        # a class may also name a glob under /data/v5 itself, e.g. boot-*.img
        if c["glob"] not in ("*", "") and not c["glob"].startswith("*"):
            covered.add(re.sub(r"[*?].*$", "", c["glob"]).rstrip("-."))
    found = {}
    for root in roots:
        for path in (ROOT / root).rglob("*"):
            if not path.is_file() or path.suffix in {".png", ".jpg", ".bin", ".pyc", ".md"}:
                continue
            if "__pycache__" in path.parts:
                continue
            try:
                text = path.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for m in PATH_RE.finditer(text):
                segment = m.group(1)
                if segment in covered:
                    continue
                found.setdefault(segment, set()).add(path.relative_to(ROOT).as_posix())
    return ["/data/v5/%s (named in %s)" % (k, ", ".join(sorted(v)[:3]))
            for k, v in sorted(found.items())]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    reserve, total, partition, classes = parse_table()
    errors = check(reserve, total, partition, classes)
    errors += uncovered_writers(classes)
    for error in errors:
        print("ERROR storagecheck: " + error)
    if errors:
        print("storagecheck: FAIL (%d errors)" % len(errors))
        return 1
    if not args.quiet:
        caps = sum(c["cap"] for c in classes)
        print("storagecheck: OK (%d classes, caps %d B, total %d B, reserve %d B, partition %d B)"
              % (len(classes), caps, total, reserve, partition))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
