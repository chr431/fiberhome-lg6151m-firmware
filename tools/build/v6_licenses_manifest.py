#!/usr/bin/env python3
"""Generate licenses.manifest TSV for V6 OpenWrt image packages.

Reads the image *.manifest (`<package> - <version>`), resolves license metadata
from repo feed Makefiles (`PKG_LICENSE`), OpenWrt `tmp/info/.packageinfo-*`
(including subpackage inheritance within the same source package), and kernel
fallbacks (`kernel` / `kmod-*`), then writes `<package>\t<license>\t<file>`.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MANIFEST_LINE = re.compile(r"^(\S+)\s+-\s+(\S.*)$")
PKG_NAME_RE = re.compile(r"^PKG_NAME\s*:?=\s*(\S+)")
PKG_LIC_RE = re.compile(r"^PKG_LICENSE\s*:?=\s*(.+)$")
PKG_LIC_FILES_RE = re.compile(r"^PKG_LICENSE_FILES\s*:?=\s*(.+)$")
DEF_PKG_RE = re.compile(r"^define\s+Package/([^\s/]+)\s*$")


def parse_image_manifest(path: Path) -> list[str]:
    """Return sorted unique package names from an OpenWrt *.manifest file."""
    pkgs: set[str] = set()
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line:
            continue
        m = MANIFEST_LINE.match(line)
        if m:
            pkgs.add(m.group(1))
    return sorted(pkgs)


def parse_feed_makefiles(feed_dir: Path) -> dict[str, tuple[str, str]]:
    """Return {package_name: (license, license_files)} from openwrt/feed/*/Makefile."""
    out: dict[str, tuple[str, str]] = {}
    if not feed_dir.is_dir():
        return out
    for mf in sorted(feed_dir.glob("*/Makefile")):
        pkg_name = ""
        pkg_lic = ""
        pkg_files = "-"
        defined_pkgs: list[str] = []
        for raw in mf.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.strip()
            if m := PKG_NAME_RE.match(line):
                pkg_name = m.group(1).strip()
            elif m := PKG_LIC_RE.match(line):
                pkg_lic = m.group(1).strip()
            elif m := PKG_LIC_FILES_RE.match(line):
                pkg_files = m.group(1).strip() or "-"
            elif m := DEF_PKG_RE.match(line):
                defined_pkgs.append(m.group(1).strip())
        if pkg_lic:
            names = set(defined_pkgs)
            if pkg_name:
                names.add(pkg_name)
            for name in names:
                out[name] = (pkg_lic, pkg_files)
    return out


def parse_packageinfo_dir(info_dir: Path) -> dict[str, tuple[str, str]]:
    """Return {package_name: (license, license_files)} from .packageinfo-* files."""
    out: dict[str, tuple[str, str]] = {}
    if not info_dir.is_dir():
        return out
    for pfile in sorted(info_dir.glob(".packageinfo-*")):
        blocks: list[tuple[str, str, str]] = []
        cur_pkg = ""
        cur_lic = ""
        cur_files = "-"
        file_lic = ""
        file_files = "-"

        def _flush(_blocks: list[tuple[str, str, str]] = blocks) -> None:
            nonlocal cur_pkg, cur_lic, cur_files, file_lic, file_files
            if cur_pkg:
                if cur_lic and not file_lic:
                    file_lic = cur_lic
                    file_files = cur_files
                _blocks.append((cur_pkg, cur_lic, cur_files))
            cur_pkg = ""
            cur_lic = ""
            cur_files = "-"

        for raw in pfile.read_text(encoding="utf-8", errors="replace").splitlines():
            if raw.startswith("Package: "):
                _flush()
                cur_pkg = raw.split(":", 1)[1].strip()
            elif raw.startswith("License: "):
                cur_lic = raw.split(":", 1)[1].strip()
            elif raw.startswith("LicenseFiles: "):
                cur_files = raw.split(":", 1)[1].strip() or "-"
        _flush()

        for pkg, lic, files in blocks:
            resolved_lic = lic or file_lic
            resolved_files = files if files != "-" else file_files
            if resolved_lic and pkg not in out:
                out[pkg] = (resolved_lic, resolved_files or "-")
    return out


def resolve_packages(
    packages: list[str],
    feed_licenses: dict[str, tuple[str, str]],
    pkginfo_licenses: dict[str, tuple[str, str]],
) -> tuple[list[tuple[str, str, str]], list[str]]:
    """Resolve (package, license, file) rows and return (rows, missing_packages)."""
    rows: list[tuple[str, str, str]] = []
    missing: list[str] = []
    for pkg in sorted(set(packages)):
        if pkg in feed_licenses:
            lic, files = feed_licenses[pkg]
            rows.append((pkg, lic, files or "-"))
        elif pkg in pkginfo_licenses:
            lic, files = pkginfo_licenses[pkg]
            rows.append((pkg, lic, files or "-"))
        elif (base_pkg := re.sub(r"\d+$", "", pkg)) != pkg and base_pkg in pkginfo_licenses:
            lic, files = pkginfo_licenses[base_pkg]
            rows.append((pkg, lic, files or "-"))
        elif pkg == "kernel" or pkg.startswith("kmod-"):
            rows.append((pkg, "GPL-2.0-only", "-"))
        else:
            missing.append(pkg)
    return rows, missing


def _find_manifest(build_root: Path, profile: str) -> Path:
    targets_dir = build_root / "bin" / "targets"
    matches = sorted(targets_dir.rglob(f"*{profile}*.manifest"))
    if len(matches) != 1:
        raise FileNotFoundError(
            f"expected 1 manifest matching *{profile}*.manifest under {targets_dir}, found {len(matches)}"
        )
    return matches[0]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build-root", required=True, help="OpenWrt build root")
    ap.add_argument("--profile", default="fiberhome_lg6151m", help="target profile substring")
    ap.add_argument("--manifest", help="explicit image *.manifest path")
    ap.add_argument("--packageinfo-dir", help="override tmp/info directory")
    ap.add_argument("--feed-dir", default=str(ROOT / "openwrt" / "feed"), help="repo feed directory")
    ap.add_argument("--out", required=True, help="output licenses.manifest TSV path")
    ap.add_argument("--strict", action="store_true", help="exit 1 if any package has no resolved license")
    args = ap.parse_args(argv)

    build_root = Path(args.build_root)
    manifest_path = Path(args.manifest) if args.manifest else _find_manifest(build_root, args.profile)
    info_dir = Path(args.packageinfo_dir) if args.packageinfo_dir else (build_root / "tmp" / "info")
    feed_dir = Path(args.feed_dir)
    out_path = Path(args.out)

    pkgs = parse_image_manifest(manifest_path)
    feed_lics = parse_feed_makefiles(feed_dir)
    info_lics = parse_packageinfo_dir(info_dir)
    rows, missing = resolve_packages(pkgs, feed_lics, info_lics)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    lines = ["package\tlicense\tfile"]
    for pkg, lic, files in rows:
        lines.append(f"{pkg}\t{lic}\t{files}")
    for pkg in missing:
        lines.append(f"{pkg}\tNOASSERTION\t-")
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")

    if missing:
        print(
            f"v6_licenses_manifest: {len(missing)} package(s) missing license: {', '.join(missing)}",
            file=sys.stderr,
        )
        if args.strict:
            return 1
    print(f"v6_licenses_manifest: OK ({len(rows)}/{len(pkgs)} packages resolved -> {out_path})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
