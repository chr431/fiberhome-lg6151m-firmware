#!/usr/bin/env python3
"""Refuse V5 identifiers in the V6 tree (ADR-0062 and the naming ruling).

The scope (PR-6.6):
- File and directory names under openwrt/, patches/, board/, tools/, tests/,
  .github/, the Makefile and the platform src/ directories must not carry a
  `v5` token (case-insensitive; a build generation like `dev5` is not one).
- Code under openwrt/ (excluding prose README.md and registered
  interop-surface.tsv), the platform src/ directories and the host
  tools/tests must not carry an underscore- or case-delimited identifier
  beginning with v5/V5, including test names such as test_v5mdfs.

V5 service-plane coupling (v5state, v5logd, /run/v5, /data/v5) and tool/env
names are retired in the decoupling and V5-removal phases (ADR-0062 §9).
"""
from __future__ import annotations

import argparse
import io
import re
import sys
import tokenize
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, tracked_files  # noqa: E402

PLATFORM_PATHS = Path("openwrt") / "platform-paths.txt"
# A name can follow a prefix (test_v5mdfs) or continue past a suffix
# (v5led_core). Requiring a plain word boundary let both escape the gate.
# A bare V5 in narrative or a dotted/dashed product version is not a V5
# identifier; an own identifier beginning v5/V5 followed by a word character
# is, and dotted schema names are identifiers too.
BAD_IDENT_RE = re.compile(
    r"(?<![A-Za-z0-9])(?:"
    r"v5[A-Za-z0-9_]+"
    r"|V5[A-Za-z0-9_]+"
    r"|v5\.[a-z0-9_]+(?:\.[a-z0-9_]+)*"
    r")(?![A-Za-z0-9_])"
)
EXEMPT_PROSE = {
    "openwrt/README.md",
    "openwrt/interop-surface.tsv",
}
# A V5 token in a path component: `v5` as a name, not the digits of a build
# generation (`dev5` is a V5 build, not a V5 identifier).
V5_TOKEN_RE = re.compile(r"(?<![A-Za-z0-9])v5(?![0-9])", re.IGNORECASE)
# What may still carry a V5 name in the paths this gate judges, with the reason.
# Everything else is refused; an entry here is a decision, not an oversight.
# Tokens that name something that is not ours to rename: a workstation fact, the
# V5 image's own vocabulary, or a table column that says "V5" on purpose.
ALLOWED_TOKENS = {
    "v5_identifiers": "the naming gate's own registered tool and make-target name",
    "v5_string": "the interop table's column for a V5 string (openwrt/interop-surface.tsv)",
    "v5_deploy": "the deploy key pair's file name under _local/keys (local-layout.md)",
    "v5_deploy_ed25519": "the same pair's public half",
    "V5_LOG": "a marker the V5 image's init scripts write; the name is the device's",
    "V5_CMDLINE": "the cmdline line the V5 image's init writes; the name is the device's",
    "V5_PUBKEY": "the key path the V5 image's v5update reads; the name is the device's",
    "V5_ROOTFS_READY": "the boot marker the V5 image's rcS prints; the name is the device's",
    "v5_health_sample_gap_ms": "a field the V5 health plane publishes",
    "V5_BOOT_DONE": "the V5 image's boot-done marker; the name is the device's",
}
EXEMPT = {
    "tools/check/no_v5_identifiers.py": "the gate names what it refuses",
    "tests/unit/test_no_v5_identifiers.py": "the gate's test names what it refuses",
    "tools/check/archive_freeze.tsv": "the frozen archive's manifest names the archived files as they are",
    "tools/devkit/tripbackup.py": "genuine cross-generation operator-backup interoperability (V5 and V6 settings/state)",
}


def load_platform_paths(root: Path) -> list[str]:
    cfg = root / PLATFORM_PATHS
    if not cfg.is_file():
        raise FileNotFoundError(f"missing {PLATFORM_PATHS.as_posix()}")
    return [
        ln.strip()
        for ln in cfg.read_text(encoding="utf-8").splitlines()
        if ln.strip() and not ln.lstrip().startswith("#")
    ]


def collect_files(root: Path, prefixes: tuple[str, ...]) -> list[str]:
    tracked = tracked_files(root)
    if tracked:
        return [
            f for f in tracked
            if any(f == p or f.startswith(p + "/") for p in prefixes)
        ]
    out: list[str] = []
    for p in prefixes:
        base = root / p
        if base.is_file():
            out.append(p)
        elif base.is_dir():
            out.extend(
                sorted(path.relative_to(root).as_posix() for path in base.rglob("*") if path.is_file())
            )
    return sorted(set(out))


def check_tree(root: Path) -> list[str]:
    findings: list[str] = []
    platform = load_platform_paths(root)
    src_platform = [p for p in platform if p.startswith("src/")]
    name_checked = tuple(["openwrt", "patches", "board", "tools", "tests", ".github",
                          "Makefile", *src_platform])
    code_checked = tuple(["openwrt", "tools", "tests", ".github", "Makefile", *src_platform])

    for rel in collect_files(root, name_checked):
        if not (root / rel).is_file():
            continue
        # openwrt/target is the pinned upstream kernel/vendor source, not our
        # namespace (ADR-0066). Its own protocol-version names are not ours
        # to rename; its provenance is checked by v6_pin_check instead.
        if rel.startswith("openwrt/target/"):
            continue
        if rel in EXEMPT:
            continue
        for part in Path(rel).parts:
            if V5_TOKEN_RE.search(part):
                findings.append(f"{rel}: path component '{part}' carries a V5 name")
                break

    for rel in collect_files(root, code_checked):
        if rel.startswith("openwrt/target/"):
            continue
        if rel in EXEMPT_PROSE or rel in EXEMPT:
            continue
        p = root / rel
        if not p.is_file():
            continue
        try:
            text = p.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        if p.suffix == ".py":
            # Prose, schema values and fixture paths are data, not our symbol
            # namespace. Python's tokenizer tells names apart from strings
            # without mistaking a docstring mention for an exported name.
            try:
                tokens = tokenize.generate_tokens(io.StringIO(text).readline)
                for tok in tokens:
                    if tok.type != tokenize.NAME:
                        continue
                    for m in BAD_IDENT_RE.finditer(tok.string):
                        if m.group(0) in ALLOWED_TOKENS:
                            continue
                        findings.append(
                            f"{rel}:{tok.start[0]}: forbidden V5 identifier '{m.group(0)}'")
            except (IndentationError, tokenize.TokenError):
                pass
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            for m in BAD_IDENT_RE.finditer(line):
                if m.group(0) in ALLOWED_TOKENS:
                    continue
                findings.append(f"{rel}:{lineno}: forbidden V5 identifier '{m.group(0)}'")
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    try:
        findings = check_tree(args.root)
    except FileNotFoundError as exc:
        sys.stderr.write(f"no_v5_identifiers: ERROR: {exc}\n")
        return 1
    if findings:
        for item in findings[:30]:
            sys.stderr.write(f"no_v5_identifiers: FAIL: {item}\n")
        if len(findings) > 30:
            sys.stderr.write(f"no_v5_identifiers: ... and {len(findings) - 30} more\n")
        return 1
    print("no_v5_identifiers: OK (openwrt/, patches/, board/, platform layer, tools/,"
          " tests/, Makefile, .github/)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
