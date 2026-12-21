#!/usr/bin/env python3
"""Report upstream drift against openwrt/feeds.lock pins without mutating the tree."""

from __future__ import annotations

import argparse
import csv
import json
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LOCK = ROOT / "openwrt" / "feeds.lock"


def parse_feeds_lock(path: Path) -> list[dict[str, str]]:
    """Parse openwrt/feeds.lock into a list of {feed, url, commit} dicts."""
    if not path.is_file():
        raise FileNotFoundError(f"feeds.lock not found: {path}")
    lines = [
        line for line in path.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]
    if not lines:
        raise ValueError(f"feeds.lock is empty: {path}")
    reader = csv.DictReader(lines, delimiter="\t")
    if reader.fieldnames != ["feed", "url", "commit"]:
        raise ValueError(f"feeds.lock header {reader.fieldnames!r} != ['feed', 'url', 'commit']")
    rows = [dict(row) for row in reader]
    if not rows:
        raise ValueError(f"feeds.lock has no feed rows: {path}")
    return rows


def query_upstream_head(url: str, timeout: int = 20) -> str:
    """Resolve upstream HEAD commit hash via git ls-remote."""
    res = subprocess.run(
        ["git", "ls-remote", url, "HEAD"],
        capture_output=True, text=True, timeout=timeout, check=False,
    )
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip()
        raise RuntimeError(f"git ls-remote {url} failed: {detail}")
    first = res.stdout.strip().splitlines()
    if not first:
        raise RuntimeError(f"git ls-remote {url} returned no HEAD")
    return first[0].split()[0].strip()


def build_report(
    rows: list[dict[str, str]],
    fixture: dict[str, str] | None = None,
    timeout: int = 20,
) -> dict[str, Any]:
    """Compare each pinned feed commit against fixture or upstream HEAD."""
    results: list[dict[str, str]] = []
    drifted = 0
    for row in rows:
        feed = row["feed"].strip()
        url = row["url"].strip()
        pinned = row["commit"].strip()
        if fixture is not None:
            if feed in fixture:
                upstream = str(fixture[feed]).strip()
            elif url in fixture:
                upstream = str(fixture[url]).strip()
            else:
                raise KeyError(f"offline fixture missing feed {feed!r}")
        else:
            upstream = query_upstream_head(url, timeout=timeout)
        status = "current" if upstream == pinned else "drifted"
        if status == "drifted":
            drifted += 1
        results.append({
            "feed": feed,
            "url": url,
            "pinned": pinned,
            "upstream": upstream,
            "status": status,
        })
    return {
        "schema": "lg6151m.v6.feed_drift.v1",
        "feed_count": len(results),
        "drift_count": drifted,
        "feeds": results,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--lock", default=str(DEFAULT_LOCK), help="path to openwrt/feeds.lock")
    ap.add_argument("--report", action="store_true", help="report feed drift without modifying files")
    ap.add_argument("--offline-fixture", metavar="PATH", help="JSON {feed: commit} fixture for offline checks")
    ap.add_argument("--json", metavar="PATH", help="optional JSON output path (or '-' for stdout)")
    ap.add_argument("--fail-on-drift", action="store_true", help="exit 1 if any feed has drifted")
    ap.add_argument("--timeout", type=int, default=20, help="per-feed git ls-remote timeout in seconds")
    args = ap.parse_args(argv)

    if not args.report:
        ap.error("specify --report (non-mutating drift check)")

    lock_path = Path(args.lock)
    if not lock_path.is_absolute():
        lock_path = ROOT / lock_path

    fixture: dict[str, str] | None = None
    if args.offline_fixture:
        fpath = Path(args.offline_fixture)
        if not fpath.is_absolute():
            fpath = ROOT / fpath
        fixture = json.loads(fpath.read_text(encoding="utf-8"))

    try:
        rows = parse_feeds_lock(lock_path)
        report = build_report(rows, fixture=fixture, timeout=args.timeout)
    except (FileNotFoundError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired, json.JSONDecodeError) as exc:
        print(f"v6_feed_bump: ERROR {exc}", file=sys.stderr)
        return 2

    if args.json == "-":
        print(json.dumps(report, indent=2))
    elif args.json:
        out_path = Path(args.json)
        if not out_path.is_absolute():
            out_path = ROOT / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.json != "-":
        for item in report["feeds"]:
            print(f"{item['feed']}: {item['status']} (pinned={item['pinned'][:12]} upstream={item['upstream'][:12]})")
        print(f"v6_feed_bump: {report['feed_count']} feeds checked, {report['drift_count']} drifted")

    if args.fail_on_drift and int(report["drift_count"]) > 0:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
