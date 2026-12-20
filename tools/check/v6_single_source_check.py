#!/usr/bin/env python3
"""Refuse a second copy of an overlay source, a registry row with no source, and
bad or colliding kernel patch numbering.

Five rules:

1. Every tracked file under `openwrt/target/` is either the registry
   (`overlay.tsv`) or a file a registry row names as its `file:` source. A
   patch, a DTS or a `VERSION` that is a second copy of a tracked source has
   no row that names it, so it is refused here.
2. Every registry row has four cells, a non-empty path, kind, source and
   reason, and a source this tool can resolve: a `file:` that exists, a
   `lock:` row in `sources.lock` or `openwrt/feeds.lock`, a known
   `derived:` value, or a non-empty `pattern:`. A row that cannot be read is
   refused, not skipped.
3. `openwrt/target/mt6990/patches-6.18/` uses unique 4-digit `9800..9999`
   prefixes (no letter suffixes, no stray non-`.patch` files) so patches sort
   strictly after upstream OpenWrt `001..977`; `openwrt/target/mt76/patches/`
   uses unique 3-digit prefixes.
4. No file under `openwrt/` is byte-identical to another file there: a second
   copy of a source is the shape a stale duplicate takes, and a digest is how
   it is caught.
5. The tree carries exactly one `VERSION` file, at the root: the build reads it
   for the image's version (ADR-0060 D11), so a second one is a version that
   will drift.

Owner: `openwrt/target/overlay.tsv` owns the overlay rows; this tool owns the
refusal. It reads that file, the two lock files, the patch directories and the
files the rows name.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, tracked_files  # noqa: E402

TARGET = Path("openwrt") / "target"
REGISTRY = TARGET / "overlay.tsv"
HEADER = ("path", "kind", "source", "reason")
MT6990_PATCHES = TARGET / "mt6990" / "patches-6.18"
MT76_PATCHES = TARGET / "mt76" / "patches"
MT6990_PATCH_RE = re.compile(r"^(9[89]\d\d)-[a-z0-9][a-z0-9._-]*\.patch$")
MT76_PATCH_RE = re.compile(r"^(\d{3})-[a-z0-9][a-z0-9._-]*\.patch$")
LOCK_FILES = (Path("sources.lock"), Path("openwrt") / "feeds.lock")
DERIVED = {
    "version-from-pin",
    "feeds-conf",
    "feeds-from-lock",
    "defconfig-from-seed",
    "kernel-config-sync",
    "prune-empty",
}
DEFCONFIG = Path("openwrt") / "configs" / "lg6151m-v6.defconfig"
DEFCONFIG_KERNEL_RE = re.compile(r"^(?:#\s*)?(CONFIG_KERNEL_[A-Za-z0-9_]+)\b")
KCONFIG_SYM_RE = re.compile(
    r"^(?:(CONFIG_[A-Za-z0-9_]+)=(.*)|#\s*(CONFIG_[A-Za-z0-9_]+)\s+is not set)\s*$"
)


class Refusal(RuntimeError):
    """A file the rules cannot even be applied to: missing, empty, no header."""


def data_rows(root: Path, rel: Path, header: tuple[str, ...]) -> list[tuple[int, list[str]]]:
    path = root / rel
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise Refusal("%s: cannot read it: %s" % (rel.as_posix(), exc.strerror or exc)) from exc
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


def target_files(root: Path) -> list[str]:
    """The tracked files under openwrt/target/, or a walk when git cannot tell."""
    files = [name for name in tracked_files(root) if name.startswith(TARGET.as_posix() + "/")]
    if files:
        return files
    base = root / TARGET
    if not base.is_dir():
        return []
    return sorted(path.relative_to(root).as_posix() for path in base.rglob("*") if path.is_file())


def lock_names(root: Path) -> set[str]:
    names: set[str] = set()
    for rel in LOCK_FILES:
        path = root / rel
        if not path.is_file():
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            if line.strip() and not line.startswith("#"):
                names.add(line.split("\t", 1)[0])
    return names


def source_problem(root: Path, source: str, locks: set[str]) -> str:
    if source.startswith("file:"):
        rel = source[5:]
        if not rel:
            return "the file: source is empty"
        if not (root / rel).is_file():
            return "no such file: %s" % rel
        return ""
    if source.startswith("dir:"):
        rel = source[4:]
        if not rel:
            return "the dir: source is empty"
        d = root / rel
        if not d.is_dir():
            return "no such directory: %s" % rel
        if not any(p.is_file() for p in d.rglob("*")):
            return "directory is empty: %s" % rel
        return ""
    if source.startswith("lock:"):
        name = source[5:]
        if not name:
            return "the lock: source is empty"
        if name not in locks:
            return "no lock row named %s" % name
        return ""
    if source.startswith("derived:"):
        derived = source[8:]
        if derived not in DERIVED:
            return "not a known derived value: %r" % derived
        return ""
    if source.startswith("pattern:"):
        if not source[8:].strip():
            return "the pattern: source is empty"
        return ""
    return "not a source form this tool knows: %r" % source


def check_registry(root: Path, errors: list[str]) -> tuple[set[str], int]:
    try:
        rows = data_rows(root, REGISTRY, HEADER)
    except Refusal as exc:
        errors.append(str(exc))
        return set(), 0
    locks = lock_names(root)
    named: set[str] = set()
    for number, cells in rows:
        if len(cells) != len(HEADER):
            errors.append("%s:%d: malformed row: %d fields, a row has %d"
                          % (REGISTRY.as_posix(), number, len(cells), len(HEADER)))
            continue
        path, kind, source, reason = cells
        for label, value in (("path", path), ("kind", kind), ("source", source), ("reason", reason)):
            if not value.strip():
                errors.append("%s:%d: %s is empty" % (REGISTRY.as_posix(), number, label))
        if not source.strip():
            continue
        problem = source_problem(root, source, locks)
        if problem:
            errors.append("%s:%d: %s: %s" % (REGISTRY.as_posix(), number, source, problem))
        if source.startswith("file:"):
            named.add(source[5:].replace("\\", "/"))
        elif source.startswith("dir:"):
            rel_dir = source[4:].replace("\\", "/").rstrip("/")
            d = root / rel_dir
            if d.is_dir():
                for p in d.rglob("*"):
                    if p.is_file():
                        named.add(p.relative_to(root).as_posix())
    return named, len(rows)


def check_target(root: Path, named: set[str], errors: list[str]) -> list[str]:
    files = target_files(root)
    for name in files:
        if name == REGISTRY.as_posix():
            continue
        if name.rsplit("/", 1)[-1] == "config-6.18":
            errors.append("%s: static subtarget config-6.18 is forbidden; synthesize from fragments (ADR-0065)" % name)
        if name not in named:
            errors.append("%s: this file has no row in %s naming it as a source"
                          % (name, REGISTRY.as_posix()))
    return files


def check_kernel_config_ssot(root: Path, errors: list[str]) -> None:
    """Enforce zero defconfig CONFIG_KERNEL_* leakage and zero duplicate fragment symbols."""
    defcfg = root / DEFCONFIG
    if defcfg.is_file():
        for lineno, raw in enumerate(defcfg.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            m = DEFCONFIG_KERNEL_RE.match(raw.strip())
            if m:
                errors.append(
                    "%s:%d: %s belongs in kernel fragments, not defconfig (ADR-0065)"
                    % (DEFCONFIG.as_posix(), lineno, m.group(1))
                )
    try:
        rows = data_rows(root, REGISTRY, HEADER)
    except Refusal:
        return
    seen: dict[str, str] = {}
    for _number, cells in rows:
        if len(cells) != len(HEADER):
            continue
        _path, kind, source, _reason = cells
        if kind != "merge-config-fail-closed" or not source.startswith("file:"):
            continue
        rel = source[5:]
        frag = root / rel
        if not frag.is_file():
            continue
        for lineno, raw in enumerate(frag.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            ln = raw.strip()
            if not ln or (ln.startswith("#") and "is not set" not in ln):
                continue
            m = KCONFIG_SYM_RE.match(ln)
            if not m:
                continue
            sym = m.group(1) or m.group(3)
            if sym in seen:
                errors.append(
                    "%s:%d: duplicate kernel symbol %s (already claimed by %s)"
                    % (rel, lineno, sym, seen[sym])
                )
            else:
                seen[sym] = rel


def openwrt_files(root: Path) -> list[str]:
    """Every tracked file under openwrt/, or a walk when git cannot tell."""
    files = sorted(name for name in tracked_files(root) if name.startswith("openwrt/"))
    if files:
        return files
    base = root / "openwrt"
    if not base.is_dir():
        return []
    return sorted(p.relative_to(root).as_posix() for p in base.rglob("*") if p.is_file())


def _check_patch_dir(root: Path, rel_dir: Path, pat: re.Pattern[str], label: str,
                     errors: list[str]) -> int:
    d = root / rel_dir
    if not d.is_dir():
        errors.append("%s: missing patch directory" % rel_dir.as_posix())
        return 0
    seen: dict[str, str] = {}
    count = 0
    for p in sorted(d.iterdir()):
        if p.is_dir():
            errors.append("%s/%s: unexpected subdirectory in patch directory"
                          % (rel_dir.as_posix(), p.name))
            continue
        if not p.is_file():
            continue
        m = pat.match(p.name)
        if not m:
            errors.append("%s/%s: does not match %s naming rule"
                          % (rel_dir.as_posix(), p.name, label))
            continue
        num = m.group(1)
        if num in seen:
            errors.append("%s/%s: duplicate numeric prefix %s (already used by %s)"
                          % (rel_dir.as_posix(), p.name, num, seen[num]))
        else:
            seen[num] = p.name
        count += 1
    if count == 0:
        errors.append("%s: patch directory is empty" % rel_dir.as_posix())
    return count


def check_kernel_patch_series(root: Path, errors: list[str]) -> int:
    """Rule 3: single-source patch dirs use unique, collision-free numbering."""
    total = _check_patch_dir(root, MT6990_PATCHES, MT6990_PATCH_RE, "9800..9999", errors)
    total += _check_patch_dir(root, MT76_PATCHES, MT76_PATCH_RE, "NNN", errors)
    return total


def check_version(root: Path, errors: list[str]) -> int:
    """Rule 5: exactly one VERSION file, and it is the root one.

    A second VERSION is how a tree starts reporting two versions: the build reads
    the root file (ADR-0060 D11), so anything else named VERSION is a copy that
    will drift.
    """
    files = tracked_files(root)
    if files:
        named = [name for name in files if name.rsplit("/", 1)[-1] == "VERSION"]
    else:
        named = sorted(p.relative_to(root).as_posix() for p in root.rglob("VERSION") if p.is_file())
    if named != ["VERSION"]:
        errors.append("VERSION: the tree must carry exactly one VERSION file at the root;"
                      " found %s" % (", ".join(named) or "none"))
    return len(named)


def check_duplicates(root: Path, errors: list[str]) -> None:
    """Rule 4: no file under openwrt/ is a byte-identical second copy."""
    seen: dict[str, str] = {}
    for name in openwrt_files(root):
        path = root / name
        if not path.is_file():
            continue
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if digest in seen:
            errors.append("%s: byte-identical to %s: one fact, one place"
                          % (name, seen[digest]))
        else:
            seen[digest] = name


def check(root: Path) -> int:
    errors: list[str] = []
    named, rows = check_registry(root, errors)
    files = check_target(root, named, errors)
    patches = check_kernel_patch_series(root, errors)
    check_kernel_config_ssot(root, errors)
    check_duplicates(root, errors)
    check_version(root, errors)
    if errors:
        for error in errors:
            print("ERROR v6_single_source_check: " + error)
        print("v6_single_source_check: FAIL (%d errors)" % len(errors))
        return 1
    print("v6_single_source_check: OK (%d rows, %d files under openwrt/target,"
          " %d kernel patch(es), one VERSION)" % (rows, len(files), patches))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root")
    args = ap.parse_args()
    return check(args.root.resolve())


if __name__ == "__main__":
    raise SystemExit(main())
