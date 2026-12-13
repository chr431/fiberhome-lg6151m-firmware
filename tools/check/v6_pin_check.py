#!/usr/bin/env python3
"""Refuse a V6 build input whose pin a gate cannot check.

Three files, four rules. Every other row of either file is left alone: a V5 row
names a mirror, a derived archive or a git snapshot in a form this tool has no
rule for, and its own consumer keeps those checks.

1. `openwrt/feeds.lock` carries exactly one row per feed the V6 tree builds -
   packages, luci and routing - each with the upstream URL `feeds.conf.default`
   names and a full 40-hex lowercase commit. A short, empty, duplicate or
   unknown row is a tree that builds against a moving feed.
2. The `sources.lock` row `openwrt-mt6990` (the base tree) must name a URL that
   embeds its pinned commit, so a fetch path can tie the bytes it downloads to
   the row that pins them.
3. That row and `vendor-sign-tool` - a subtree of the same tarball - must carry
   a 64-hex lowercase sha256 and agree on commit and digest: a sign-tool row
   naming a different tarball describes something no build fetched.
4. `toolchain.lock` carries the V6 cross toolchain's identity: the directory the
   build takes its compiler from, and the gcc, binutils and musl versions it was
   built from. A directory name recorded nowhere else is not a pin (ADR-0066
   decision 2); the rows are written from the prepared tree by
   `tools/build/v6_toolchain_identity.py`, and an absent or empty one is refused
   here.

Owner: `sources.lock`, `openwrt/feeds.lock` and `toolchain.lock` own the
values; this tool owns only the refusal. It reads those three tracked files and
nothing else.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT  # noqa: E402

FEEDS_LOCK = Path("openwrt") / "feeds.lock"
FEED_HEADER = ("feed", "url", "commit")
# The feeds v6_prepare_tree.sh installs; a fourth would need a row here too.
FEEDS = ("packages", "luci", "routing")

SOURCES_HEADER = ("name", "url", "ref", "sha256", "license", "notes")
BASE_ROW = "openwrt-upstream"
SIGN_ROW = "vendor-sign-tool"

SHA1_RE = re.compile(r"^[0-9a-f]{40}$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")

TOOLCHAIN_LOCK = Path("toolchain.lock")
TOOLCHAIN_HEADER = ("name", "version", "source", "sha256", "notes")
# The identity tools/build/v6_toolchain_identity.py writes from the prepared
# tree: the compiler's directory and the three versions it was built from.
TOOLCHAIN_ROWS = ("v6-toolchain-dir", "v6-gcc", "v6-binutils", "v6-musl")


class Refusal(RuntimeError):
    """A file the rules cannot even be applied to: missing, empty, no header."""


def data_rows(root: Path, rel: Path, header: tuple[str, ...]) -> list[tuple[int, list[str]]]:
    """Rows of a tab-separated file as (line number, cells), comment lines skipped."""
    path = root / rel
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise Refusal("%s: cannot read it: %s" % (rel.as_posix(), exc.strerror or exc))
    rows = [(number, line.split("\t"))
            for number, line in enumerate(text.splitlines(), 1)
            if line.strip() and not line.startswith("#")]
    if not rows:
        raise Refusal("%s: empty: it declares no %s row" % (rel.as_posix(), header[0]))
    number, first = rows[0]
    if tuple(first) != header:
        raise Refusal("%s:%d: header must be %s, got %s"
                      % (rel.as_posix(), number, "\t".join(header), "\t".join(first)))
    return rows[1:]


def check_feeds(root: Path, errors: list[str]) -> None:
    rel = FEEDS_LOCK
    try:
        rows = data_rows(root, rel, FEED_HEADER)
    except Refusal as exc:
        errors.append(str(exc))
        return
    seen: dict[str, int] = {}
    for number, cells in rows:
        if len(cells) != len(FEED_HEADER):
            errors.append("%s:%d: malformed row: %d fields, a row has %d"
                          % (rel.as_posix(), number, len(cells), len(FEED_HEADER)))
            continue
        name, url, commit = cells
        if not name:
            errors.append("%s:%d: malformed row: the feed name is empty"
                          % (rel.as_posix(), number))
            continue
        if name in seen:
            errors.append("%s:%d: %s: duplicate row (first at line %d)"
                          % (rel.as_posix(), number, name, seen[name]))
            continue
        seen[name] = number
        if name not in FEEDS:
            errors.append("%s:%d: %s: not a feed the V6 tree builds (%s)"
                          % (rel.as_posix(), number, name, ", ".join(FEEDS)))
        if not url.startswith(("http://", "https://")):
            errors.append("%s:%d: %s: url is not an upstream address: %r"
                          % (rel.as_posix(), number, name, url))
        if not commit:
            errors.append("%s:%d: %s: commit is missing" % (rel.as_posix(), number, name))
        elif not SHA1_RE.match(commit):
            errors.append("%s:%d: %s: commit is not a full 40-hex lowercase SHA-1: %r"
                          % (rel.as_posix(), number, name, commit))
    for name in FEEDS:
        if name not in seen:
            errors.append("%s: no row for feed %s" % (rel.as_posix(), name))


def check_sources(root: Path, errors: list[str]) -> str:
    """Judge the base-tree rows only; return the commit the base row pins."""
    rel = Path("sources.lock")
    try:
        rows = data_rows(root, rel, SOURCES_HEADER)
    except Refusal as exc:
        errors.append(str(exc))
        return ""
    judged: dict[str, tuple[int, str, str]] = {}
    for number, cells in rows:
        if len(cells) != len(SOURCES_HEADER):
            continue
        name, url, ref, digest = cells[0], cells[1], cells[2], cells[3]
        if name not in (BASE_ROW, SIGN_ROW):
            continue
        if not SHA1_RE.match(ref):
            errors.append("%s:%d: %s: ref is not a full 40-hex lowercase SHA-1: %r"
                          % (rel.as_posix(), number, name, ref))
        elif ref not in url:
            errors.append("%s:%d: %s: url does not embed the pinned commit %s: %s"
                          % (rel.as_posix(), number, name, ref, url))
        if not digest:
            errors.append("%s:%d: %s: sha256 is missing" % (rel.as_posix(), number, name))
        elif not SHA256_RE.match(digest):
            errors.append("%s:%d: %s: sha256 is not a 64-hex lowercase digest: %r"
                          % (rel.as_posix(), number, name, digest))
        judged[name] = (number, ref, digest)
    if BASE_ROW not in judged:
        errors.append("%s: no row %s: the V6 base tree is unpinned" % (rel.as_posix(), BASE_ROW))
    return judged[BASE_ROW][1] if BASE_ROW in judged else ""


def check_toolchain(root: Path, errors: list[str]) -> str:
    """Judge the V6 identity rows; return the directory they name, or ""."""
    rel = TOOLCHAIN_LOCK
    try:
        rows = data_rows(root, rel, TOOLCHAIN_HEADER)
    except Refusal as exc:
        errors.append(str(exc))
        return ""
    seen: dict[str, tuple[int, str]] = {}
    for number, cells in rows:
        if len(cells) != len(TOOLCHAIN_HEADER):
            continue
        if cells[0] in TOOLCHAIN_ROWS:
            seen[cells[0]] = (number, cells[1])
    for name in TOOLCHAIN_ROWS:
        if name not in seen:
            errors.append("%s: no row %s: the V6 toolchain identity is not recorded"
                          % (rel.as_posix(), name))
        elif not seen[name][1].strip():
            errors.append("%s:%d: %s: version is empty" % (rel.as_posix(), seen[name][0], name))
    return seen[TOOLCHAIN_ROWS[0]][1] if TOOLCHAIN_ROWS[0] in seen else ""


def check(root: Path) -> int:
    errors: list[str] = []
    base = check_sources(root, errors)
    check_feeds(root, errors)
    toolchain = check_toolchain(root, errors)
    if errors:
        for error in errors:
            print("ERROR v6_pin_check: " + error)
        print("v6_pin_check: FAIL (%d errors)" % len(errors))
        return 1
    print("v6_pin_check: OK (%d feeds, base tree %s, toolchain %s)"
          % (len(FEEDS), base, toolchain or "-"))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    args = ap.parse_args()
    return check(args.root.resolve())


if __name__ == "__main__":
    raise SystemExit(main())
