#!/usr/bin/env python3
"""Judge the SBOM against the reviewed advisory view; fail on an unhandled finding.

The rule this gate enforces is docs/reference/cve-gate.md section 2. It has
eight clauses, and every failure names the clause it is:

  table                  a state file is malformed, or contradicts itself
  component-orphan       a row names a component the SBOM does not list
  advisory-untriaged     an advisory is still open: nobody has judged it
  advisory-unrated       an advisory applies and its severity was never set
  advisory-unaccepted    an advisory applies at high or critical with no
                         accepted, unexpired exception
  unversioned-clearance  an advisory was cleared by version against a
                         component whose version the SBOM cannot state
  exception-invalid      an exception has no reason, no owner, no date, or
                         names no advisory row
  exception-expired      an exception's expiry date has passed

The SBOM is the set being judged: it is sources.lock, the same file
tools/build/sbom.py turns into out/sbom.spdx.json, read here rather than
regenerated so the join key cannot drift from the SBOM's package names.

Nothing here talks to the network. The view is aged: a judgement older than
MAX_ADVISORY_AGE_DAYS fails as advisory-stale, because a gate that never ages
is blind by design (audit W6). The fetch is tools/build/cve_refresh.py
(make cve-refresh), an operator's step; this gate reads only what a reviewer
committed. Why that split exists, and the schedule for refreshing, is
docs/reference/cve-gate.md section 4.

Owner: docs/reference/cve-gate.md; the capability is checklist row 65 (X05).
"""
from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import re
import sys
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT

COMPONENTS = "packages/cve-components.tsv"
ADVISORIES = "packages/cve-advisories.tsv"
EXCEPTIONS = "packages/cve-exceptions.tsv"
SOURCES = "sources.lock"

# The charter's quarterly refresh plus a month of slack. A view older than
# this fails: a gate that never ages reports OK over a repository nobody has
# looked at for a year (audit W6).
MAX_ADVISORY_AGE_DAYS = 120

COMPONENT_COLUMNS = ["component", "advisory_version", "feed", "basis"]
ADVISORY_COLUMNS = ["advisory", "component", "severity", "status", "affects", "basis",
                    "source", "checked"]
EXCEPTION_COLUMNS = ["advisory", "reason", "owner", "accepted", "expires"]

# Version stateability is a declared fact, never a guess from the string: a pin
# that is a 40-hex commit is not a release version, and a door that defaults to
# "matchable" is a door somebody will walk through.
COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")
FEED_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._:-]*/[A-Za-z0-9][A-Za-z0-9._+-]*$")
ADVISORY_RE = re.compile(r"^[A-Za-z][A-Za-z0-9._:-]*$")

VERSION_STATES = {"sbom", "unknown"}
SEVERITIES = {"low", "medium", "high", "critical", "unknown"}
GATING = {"high", "critical"}
STATUSES = {"open", "applies", "not-affected", "fixed"}
CLEARED = {"not-affected", "fixed"}
TRIAGED = {"applies", "not-affected", "fixed"}


class TableError(Exception):
    """A state file that cannot be read as what it claims to be."""

    def __init__(self, where: str, message: str):
        super().__init__("%s: %s" % (where, message))
        self.where = where
        self.message = message

    @property
    def rule(self) -> str:
        return "table"


def read_tsv(path: Path, columns: list[str]) -> list[dict[str, str]]:
    """Rows of a comment-headed TSV; a header row repeating the column names is skipped."""
    if not path.is_file():
        raise TableError(path.name, "missing state file")
    kept = [(number, line) for number, line in
            enumerate(path.read_text(encoding="utf-8").splitlines(), 1)
            if line.strip() and not line.startswith("#")]
    if not kept:
        raise TableError(path.name, "no header row")
    reader = csv.DictReader([line for _number, line in kept], delimiter="\t")
    if reader.fieldnames != columns:
        raise TableError(path.name, "header %r is not %r" % (reader.fieldnames, columns))
    rows = []
    for (number, _line), row in zip(kept[1:], reader, strict=True):
        row["_line"] = str(number)  # the line number in the file, comments included
        rows.append(row)
    return rows


def parse_date(value: str) -> dt.date | None:
    try:
        return dt.date.fromisoformat(value)
    except (TypeError, ValueError):
        return None


def parse_sbom(path: Path) -> dict[str, str]:
    """name -> version, exactly the two fields tools/build/sbom.py puts in the SBOM."""
    if not path.is_file():
        raise TableError(path.name, "missing lock file")
    with path.open(encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh, delimiter="\t")
        if not reader.fieldnames or "name" not in reader.fieldnames or "ref" not in reader.fieldnames:
            raise TableError(path.name, "no name/ref columns")
        return {row["name"]: row["ref"] for row in reader if row.get("name")}


def parse_components(path: Path) -> dict[str, dict[str, str]]:
    out: dict[str, dict[str, str]] = {}
    for row in read_tsv(path, COMPONENT_COLUMNS):
        name = row["component"]
        if name in out:
            raise TableError(path.name, "duplicate component %r" % name)
        out[name] = row
    return out


def advisory_rows(path: Path) -> list[dict[str, str]]:
    return read_tsv(path, ADVISORY_COLUMNS)


def exception_rows(path: Path) -> list[dict[str, str]]:
    return read_tsv(path, EXCEPTION_COLUMNS)


def version_state(component: str, components: dict[str, dict[str, str]],
                  sbom: dict[str, str]) -> str:
    """'sbom' unless the component's own row says the SBOM states no version."""
    row = components.get(component)
    return row["advisory_version"] if row else "sbom"


def check(sbom: dict[str, str], components: dict[str, dict[str, str]],
          advisories: list[dict[str, str]], exceptions: list[dict[str, str]],
          today: dt.date, refreshed: dt.date | None = None) -> list[tuple[str, str]]:
    """Every clause of the rule, applied to one tree; returns (rule, message) pairs."""
    errors: list[tuple[str, str]] = []

    def fail(rule: str, message: str) -> None:
        errors.append((rule, message))

    # The component table: what the SBOM can be asked about. A row for a
    # component the SBOM does not list is stale bookkeeping, not a detail.
    for name, row in sorted(components.items()):
        where = "packages/cve-components.tsv line %s (%s)" % (row["_line"], name)
        if name not in sbom:
            fail("component-orphan", "%s: the SBOM does not list this component" % where)
            continue
        state = row["advisory_version"]
        if state not in VERSION_STATES:
            fail("table", "%s: advisory_version %r is not sbom|unknown" % (where, state))
            continue
        if state == "unknown" and row["basis"] in ("", "-"):
            fail("table", "%s: advisory_version unknown needs a basis" % where)
        if state == "sbom" and COMMIT_RE.match(sbom[name]):
            fail("table", "%s: declares advisory_version sbom, but sources.lock pins "
                         "the commit %s, which is not a release version"
                 % (where, sbom[name]))
        feed = row["feed"]
        if feed not in ("", "-") and not FEED_RE.match(feed):
            fail("table", "%s: feed %r is not <ecosystem>/<package>" % (where, feed))

    # Exceptions first: an advisory's disposition depends on whether one holds.
    accepted: dict[str, dict[str, str]] = {}
    for row in exceptions:
        where = "packages/cve-exceptions.tsv line %s (%s)" % (row["_line"], row["advisory"])
        if not ADVISORY_RE.match(row["advisory"]):
            fail("exception-invalid", "%s: advisory id %r is not an id" % (where, row["advisory"]))
            continue
        if row["advisory"] in accepted:
            fail("exception-invalid", "%s: a second exception for the same advisory" % where)
            continue
        accepted[row["advisory"]] = row
        if row["reason"] in ("", "-"):
            fail("exception-invalid", "%s: an acceptance without a reason is not one" % where)
        if row["owner"] in ("", "-"):
            fail("exception-invalid", "%s: no owner signed it" % where)
        made = parse_date(row["accepted"])
        expires = parse_date(row["expires"])
        if not made or not expires:
            fail("exception-invalid", "%s: accepted/expires must be YYYY-MM-DD" % where)
            continue
        if expires < made:
            fail("exception-invalid", "%s: expires %s is before accepted %s"
                 % (where, row["expires"], row["accepted"]))
        elif today > expires:
            fail("exception-expired", "%s: expired on %s; an exception that has run out "
                                      "is an unreviewed acceptance still being relied on"
                 % (where, row["expires"]))

    # The advisory view. An empty table with no fresh `# refreshed: YYYY-MM-DD`
    # stamp must NOT stay green forever (audit W6).
    if not advisories:
        if refreshed is None:
            fail("advisory-stale",
                 "packages/cve-advisories.tsv is empty and lacks '# refreshed: YYYY-MM-DD' "
                 "(refresh with make cve-refresh or record the reviewed date)")
        elif refreshed > today:
            fail("advisory-stale",
                 "packages/cve-advisories.tsv refreshed %s is in the future (today %s)"
                 % (refreshed.isoformat(), today.isoformat()))
        elif (today - refreshed).days > MAX_ADVISORY_AGE_DAYS:
            fail("advisory-stale",
                 "packages/cve-advisories.tsv refreshed %s is %d days old (max %d)"
                 % (refreshed.isoformat(), (today - refreshed).days, MAX_ADVISORY_AGE_DAYS))

    seen: set[str] = set()
    for row in advisories:
        where = "packages/cve-advisories.tsv line %s (%s)" % (row["_line"], row["advisory"])
        if not ADVISORY_RE.match(row["advisory"]):
            fail("table", "%s: advisory id %r is not an id" % (where, row["advisory"]))
        elif row["advisory"] in seen:
            fail("table", "%s: a second row for the same advisory" % where)
        seen.add(row["advisory"])
        if not row["affects"]:
            fail("table", "%s: affects is empty; record the range the feed stated" % where)
        checked = parse_date(row["checked"])
        if checked is None:
            fail("table", "%s: checked must be YYYY-MM-DD" % where)
        else:
            age = (today - checked).days
            if age > MAX_ADVISORY_AGE_DAYS:
                fail("advisory-stale",
                     "%s: checked %s is %d days old (max %d); refresh with make "
                     "cve-refresh and triage, do not edit the date"
                     % (where, row["checked"], age, MAX_ADVISORY_AGE_DAYS))
        if row["severity"] not in SEVERITIES:
            fail("table", "%s: severity %r is not %s"
                 % (where, row["severity"], "|".join(sorted(SEVERITIES))))
            continue
        if row["status"] not in STATUSES:
            fail("table", "%s: status %r is not %s"
                 % (where, row["status"], "|".join(sorted(STATUSES))))
            continue
        if row["component"] not in sbom:
            fail("component-orphan", "%s: the SBOM does not list %r"
                 % (where, row["component"]))
            continue
        if row["status"] == "open":
            fail("advisory-untriaged", "%s: status open - the fetch recorded it, no "
                                       "reviewer judged it" % where)
            continue
        if row["basis"] in ("", "-"):
            fail("table", "%s: a triaged row states its basis" % where)
        if row["status"] == "applies" and row["severity"] == "unknown":
            fail("advisory-unrated", "%s: applies, but severity is unknown; a finding "
                                     "cannot be under a threshold nobody measured" % where)
        if row["status"] == "applies" and row["severity"] in GATING:
            if row["advisory"] not in accepted:
                fail("advisory-unaccepted", "%s: applies at %s with no accepted "
                                            "exception" % (where, row["severity"]))
        if row["status"] in CLEARED and version_state(row["component"], components, sbom) == "unknown":
            fail("unversioned-clearance", "%s: cleared by version, but the SBOM states "
                                          "no version for %s - there is nothing to be "
                                          "outside the range" % (where, row["component"]))

    # An exception for an advisory nobody recorded is a decision about nothing.
    advisory_ids = {row["advisory"] for row in advisories}
    for advisory, row in sorted(accepted.items()):
        if advisory not in advisory_ids:
            fail("exception-invalid", "packages/cve-exceptions.tsv line %s (%s): names no "
                                      "advisory row" % (row["_line"], advisory))
    return errors


def _read_refreshed_date(adv_path: Path) -> dt.date | None:
    if not adv_path.is_file():
        return None
    for ln in adv_path.read_text(encoding="utf-8", errors="replace").splitlines():
        m_ref = re.match(r"^#\s*refreshed:\s*(\d{4}-\d{2}-\d{2})\s*$", ln.strip())
        if m_ref:
            return parse_date(m_ref.group(1))
    return None


def run(root: Path, today: dt.date):
    """Parse the four inputs under root and judge them; raises TableError."""
    sbom = parse_sbom(root / SOURCES)
    components = parse_components(root / COMPONENTS)
    advisories = advisory_rows(root / ADVISORIES)
    exceptions = exception_rows(root / EXCEPTIONS)
    refreshed = _read_refreshed_date(root / ADVISORIES)
    return sbom, components, advisories, exceptions, check(sbom, components, advisories,
                                                           exceptions, today, refreshed=refreshed)


def record(sbom, components, advisories, exceptions, errors, today: dt.date) -> dict:
    """The run as a JSON record, for an evidence directory."""
    by_component: dict[str, int] = {}
    for row in advisories:
        by_component[row["component"]] = by_component.get(row["component"], 0) + 1
    accepted = {row["advisory"]: row for row in exceptions}
    return {
        "tool": "tools/check/cvecheck.py",
        "rule": "docs/reference/cve-gate.md section 2",
        "checked": today.isoformat(),
        "verdict": "fail" if errors else "ok",
        "counts": {"components": len(sbom), "advisories": len(advisories),
                   "exceptions": len(exceptions), "errors": len(errors)},
        "components": [
            {"component": name, "version": version,
             "advisory_version": version_state(name, components, sbom),
             "advisories": by_component.get(name, 0)}
            for name, version in sorted(sbom.items())],
        "advisories": [
            {"advisory": row["advisory"], "component": row["component"],
             "severity": row["severity"], "status": row["status"],
             "exception": accepted.get(row["advisory"], {}).get("expires", "-")}
            for row in advisories],
        "exceptions": [
            {"advisory": row["advisory"], "owner": row["owner"],
             "accepted": row["accepted"], "expires": row["expires"]}
            for row in exceptions],
        "errors": [{"rule": rule, "message": message} for rule, message in errors],
    }


V6_VIEW_COLUMNS = ["package", "version", "licenses", "source_pin"]


def parse_v6_view(path: Path) -> list[dict[str, str]]:
    """Read and validate a V6 image-package CVE view TSV generated by v6_cve_view.py."""
    rows = read_tsv(path, V6_VIEW_COLUMNS)
    if not rows:
        raise TableError("v6-view", f"{path.name}: empty V6 package view")
    seen: set[str] = set()
    for row in rows:
        pkg = row["package"]
        ver = row["version"]
        if not pkg or not ver:
            raise TableError("v6-view", f"{path.name} line {row['_line']}: missing package/version")
        if pkg in seen:
            raise TableError("v6-view", f"{path.name} line {row['_line']}: duplicate package {pkg!r}")
        seen.add(pkg)
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=str(ROOT), help="tree root (default: this checkout)")
    ap.add_argument("--v6-view", metavar="PATH",
                    help="also validate a V6 image-package CVE view TSV")
    ap.add_argument("--json", metavar="PATH",
                    help="write the run as a JSON record to PATH (an evidence artifact)")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    root = Path(args.root)
    today = dt.date.today()
    try:
        sbom, components, advisories, exceptions, errors = run(root, today)
        v6_rows = []
        if args.v6_view:
            v6_path = Path(args.v6_view)
            if not v6_path.is_absolute():
                v6_path = root / v6_path
            v6_rows = parse_v6_view(v6_path)
    except TableError as exc:
        print("ERROR cvecheck: %s: %s" % (exc.rule, exc))
        print("cvecheck: FAIL (1 errors, first rule: %s)" % exc.rule)
        return 1

    unversioned = [name for name in sorted(sbom)
                   if version_state(name, components, sbom) == "unknown"]
    if unversioned and not args.quiet:
        print("cvecheck: %d of %d components have no version the SBOM can state: %s"
              % (len(unversioned), len(sbom), ", ".join(unversioned)))
    for rule, message in errors:
        print("ERROR cvecheck: %s: %s" % (rule, message))
    if args.json:
        target = Path(args.json)
        if not target.is_absolute():
            target = root / target
        target.parent.mkdir(parents=True, exist_ok=True)
        payload = record(sbom, components, advisories, exceptions, errors, today)
        if v6_rows:
            payload["counts"]["v6_view_packages"] = len(v6_rows)
        target.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        if not args.quiet:
            print("cvecheck: run record at %s" % args.json)
    if errors:
        print("cvecheck: FAIL (%d errors, first rule: %s)" % (len(errors), errors[0][0]))
        return 1
    if v6_rows and not args.quiet:
        print("cvecheck: v6-view OK (%d packages)" % len(v6_rows))
    print("cvecheck: OK (%d components, %d advisories, %d exceptions)"
          % (len(sbom), len(advisories), len(exceptions)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
