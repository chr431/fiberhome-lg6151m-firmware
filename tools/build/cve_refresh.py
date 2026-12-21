#!/usr/bin/env python3
"""Fetch the advisory view for the SBOM's components into a draft under _local/.

This is the operator's step ('make cve-refresh'), never a gate: it needs the
network, so 'make check' must not run it. It reads sources.lock (the SBOM's
component list) and packages/cve-components.tsv (which feed, if any, can be
asked about each component), asks OSV, and writes a TSV draft.

The draft is not a decision and is never a committed file: every row it writes
carries status "open" and an empty basis, because nobody has judged it yet.
The operator triages the draft into packages/cve-advisories.tsv by hand, and
the gate judges *that* file. An untriaged row copied over unchanged fails the
gate (rule advisory-untriaged), which is the point: the fetch forces a review,
it does not replace one.

Why the gate does not depend on this tool: docs/reference/cve-gate.md says it
at length - the short version is that CI has no network, and a gate whose
answer depends on an HTTP call changes verdict between two runs of one tree.

Owner: docs/reference/cve-gate.md.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OSV_QUERY = "https://api.osv.dev/v1/query"

COLUMNS = ["advisory", "component", "severity", "status", "affects", "basis", "source", "checked"]

# CVSS v3.1 base metric weights (FIRST spec, section 7.4).
AV = {"N": 0.85, "A": 0.62, "L": 0.55, "P": 0.2}
AC = {"L": 0.77, "H": 0.44}
PR_UNCHANGED = {"N": 0.85, "L": 0.62, "H": 0.27}
PR_CHANGED = {"N": 0.85, "L": 0.68, "H": 0.5}
UI = {"N": 0.85, "R": 0.62}
CIA = {"H": 0.56, "L": 0.22, "N": 0.0}
BANDS = [(9.0, "critical"), (7.0, "high"), (4.0, "medium"), (0.1, "low")]


def roundup(value: float) -> float:
    """CVSS 3.1 roundup: the smallest one-decimal number >= value (spec appendix A)."""
    scaled = value * 10
    if abs(scaled - round(scaled)) < 1e-9:
        return round(scaled) / 10
    return (math.floor(scaled) + 1) / 10


def base_score(vector: str) -> float | None:
    """CVSS v3.1 base score of a vector string, or None if it cannot be read."""
    if not vector.startswith("CVSS:3."):
        return None
    metrics: dict[str, str] = {}
    for part in vector.split("/")[1:]:
        if ":" not in part:
            return None
        key, value = part.split(":", 1)
        metrics[key] = value
    try:
        scope_changed = metrics["S"] == "C"
        iss = 1 - ((1 - CIA[metrics["C"]]) * (1 - CIA[metrics["I"]]) * (1 - CIA[metrics["A"]]))
        if scope_changed:
            impact = 7.52 * (iss - 0.029) - 3.25 * (iss - 0.02) ** 15
        else:
            impact = 6.42 * iss
        exploitability = (8.22 * AV[metrics["AV"]] * AC[metrics["AC"]]
                          * (PR_CHANGED if scope_changed else PR_UNCHANGED)[metrics["PR"]]
                          * UI[metrics["UI"]])
    except KeyError:
        return None
    if impact <= 0:
        return 0.0
    if scope_changed:
        return roundup(min(1.08 * (impact + exploitability), 10))
    return roundup(min(impact + exploitability, 10))


def severity_band(vector: str | None) -> str:
    """low|medium|high|critical for a CVSS v3 vector; unknown when it cannot be rated."""
    if not vector:
        return "unknown"
    score = base_score(vector)
    if score is None:
        return "unknown"
    for floor, band in BANDS:
        if score >= floor:
            return band
    return "low"


def affected_text(entry: dict, ecosystem: str, package: str) -> str:
    """The feed's own range words for our package, e.g. 'introduced=0 fixed=2.94'."""
    for affected in entry.get("affected") or []:
        pkg = affected.get("package") or {}
        if pkg.get("ecosystem") != ecosystem or pkg.get("name") != package:
            continue
        words = []
        for rng in affected.get("ranges") or []:
            for event in rng.get("events") or []:
                for key, value in event.items():
                    words.append("%s=%s" % (key, value))
        return " ".join(words) if words else "-"
    return "-"


def vector_of(entry: dict) -> str | None:
    """The first CVSS v3 vector the advisory states, if any."""
    for item in entry.get("severity") or []:
        if item.get("type", "").startswith("CVSS_V3"):
            return item.get("score")
    return None


def rows_for(entry: dict, component: str, ecosystem: str, package: str, checked: str) -> dict:
    """One draft row for one advisory: open, unbased, and honest about the band."""
    return {
        "advisory": entry.get("id", ""),
        "component": component,
        "severity": severity_band(vector_of(entry)),
        "status": "open",
        "affects": affected_text(entry, ecosystem, package),
        "basis": "-",
        "source": "OSV/%s" % ecosystem,
        "checked": checked,
    }


def osv_query(name: str, ecosystem: str, version: str, timeout: float) -> list[dict]:
    """Ask OSV one package/version question; OSV does the range arithmetic."""
    if not OSV_QUERY.startswith("https://"):
        raise ValueError(f"cve_refresh: refusing non-HTTPS OSV endpoint {OSV_QUERY!r}")
    body = json.dumps({"package": {"name": name, "ecosystem": ecosystem},
                       "version": version}).encode("utf-8")
    last = None
    for attempt in range(4):
        request = urllib.request.Request(OSV_QUERY, data=body,
                                         headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:  # noqa: S310
                return json.loads(response.read().decode("utf-8")).get("vulns") or []
        except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as exc:
            last = exc
            time.sleep(1.5 * (attempt + 1))
    raise SystemExit("cve_refresh: OSV query for %s/%s %s failed: %s"
                     % (ecosystem, name, version, last))


def read_tsv(path: Path) -> list[dict[str, str]]:
    tools_dir = str(Path(__file__).resolve().parents[1])
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    from lglib.tsv import read_tsv_dicts
    return read_tsv_dicts(path)


def read_components(path: Path) -> dict[str, dict[str, str]]:
    out = {}
    for row in read_tsv(path):
        if row.get("component") == "component":
            continue
        out[row["component"]] = row
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=str(ROOT), help="tree root (default: this checkout)")
    ap.add_argument("--out", default="_local/cve/advisories-draft.tsv",
                    help="draft path, relative to --root (never a committed file)")
    ap.add_argument("--timeout", type=float, default=30.0, help="seconds per OSV query")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    root = Path(args.root)
    out = root / args.out
    if "packages" in out.parts:
        raise SystemExit("cve_refresh: refusing to write a draft into packages/: "
                         "the operator triages %s by hand" % out)
    sources = read_tsv(root / "sources.lock")
    components = read_components(root / "packages" / "cve-components.tsv")
    checked = dt.date.today().isoformat()

    rows: list[dict] = []
    notes: list[str] = []
    queried = skipped = 0
    for source in sources:
        name, version = source["name"], source["ref"]
        declared = components.get(name, {})
        if declared.get("advisory_version", "sbom") != "sbom":
            skipped += 1
            notes.append("# skipped %s: the SBOM states no release version (%r)"
                         % (name, version))
            continue
        feed = declared.get("feed", "-")
        if feed in ("", "-") or "/" not in feed:
            skipped += 1
            notes.append("# skipped %s: no feed row in packages/cve-components.tsv" % name)
            continue
        ecosystem, package = feed.split("/", 1)
        vulns = osv_query(package, ecosystem, version, args.timeout)
        queried += 1
        notes.append("# queried %s %s/%s %s -> %d advisories"
                     % (name, ecosystem, package, version, len(vulns)))
        for entry in vulns:
            rows.append(rows_for(entry, name, ecosystem, package, checked))

    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("w", encoding="utf-8", newline="\n") as fh:
        fh.write("# cve.advisories.draft.v1 - generated by tools/build/cve_refresh.py\n")
        fh.write("# queried %s; %d components, %d advisories, %d skipped\n"
                 % (checked, queried, len(rows), skipped))
        fh.write("#\n# Every row here is UNTRIAGED: status is open, basis is -, severity is\n")
        fh.write("# the CVSS band the feed's own vector gives (or unknown). Move the rows that\n")
        fh.write("# matter into packages/cve-advisories.tsv and fill status, basis and, where\n")
        fh.write("# the band is high or critical, an accepted exception. Copying a row across\n")
        fh.write("# unchanged fails the gate with rule advisory-untriaged.\n#\n")
        for note in notes:
            fh.write(note + "\n")
        fh.write("#\n")
        fh.write("\t".join(COLUMNS) + "\n")
        for row in rows:
            fh.write("\t".join(row[column] for column in COLUMNS) + "\n")

    if not args.quiet:
        print("cve_refresh: wrote %s (%d components queried, %d advisories, %d skipped)"
              % (args.out, queried, len(rows), skipped))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
