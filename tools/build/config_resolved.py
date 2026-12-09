#!/usr/bin/env python3
"""Prove that the config a build asked for is the config the kernel was given.

`config_merge.py --verify` compares the merged *text* with the request, and
`p1check` reads the same text: neither can see a symbol that `olddefconfig`
dropped because its dependency is missing or because it no longer exists. That
is how eleven requested lines sat in the fragments while every gate stayed
green (kernel-config-audit, section 6.1).

This runs after `olddefconfig`, compares the merged config line by line with
the resolved `.config`, and fails on any requested `=y`/`=m`/literal that did
not survive or changed value. A requested "off" that comes back on is reported
as a warning only: a `select` is allowed to pull a symbol in, and refusing that
would fail on legitimate Kconfig.

Host-only; reads two files, writes nothing.
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import config_merge  # noqa: E402


def load(path: Path, kind: str) -> dict[str, str]:
    if kind == "fragment":
        return config_merge.read_fragment(path).values
    return config_merge.read_base(path).values


def compare(requested: dict[str, str],
            resolved: dict[str, str]) -> tuple[list[str], list[str]]:
    """(violations, warnings) for a requested-vs-resolved pair of value maps."""
    violations: list[str] = []
    warnings: list[str] = []
    for key, want in requested.items():
        got = resolved.get(key)
        if want == "n":
            if got in {"y", "m"}:
                warnings.append(f"{key}: requested n, resolved {got} (selected by something)")
            continue
        if got != want:
            violations.append(f"{key}: requested {want}, resolved {got if got is not None else 'absent'}")
    return violations, warnings


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--requested", required=True, type=Path,
                    help="profile fragment (default) or merged config")
    ap.add_argument("--kind", choices=("fragment", "merged"), default="fragment",
                    help="fragment: the profile's own requests; merged: base+fragments")
    ap.add_argument("--resolved", required=True, type=Path,
                    help=".config olddefconfig produced")
    ap.add_argument("--limit", type=int, default=40)
    ap.add_argument("--expect", action="append", default=[], metavar="KEY=VALUE",
                    help="a requested symbol this build intends to change, written"
                         " exactly as it should read in .config (repeatable). The"
                         " usual case is CONFIG_INITRAMFS_SOURCE for the update"
                         " kernel: one intended delta, declared, not a gate dropped")
    args = ap.parse_args()

    requested = load(args.requested, args.kind)
    for item in args.expect:
        key, sep, value = item.partition("=")
        if not sep or not key:
            raise ValueError("--expect wants KEY=VALUE, got %r" % item)
        if key not in requested:
            raise ValueError("--expect names %s, which the profile does not request" % key)
        requested[key] = value
    resolved = load(args.resolved, "merged")
    violations, warnings = compare(requested, resolved)

    for line in violations[: args.limit]:
        print(f"ERROR {line}")
    if len(violations) > args.limit:
        print(f"ERROR ... and {len(violations) - args.limit} more")
    for line in warnings:
        print(f"WARN {line}")
    if violations:
        print(f"config_resolved: FAIL ({len(violations)} requested symbols did not survive "
              f"olddefconfig, {len(requested)} requested)")
        return 1
    print(f"config_resolved: OK ({len(requested)} requested, "
          f"{len(warnings)} off-request(s) selected on)")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as exc:
        print(f"config_resolved: FAIL {exc}", file=sys.stderr)
        raise SystemExit(1)
