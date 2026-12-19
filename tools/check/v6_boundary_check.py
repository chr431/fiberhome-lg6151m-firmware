#!/usr/bin/env python3
"""Enforce V6 / platform-layer boundary rules (ADR-0062 decisions 2, 3, 4, 9).

Checks four invariants:
1. openwrt/interop-surface.tsv exists, has the five-column header, and every row
   is non-empty.
2. Platform sources under openwrt/platform-paths.txt must not probe the V6
   service plane (netifd, procd, uci, /data/v6) or depend on V5
   service-plane symbols/paths (v5state, v5logd, v5super, v5cfg, v5ctl, v5netd,
   v5nft, v5webd, /run/v5, /data/v5, /etc/v5, /usr/sbin/v5*, v5reset).
3. Any feed Makefile under openwrt/feed/ (when present) must not rewrite scripts
   with $(SED)/sed and must not read repo paths outside openwrt/platform-paths.txt.
4. No file under openwrt/ spells the checkout's directory name or a workstation
   path: the feed's root is resolved from its src-link and the build tree comes
   from OWRT_DIR, so neither is written down (ADR-0062 decision 5).
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, tracked_files  # noqa: E402

PLATFORM_PATHS = Path("openwrt") / "platform-paths.txt"
INTEROP_TSV = Path("openwrt") / "interop-surface.tsv"
INTEROP_HEADER = ("item", "v5_string", "reader", "reason", "absent_behaviour")

FORBIDDEN_V6_PROBE_RE = re.compile(
    r"(?<![A-Za-z0-9_])(?:/data/v6|/etc/init\.d/|/lib/netifd/|procd|netifd|uci_)(?![A-Za-z0-9_])"
)
FORBIDDEN_LEGACY_PLANE_RE = re.compile(
    r"(?<![A-Za-z0-9_])(?:"
    r"v5state|v5logd|v5super|v5cfg|v5ctl|v5netd|v5nft|v5webd|v5reset"
    r"|/run/v5|/data/v5|/etc/v5|/usr/sbin/v5"
    r")(?![A-Za-z0-9_])"
)
SED_CALL_RE = re.compile(r"(?:\$\(SED\)|\bsed\b)")
REPO_PATH_REF_RE = re.compile(r"\$\([A-Z0-9_]*ROOT\)/([A-Za-z0-9_./-]+)")


# A path is an override with a default, never a constant (v2.3 decision 2): the
# checkout is a directory the caller names, and the build tree lives on a
# native Linux filesystem the caller chooses.
# Both names the checkout has had: a path that spells either one is wrong the
# moment the clone is renamed, which is the point of resolving it instead.
REPO_DIR_NAME_RE = re.compile(r"fiberhome-lg6151m-(?:v5-public|firmware)")
# A workstation path: a Windows drive, a WSL drive mount, a home directory, or
# the retired staging directory. Device paths (/mnt/vendor, /root/.ssh) are not
# in this set - they are the box's, not the workstation's.
# The lookbehind keeps a URL's scheme ("https://") out of it: a drive letter
# stands at the start of a path, not in the middle of a word.
WORKSTATION_PATH_RE = re.compile(
    r"(?<![A-Za-z0-9])[A-Za-z]:[/\\]|/mnt/(?:[a-z]|wsl|host)/|/home/[^/ ]+/|/Users/[^/ ]+/"
    r"|_local/work/owrt-compat-test"
)


def load_platform_paths(root: Path) -> list[str]:
    cfg = root / PLATFORM_PATHS
    if not cfg.is_file():
        raise FileNotFoundError(f"missing {PLATFORM_PATHS.as_posix()}")
    return [
        ln.strip()
        for ln in cfg.read_text(encoding="utf-8").splitlines()
        if ln.strip() and not ln.lstrip().startswith("#")
    ]


def check_interop_registry(root: Path) -> list[str]:
    path = root / INTEROP_TSV
    if not path.is_file():
        return [f"missing {INTEROP_TSV.as_posix()}"]
    rows = [
        (i, ln.split("\t"))
        for i, ln in enumerate(path.read_text(encoding="utf-8").splitlines(), 1)
        if ln.strip() and not ln.lstrip().startswith("#")
    ]
    if not rows:
        return [f"{INTEROP_TSV.as_posix()}: empty registry"]
    lineno, header = rows[0]
    if tuple(header) != INTEROP_HEADER:
        return [f"{INTEROP_TSV.as_posix()}:{lineno}: header must be {INTEROP_HEADER}"]
    findings: list[str] = []
    for lineno, cols in rows[1:]:
        if len(cols) != len(INTEROP_HEADER) or any(not c.strip() for c in cols):
            findings.append(f"{INTEROP_TSV.as_posix()}:{lineno}: malformed row")
    return findings


def _strip_c_comments(lines: list[str]) -> list[str]:
    """Replace /* ... */ and // comments with spaces while keeping line numbers."""
    text = "\n".join(lines)
    out = list(text)
    i = 0
    n = len(text)
    in_str = False
    while i < n:
        ch = text[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            for j in range(i, end):
                if out[j] != "\n":
                    out[j] = " "
            i = end
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            end = text.find("\n", i + 2)
            end = n if end < 0 else end
            for j in range(i, end):
                out[j] = " "
            i = end
            continue
        i += 1
    return "".join(out).splitlines()


def check_platform_sources(root: Path, platform: list[str]) -> list[str]:
    findings: list[str] = []
    src_dirs = [p for p in platform if p.startswith("src/")]
    tracked = tracked_files(root)
    if tracked:
        files = [
            f for f in tracked
            if any(f == d or f.startswith(d + "/") for d in src_dirs)
        ]
    else:
        files = sorted(
            p.relative_to(root).as_posix()
            for d in src_dirs
            if (root / d).is_dir()
            for p in (root / d).rglob("*")
            if p.is_file()
        )
    for rel in files:
        p = root / rel
        if not p.is_file() or p.suffix not in {".c", ".h", ".sh"}:
            continue
        raw_lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
        scan_lines = _strip_c_comments(raw_lines) if p.suffix in {".c", ".h"} else [
            "" if ln.lstrip().startswith("#") else ln for ln in raw_lines
        ]
        for lineno, line in enumerate(scan_lines, 1):
            m6 = FORBIDDEN_V6_PROBE_RE.search(line)
            if m6:
                findings.append(f"{rel}:{lineno}: runtime V6 service-plane probe '{m6.group(0)}'")
            m5 = FORBIDDEN_LEGACY_PLANE_RE.search(line)
            if m5:
                findings.append(f"{rel}:{lineno}: V5 service-plane coupling '{m5.group(0)}'")
    return findings


def check_feed_makefiles(root: Path, platform: list[str]) -> list[str]:
    findings: list[str] = []
    feed_dir = root / "openwrt" / "feed"
    if not feed_dir.is_dir():
        return findings
    for mk in sorted(feed_dir.rglob("Makefile")):
        rel = mk.relative_to(root).as_posix()
        for lineno, line in enumerate(mk.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if line.lstrip().startswith("#"):
                continue
            if SED_CALL_RE.search(line):
                findings.append(f"{rel}:{lineno}: feed Makefile uses sed/$(SED) (ADR-0062 decision 3)")
            for m in REPO_PATH_REF_RE.finditer(line):
                ref = m.group(1)
                if not any(ref == p or ref.startswith(p + "/") for p in platform):
                    findings.append(
                        f"{rel}:{lineno}: consumes '{ref}' outside openwrt/platform-paths.txt"
                    )
    return findings


def openwrt_files(root: Path) -> list[str]:
    """Every file under openwrt/, from git when it can name them, else a walk."""
    files = [name for name in tracked_files(root) if name.startswith("openwrt/")]
    if files:
        return files
    base = root / "openwrt"
    if not base.is_dir():
        return []
    return sorted(p.relative_to(root).as_posix() for p in base.rglob("*") if p.is_file())


def check_spelled_paths(root: Path) -> list[str]:
    """Refuse a file that writes down the checkout's name or a host path."""
    findings: list[str] = []
    for rel in openwrt_files(root):
        path = root / rel
        if not path.is_file():
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            if REPO_DIR_NAME_RE.search(line):
                findings.append(
                    f"{rel}:{lineno}: names the checkout's directory; resolve the "
                    f"feed's root from its src-link instead (ADR-0062 decision 5)"
                )
                continue
            m = WORKSTATION_PATH_RE.search(line)
            if m:
                findings.append(
                    f"{rel}:{lineno}: hardcoded workstation path '{m.group(0)}'; a path "
                    f"is an override with a default (v2.3 decision 2)"
                )
    return findings


def check_tree(root: Path) -> list[str]:
    platform = load_platform_paths(root)
    findings: list[str] = []
    findings.extend(check_interop_registry(root))
    findings.extend(check_platform_sources(root, platform))
    findings.extend(check_feed_makefiles(root, platform))
    findings.extend(check_spelled_paths(root))
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    try:
        findings = check_tree(args.root)
    except FileNotFoundError as exc:
        sys.stderr.write(f"v6_boundary_check: ERROR: {exc}\n")
        return 1
    if findings:
        for item in findings[:30]:
            sys.stderr.write(f"v6_boundary_check: FAIL: {item}\n")
        if len(findings) > 30:
            sys.stderr.write(f"v6_boundary_check: ... and {len(findings) - 30} more\n")
        return 1
    print("v6_boundary_check: OK (interop registry, platform decoupling, feed boundary,"
          " no spelled paths)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
