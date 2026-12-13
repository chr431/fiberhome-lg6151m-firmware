#!/usr/bin/env python3
"""Validate documentation structure: no front matter, title, index coverage, ADR status lines, and budgets."""
from __future__ import annotations

import argparse
import re
from pathlib import Path

from _common import DOCS, ROOT, TITLE_RE, docs_markdown, has_front_matter, parse_date, rel

CJK_RE = re.compile(r"[\u4e00-\u9fff]")
LOCALIZED_README_RE = re.compile(r"^README\.[A-Za-z0-9-]+\.md$")
MAX_CJK_RATIO = 0.05

DIR_NAME_RULES = {
    "adr": re.compile(r"^\d{4}-[a-z0-9-]+\.md$"),
    "incidents": re.compile(r"^\d{4}-\d{2}-\d{2}-[a-z0-9-]+\.md$"),
    "runbooks": re.compile(r"^[a-z0-9-]+\.md$"),
    "releases": re.compile(r"^v\d+\.\d+\.\d+.*\.md$"),
    "investigations": re.compile(r"^[a-z0-9-]+\.md$"),
    "reference": re.compile(r"^[a-z0-9-]+\.md$"),
}
NAME_EXEMPT = {
    ("reference", "V6_PARITY_MATRIX.md"),
}
PARITY_MATRIX_RE = re.compile(r"^V\d+_PARITY_MATRIX\.md$")


def naming_problems(rel_paths: list[str]) -> list[str]:
    """Enforce per-directory filename conventions and unique 4-digit ADR IDs."""
    out: list[str] = []
    adr_ids: dict[str, str] = {}
    for name in rel_paths:
        parts = Path(name).parts
        if len(parts) < 3 or parts[0] != "docs":
            continue
        if parts[1] == "archive" and len(parts) >= 4:
            cat, fname = parts[2], parts[-1]
        else:
            cat, fname = parts[1], parts[-1]
        if fname == "README.md" or (cat, fname) in NAME_EXEMPT or (
            cat == "reference" and PARITY_MATRIX_RE.match(fname)
        ):
            continue
        pat = DIR_NAME_RULES.get(cat)
        if pat and not pat.match(fname):
            out.append(f"{name}: filename does not match {cat}/ convention ({pat.pattern})")
        if cat == "adr" and len(fname) >= 4 and fname[:4].isdigit():
            adr_id = fname[:4]
            if adr_id in adr_ids:
                out.append(f"{name}: duplicate ADR ID {adr_id} (already used by {adr_ids[adr_id]})")
            else:
                adr_ids[adr_id] = name
    return out


def text_hygiene_problems(name: str, raw: bytes) -> list[str]:
    """Enforce ASCII paths, UTF-8 without BOM, LF-only, and trailing newline."""
    out: list[str] = []
    if not name.isascii():
        out.append(f"{name}: non-ASCII path")
    if raw.startswith(b"\xef\xbb\xbf"):
        out.append(f"{name}: UTF-8 BOM is forbidden")
    try:
        raw.decode("utf-8")
    except UnicodeDecodeError:
        out.append(f"{name}: not valid UTF-8")
    if b"\r" in raw:
        out.append(f"{name}: CRLF/CR line endings are forbidden (use LF)")
    if raw and not raw.endswith(b"\n"):
        out.append(f"{name}: missing trailing newline")
    return out


def language_problems(name: str, text: str) -> list[str]:
    """Enforce English primary language (localized README.<lang>.md is exempt)."""
    if LOCALIZED_README_RE.match(Path(name).name):
        return []
    out: list[str] = []
    m = TITLE_RE.search(text)
    if m and CJK_RE.search(m.group(1)):
        out.append(f"{name}: title must be English/ASCII")
    if text:
        ratio = len(CJK_RE.findall(text)) / len(text)
        if ratio >= MAX_CJK_RATIO:
            out.append(
                f"{name}: CJK ratio {ratio:.1%} >= {MAX_CJK_RATIO:.0%}; "
                "docs must be English (localized README.<lang>.md is exempt)"
            )
    return out

# An ADR states its status on one line, directly beneath the title: the state
# and the day the decision was taken. By 2026-12-12 four spellings had grown
# (a bare `Status:` line, `> **Accepted ...**`, `> **Status: ...**`, and
# nothing at all) and the template had no line to copy, so a new record could
# not be right by imitation. The states are the three the records use;
# amendment and supersession are not states - charter 3.1 owns those pointers,
# and a retired record's directory says the rest (charter 3.2). docs/archive/
# is exempt: the directory is the status there. A top note may be a blockquote
# (the house shape for one), so the line's own `> ` is markdown's, not a second
# spelling: the words that must be there are `Status: **<state> <date>**`.
ADR_STATES = ("draft", "proposed", "accepted")
ADR_STATUS_RE = re.compile(
    r"^(?:> )?Status: \*\*([a-z]+) (\d{4}-\d{2}-\d{2})\*\*(?:[\s.,;:]|$)")


def adr_status_problems(name: str, text: str) -> list[str]:
    """An ADR's first line beneath its title is `Status: **<state> <date>**`."""
    lines = text.splitlines()
    title = next((i for i, line in enumerate(lines) if line.startswith("# ")), None)
    if title is None:
        return []  # the missing-title rule owns that finding
    below = [line for line in lines[title + 1:] if line.strip()]
    expected = "Status: **<state> <YYYY-MM-DD>** (states: %s)" % ", ".join(ADR_STATES)
    if not below:
        return [f"{name}: no status line beneath the title; expected {expected} "
                "(docs/templates/adr.md)"]
    found = ADR_STATUS_RE.match(below[0])
    if not found:
        return [f"{name}: the first line beneath the title is not the status line; "
                f"expected {expected}, got {below[0][:70]!r}"]
    state, day = found.group(1), found.group(2)
    out = []
    if state not in ADR_STATES:
        out.append(f"{name}: unknown ADR state {state!r} (states: {', '.join(ADR_STATES)})")
    if parse_date(day) is None:
        out.append(f"{name}: {day} is not a calendar date (YYYY-MM-DD)")
    return out


# A doc is a claim about the tree it lives in. Two claims have a machine-checkable
# owner and are checked here: what the device runs (flash-state.tsv, ADR-0015) and
# where a superseded document points. Both were silent drift in 2026-11-16's audit.
# The whole version, pre-release and dev suffix included: the regex used to
# stop at the minor number, so a claim naming the image the box actually runs
# could never match (found 2026-11-22, with the first claim to name a dev
# image). The names are the charter's ladder (5.1): x.y.z, or x.y.z-alpha.N,
# beta.N, rc.N, each with an optional .dev.M. Not preceded by a digit or dot:
# the plain release is three bare numbers, and "15.0.0" is not a claim.
RELEASE_RE = re.compile(r"(?<![\d.])5\.0\.0(?:-(?:alpha|beta|rc)\.\d+(?:\.dev\.\d+)?)?")
DEVICE_CLAIM_RE = re.compile(
    r"\b(?:device|board)\b.{0,120}?\b(?:running|runs|carries|is\s+on)\b.{0,60}?"
    r"(?<![\d.])(5\.0\.0(?:-(?:alpha|beta|rc)\.[0-9A-Za-z.]+)?)",
    re.S,
)
# Release notes, investigations and ADRs are dated records: they are allowed to
# name the release they were written against.
HISTORY_PREFIXES = ("docs/releases/", "docs/investigations/", "docs/adr/", "docs/archive/")


ROOTFS_ROW = re.compile(r"^(p26|p39)[\t ]")  # slot A's rootfs, slot B's (ADR-0050)


def device_release(root=None) -> str | None:
    """The release flash-state.tsv says the device runs, or None when it cannot tell."""
    try:
        lines = ((root or ROOT) / "flash-state.tsv").read_text(
            encoding="utf-8").splitlines()
    except OSError:
        return None
    # The ledger is chronological, and a deploy writes either slot's rootfs
    # since the slots went symmetric: the newest p26 or p39 row is the image
    # the last deploy left. Reading the first row made every claim since
    # alpha.24 judge against alpha.24 and never fire (found 2026-11-22, when
    # project-state's release bullet finally tripped it); reading p26 alone
    # said alpha.43.dev.2 on 2026-12-03 while the box ran dev.3 on B.
    found_any = None
    for line in lines:
        if ROOTFS_ROW.match(line):
            found = RELEASE_RE.search(line)
            if found:
                found_any = found.group(0)
    return found_any


def device_claim_problems(name: str, body: str, expected: str | None) -> list[str]:
    """A doc that says what the device runs must agree with flash-state.tsv."""
    if not expected or name.startswith(HISTORY_PREFIXES):
        return []
    flat = re.sub(r"\s+", " ", body)
    out = []
    for match in DEVICE_CLAIM_RE.finditer(flat):
        claimed = match.group(1).rstrip(".,;:)")
        if claimed != expected:
            out.append(
                f"{name}: says the device runs {claimed}; "
                f"flash-state.tsv says {expected}"
            )
    return out


AGENTS_MAX_LINES = 200
# The dated snapshot's ceiling (audit W11): a snapshot of the current cycle,
# not a chronicle. History moves to docs/archive/.
SNAPSHOT_MAX_LINES = 400
# The changelog is what a user notices, not a chronicle (charter 5.2). It keeps
# the current cycle plus the last release; older entries move verbatim to
# docs/archive/changelog-through-<version>.md with a one-line pointer.
CHANGELOG_MAX_LINES = 900


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--strict", action="store_true", help="accepted for compatibility")
    ap.parse_args()

    index = (DOCS / "README.md").read_text(encoding="utf-8")
    errors: list[str] = []
    expected_release = device_release()
    count = 0
    for path in sorted(ROOT.glob("*.md")):
        name = rel(path)
        raw = path.read_bytes()
        hygiene = text_hygiene_problems(name, raw)
        errors.extend(hygiene)
        if any("not valid UTF-8" in e for e in hygiene):
            continue
        text = raw.decode("utf-8")
        count += 1
        errors.extend(language_problems(name, text))
    doc_paths = docs_markdown(include_templates=True)
    errors.extend(naming_problems([rel(p) for p in doc_paths]))
    for path in doc_paths:
        name = rel(path)
        raw = path.read_bytes()
        hygiene = text_hygiene_problems(name, raw)
        errors.extend(hygiene)
        if any("not valid UTF-8" in e for e in hygiene):
            continue
        text = raw.decode("utf-8")
        count += 1
        errors.extend(language_problems(name, text))
        if "templates" in path.parts:
            continue
        if has_front_matter(text):
            errors.append(
                f"{name}: unexpected YAML front matter "
                "(docs use directory-as-status; move retired docs to docs/archive/)"
            )
            continue
        errors.extend(device_claim_problems(name, text, expected_release))
        if not text.lstrip().startswith("#"):
            errors.append(f"{name}: missing title")
        if "adr" in path.parts and "archive" not in path.parts and path.name != "README.md":
            errors.extend(adr_status_problems(name, text))
        if "archive" in path.parts:
            continue
        if path.name not in index and name not in index:
            errors.append(f"{name}: not referenced by docs/README.md")

    # The front door has a budget, not a habit. AGENTS.md is the file every agent
    # reads first and every round is tempted to add to; a cap is what turns "add a
    # paragraph here" into "which document owns this". 200 lines is the ceiling,
    # not the target - a section that needs more than that is two rules or a
    # pointer to the document that owns the detail.
    front = ROOT / "AGENTS.md"
    if front.is_file():
        lines = front.read_text(encoding="utf-8").count("\n") + 1
        if lines > AGENTS_MAX_LINES:
            errors.append(
                f"AGENTS.md: {lines} lines, over its {AGENTS_MAX_LINES}-line budget - move the "
                f"detail to the document that owns it rather than growing the front door")

    # The dated snapshot has a budget too (audit W11). It is a list of round
    # bullets, so it only ever grows; the rule is that history older than the
    # current month moves to docs/archive/, not that the current cycle is
    # shortened.
    snapshot = ROOT / "docs/reference/project-state.md"
    if snapshot.is_file():
        lines = snapshot.read_text(encoding="utf-8").count("\n") + 1
        if lines > SNAPSHOT_MAX_LINES:
            errors.append(
                f"docs/reference/project-state.md: {lines} lines, over its "
                f"{SNAPSHOT_MAX_LINES}-line budget - move bullets older than the current month "
                f"to docs/archive/project-state-<date>-and-earlier.md in the same pull request")

    changelog = ROOT / "CHANGELOG.md"
    if changelog.is_file():
        lines = changelog.read_text(encoding="utf-8").count("\n") + 1
        if lines > CHANGELOG_MAX_LINES:
            errors.append(
                f"CHANGELOG.md: {lines} lines, over its {CHANGELOG_MAX_LINES}-line "
                f"budget - move entries older than the last release to "
                f"docs/archive/changelog-through-<version>.md in the same pull request")

    if errors:
        for error in errors:
            print(f"ERROR {error}")
        print(f"doccheck: FAIL ({len(errors)} errors, {count} docs)")
        return 1
    print(f"doccheck: OK ({count} docs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
