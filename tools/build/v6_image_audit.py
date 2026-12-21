#!/usr/bin/env python3
"""Audit what a V6 OpenWrt build actually contains.

The tool is host-only and reads build outputs; it never builds, signs or
writes into the source tree. It reports, deterministically, into one JSON
document (``out/v6-image-audit.json`` by default), and refuses - non-zero -
when an input a mode needs is missing or unparseable. Two runs over the same
inputs produce byte-identical output: every list is sorted, no timestamp and
no host path is recorded.

Sections and the inputs they read:

  list           the image ``*.manifest`` (``name - version`` per line), the
                 rootfs SquashFS image, the kernel ``.config``/``kernel.release``
                 and the build identity files (``profiles.json``,
                 ``config.buildinfo``, ``feeds.buildinfo``, ``version.buildinfo``)
  kernel-config  the built kernel ``.config`` as a symbol -> value mapping
  packages       the image package set, and the built package index
                 (``packages/index.json``) minus the image set
  licenses       per-package ``licenses.manifest`` files

``--compare`` judges two audit documents section by section and prints only
the entries that differ. The before/after "the image content list must be
identical" check reads this output.

The build does not write a per-package licence inventory today (measured
2026-12-12: no ``licenses.manifest`` anywhere in the build tree). The reader
below defines the shape the build has to start producing, so that the audit
can refuse an image that has none instead of passing it silently:

  <licenses-dir>/licenses.manifest              one table for every package,
  <licenses-dir>/<package>.licenses.manifest    or one file per package,
  <licenses-dir>/<package>/licenses.manifest    or one directory per package.

Every file is UTF-8 TSV with the header ``package<TAB>license<TAB>file``, one
row per (licence, recorded file) pair; ``file`` may be ``-`` or empty when the
build recorded no file for that licence. ``<package>.licenses.manifest`` must
name the package of its file; in the combined table the package column may
repeat. Blank and ``#`` lines are ignored.

Exit codes: 0 ok; 1 ``--compare`` found a difference, or ``--require-licenses``
found an image package with no entry; 2 a required input is missing or
unparseable (argparse also exits 2 on bad usage).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

_TOOLS_DIR = str(Path(__file__).resolve().parents[1])
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
from lglib.hashing import sha256_bytes, sha256_file  # noqa: E402

SCHEMA = "v6.image.audit.v1"
LICENSE_SUFFIX = ".licenses.manifest"
LICENSE_HEADER = ("package", "license", "file")
MANIFEST_LINE = re.compile(r"^(\S+) - (\S.*)$")
KCONFIG_SET = re.compile(r"^(CONFIG_[A-Za-z0-9_]+)=(.*)$")
KCONFIG_UNSET = re.compile(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$")
SYMLINK_MARK = " -> "
# unsquashfs -ll: mode owner/group size date time path. A device node's size
# column is "major, minor" (two tokens), so it cannot be split on whitespace.
UNSQUASHFS_LINE = re.compile(
    r"^(?P<mode>[dlbcps-][rwxStTs-]{9})\s+(?P<owner>\S+)\s+"
    r"(?P<size>\d+(?:,\s*\d+)?)\s+"
    r"(?P<date>\d{4}-\d{2}-\d{2})\s+(?P<time>\d{2}:\d{2})\s+(?P<name>.+)$"
)

# What a squashfs inode's mode character means in the audit document.
INODE_TYPES = {
    "-": "file",
    "d": "dir",
    "l": "symlink",
    "b": "block",
    "c": "char",
    "p": "fifo",
    "s": "socket",
}


class AuditError(Exception):
    """An input named on the command line could not be read as its format."""


def canonical_json(obj) -> str:
    """The one spelling a digest is taken over: sorted keys, no whitespace."""
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def digest_of(obj) -> str:
    return sha256_bytes(canonical_json(obj).encode("utf-8"))


def seal(payload: dict) -> dict:
    """A section plus the digest of everything else in it."""
    body = {key: value for key, value in payload.items() if key != "digest"}
    sealed = dict(body)
    sealed["digest"] = digest_of(body)
    return sealed


def sha_or_none(path: Path | None) -> str | None:
    return sha256_file(path) if path is not None and path.is_file() else None


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        raise AuditError(f"{path}: {exc}") from exc


# -- inputs ------------------------------------------------------------------

def select_image_dir(build_root: Path, explicit: str | None) -> Path:
    if explicit:
        path = Path(explicit)
        if not path.is_dir():
            raise AuditError(f"image directory does not exist: {path}")
        return path
    targets = build_root / "bin" / "targets"
    candidates = sorted({manifest.parent for manifest in targets.glob("*/*/*.manifest")})
    if len(candidates) == 1:
        return candidates[0]
    if not candidates:
        # A flat directory of build artefacts - the shape an evidence copy takes -
        # is its own image directory: the 0.6 baseline is stored that way, and the
        # audit has to be able to run against the artefacts it was taken from.
        if any(build_root.glob("*.manifest")):
            return build_root
        raise AuditError(
            f"no bin/targets/<target>/ directory with a *.manifest under {build_root};"
            " pass --image-dir"
        )
    raise AuditError(
        "several image directories hold a *.manifest: "
        + ", ".join(str(path.relative_to(build_root)) for path in candidates)
        + "; pass --image-dir"
    )


def select_manifest(image_dir: Path, profile: str | None, explicit: str | None) -> Path:
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise AuditError(f"image manifest does not exist: {path}")
        return path
    if profile:
        matches = sorted(image_dir.glob(f"*-{profile}.manifest"))
        if len(matches) == 1:
            return matches[0]
        if not matches:
            raise AuditError(f"no *-{profile}.manifest in {image_dir}")
        raise AuditError(
            f"several manifests match profile {profile}: "
            + ", ".join(path.name for path in matches)
        )
    matches = sorted(image_dir.glob("*.manifest"))
    if len(matches) == 1:
        return matches[0]
    if not matches:
        raise AuditError(f"no *.manifest in {image_dir}; pass --manifest")
    raise AuditError(
        "several *.manifest files, choose one with --profile or --manifest: "
        + ", ".join(path.name for path in matches)
    )


def parse_manifest(path: Path) -> list[dict]:
    """The image package list: one ``name - version`` line per package.

    ``include/image.mk`` writes it as ``apk list --quiet --manifest`` piped
    through ``sed 's/ / - /'``, so the separator is exactly three characters.
    """
    entries = []
    seen = set()
    for number, line in enumerate(read_text(path).splitlines(), 1):
        if not line.strip():
            continue
        match = MANIFEST_LINE.match(line)
        if not match:
            raise AuditError(f"{path}:{number}: not 'name - version': {line!r}")
        name, version = match.group(1), match.group(2).strip()
        if name in seen:
            raise AuditError(f"{path}:{number}: package {name} appears twice")
        seen.add(name)
        entries.append({"name": name, "version": version})
    if not entries:
        raise AuditError(f"{path}: no package lines")
    return sorted(entries, key=lambda entry: entry["name"])


PROFILE_FRAGMENTS = (
    "openwrt/target/config-6.18-mt6990.fragment",
    "openwrt/target/config-6.18-lg6151m.fragment",
    "openwrt/target/config-6.18-hardening.fragment",
)


def kernel_profile_lines(
    config: Path,
    fragments: list[Path],
    diag_fragments: list[Path] | None = None,
) -> list[str]:
    """Every place a built kernel config departs from the V6 profile fragments.

    A fragment line that says "is not set" for a symbol this kernel does not
    define is satisfied - the intent holds vacuously - but a fragment that sets a
    value the built config lacks, or sets it differently, is a deviation.
    Optional diagnostic override fragments replace base expectations explicitly.
    """
    built = parse_kernel_config(config)
    lines: list[str] = []
    expected: dict[str, tuple[str, str]] = {}
    for path in fragments:
        for symbol, value in parse_kernel_config(path).items():
            if symbol in expected:
                first, first_value = expected[symbol]
                if first_value != value:
                    lines.append(f"{symbol}: {path.name} says {value}, {first} says {first_value}")
                else:
                    lines.append(f"{symbol}: defined in both {first} and {path.name}")
                continue
            expected[symbol] = (path.name, value)
    for path in diag_fragments or []:
        for symbol, value in parse_kernel_config(path).items():
            expected[symbol] = (path.name, value)
    for symbol, (owner, value) in expected.items():
        actual = built.get(symbol)
        if actual is None:
            if value != "n":
                lines.append(
                    f"{symbol}: {owner} sets {value}, the built .config has no such symbol"
                )
            continue
        if actual != value:
            lines.append(f"{symbol}: {owner} sets {value}, the built .config has {actual}")
    return lines


def parse_kernel_config(path: Path) -> dict[str, str]:
    """A Kconfig file as symbol -> value, with ``# X is not set`` mapped to n.

    The keys keep their value verbatim (quotes included), because a profile
    fragment uses the same spelling and the later comparison is textual.
    """
    symbols: dict[str, str] = {}
    for number, line in enumerate(read_text(path).splitlines(), 1):
        line = line.rstrip("\r")
        match = KCONFIG_SET.match(line)
        if match:
            symbol, value = match.group(1), match.group(2)
        else:
            match = KCONFIG_UNSET.match(line)
            if not match:
                continue
            symbol, value = match.group(1), "n"
        previous = symbols.get(symbol)
        if previous is not None and previous != value:
            raise AuditError(
                f"{path}:{number}: {symbol} is both {previous!r} and {value!r}"
            )
        symbols[symbol] = value
    if not symbols:
        raise AuditError(f"{path}: no CONFIG_ symbols")
    return symbols


def read_profiles(image_dir: Path) -> dict | None:
    path = image_dir / "profiles.json"
    if not path.is_file():
        return None
    try:
        data = json.loads(read_text(path))
    except json.JSONDecodeError as exc:
        raise AuditError(f"{path}: not JSON: {exc}") from exc
    if not isinstance(data, dict):
        raise AuditError(f"{path}: not a JSON object")
    return data


def rootfs_from_profiles(image_dir: Path, profile: str | None,
                         profiles: dict | None) -> Path | None:
    """The profile's rootfs_b image, else the build's own rootfs_b.img copy."""
    if profiles is not None and profile:
        declared = (profiles.get("profiles") or {}).get(profile) or {}
        for image in declared.get("images") or []:
            if image.get("type") == "rootfs_b" and image.get("name"):
                return image_dir / image["name"]
    fallback = image_dir / "rootfs_b.img"
    return fallback if fallback.is_file() else None


def audited_profile(manifest: Path | None, profile: str | None,
                    profiles: dict | None) -> str | None:
    """The device this audit is about: --profile, else the manifest's name."""
    if profile:
        return profile
    if manifest is None:
        return None
    stem = manifest.name[:-len(".manifest")] if manifest.name.endswith(".manifest") \
        else manifest.name
    declared = (profiles or {}).get("profiles")
    if isinstance(declared, dict):
        for name, entry in declared.items():
            if isinstance(entry, dict) and entry.get("image_prefix") == stem:
                return name
    return stem.rsplit("-", 1)[-1]


def check_coherence(image_dir: Path, profile: str | None, profiles: dict | None,
                    problems: list[str]) -> None:
    """One image directory is one build: the profile is listed and its images match."""
    if profiles is None or not profile:
        return
    declared_profiles = profiles.get("profiles")
    if not isinstance(declared_profiles, dict):
        problems.append("profiles.json has no 'profiles' object")
        return
    if profile not in declared_profiles:
        names = ", ".join(sorted(declared_profiles)) or "<none>"
        problems.append(
            f"profiles.json does not list the audited profile {profile!r}; "
            f"it lists: {names}"
        )
        return
    for image in (declared_profiles[profile] or {}).get("images") or []:
        name = image.get("name")
        if not name:
            problems.append(f"profiles.json profile {profile!r} declares an image without a name")
            continue
        path = image_dir / name
        if not path.is_file():
            problems.append(f"declared image {name} does not exist in {image_dir}")
            continue
        expected = image.get("sha256")
        if not expected:
            problems.append(f"declared image {name} has no sha256 in profiles.json")
            continue
        actual = sha256_file(path)
        if actual != expected:
            problems.append(
                f"declared image {name}: sha256 {actual} != profiles.json {expected}"
            )


# -- rootfs ------------------------------------------------------------------

def _parse_unsquashfs_listing(text: str) -> tuple[str, list[dict]]:
    """``unsquashfs -ll`` rows as audit entries.

    A row is: mode owner/group size date time path, where a symlink's path is
    followed by `` -> target``. The first row is the extraction root; every
    path is recorded relative to it.
    """
    root = None
    entries = []
    for line in text.splitlines():
        match = UNSQUASHFS_LINE.match(line)
        if not match:
            raise AuditError(f"unsquashfs -ll: unparseable line: {line!r}")
        mode = match.group("mode")
        kind = INODE_TYPES.get(mode[0])
        if kind is None:
            raise AuditError(f"unsquashfs -ll: unknown mode {mode!r}")
        size_text = match.group("size")
        size = 0 if "," in size_text else int(size_text)
        name = match.group("name")
        target = None
        if kind == "symlink":
            if SYMLINK_MARK not in name:
                raise AuditError(f"unsquashfs -ll: symlink without target: {line!r}")
            name, target = name.split(SYMLINK_MARK, 1)
        if root is None:
            if kind != "dir":
                raise AuditError("unsquashfs -ll: first row is not the root directory")
            root = name
            continue
        if name == root:
            continue
        prefix = root + "/"
        if not name.startswith(prefix):
            raise AuditError(f"unsquashfs -ll: path outside {root}: {name!r}")
        relative = name[len(prefix):]
        parts = relative.split("/")
        if any(part in ("", ".", "..") for part in parts):
            raise AuditError(f"unsquashfs -ll: unsafe path {relative!r}")
        entry = {"path": relative, "type": kind, "size": size}
        if kind == "symlink":
            entry["link"] = target
        entries.append(entry)
    if root is None:
        raise AuditError("unsquashfs -ll: empty listing")
    entries.sort(key=lambda entry: entry["path"])
    return root, entries


def _extract_and_hash(image: Path, entries: list[dict]) -> None:
    """Hash every regular file from one extraction; a missing one stays None."""
    tool = shutil.which("unsquashfs")
    if tool is None:
        return
    temp = tempfile.mkdtemp(prefix="v6-image-audit-")
    try:
        subprocess.run(
            [tool, "-no-progress", "-d", temp, str(image)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
            env=dict(os.environ, LC_ALL="C"),
        )
        for entry in entries:
            if entry["type"] != "file":
                continue
            path = Path(temp).joinpath(*entry["path"].split("/"))
            if path.is_file() and not path.is_symlink():
                entry["sha256"] = sha256_file(path)
    finally:
        shutil.rmtree(temp, ignore_errors=True)


def require_digests(entries: list[dict], image: Path) -> None:
    """Refuse when one listed regular file is not in the extraction.

    A partial extraction is exactly the silent gap this audit exists to
    prevent: the count and the first missing path are named, never dropped.
    """
    regular = [entry for entry in entries if entry["type"] == "file"]
    missing = [entry for entry in regular if not entry.get("sha256")]
    if missing:
        raise AuditError(
            f"{image}: {len(regular)} regular file(s) in the listing, "
            f"{len(missing)} without a digest; first: {missing[0]['path']}"
        )


def rootfs_section(image: Path) -> dict:
    tool = shutil.which("unsquashfs")
    if tool is None:
        raise AuditError(
            f"rootfs image {image} needs unsquashfs on the host to be listed"
        )
    result = subprocess.run(
        [tool, "-ll", str(image)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        env=dict(os.environ, LC_ALL="C"),
    )
    if result.returncode != 0:
        raise AuditError(
            f"{image}: unsquashfs -ll exited {result.returncode}: "
            + result.stderr.decode("utf-8", "replace").strip()
        )
    _root, entries = _parse_unsquashfs_listing(
        result.stdout.decode("utf-8", "replace")
    )
    _extract_and_hash(image, entries)
    require_digests(entries, image)
    payload = {
        "status": "ok",
        "image": {"bytes": image.stat().st_size, "sha256": sha256_file(image)},
        "count": len(entries),
        "entries": entries,
    }
    return seal(payload)

# -- packages ----------------------------------------------------------------

def packages_section(entries: list[dict] | None, packages_dir: Path,
                     explicit: bool, problems: list[str]) -> dict:
    image_names = {entry["name"] for entry in entries or []}
    payload = {
        "status": "missing",
        "image_count": len(image_names),
        "built_count": None,
        "built_not_in_image": None,
    }
    if entries is None:
        return seal(payload)
    if not packages_dir.is_dir():
        if explicit:
            problems.append(f"packages directory does not exist: {packages_dir}")
            payload["status"] = "missing"
        else:
            payload["status"] = "absent"
        return seal(payload)
    index = packages_dir / "index.json"
    if not index.is_file():
        problems.append(f"package index does not exist: {index}")
        payload["status"] = "unreadable"
        return seal(payload)
    try:
        data = json.loads(read_text(index))
    except json.JSONDecodeError as exc:
        problems.append(f"{index}: not JSON: {exc}")
        payload["status"] = "unreadable"
        return seal(payload)
    built = data.get("packages") if isinstance(data, dict) else None
    if not isinstance(built, dict):
        problems.append(f"{index}: no 'packages' object")
        payload["status"] = "unreadable"
        return seal(payload)
    payload["status"] = "ok"
    payload["built_count"] = len(built)
    payload["built_not_in_image"] = sorted(set(built) - image_names)
    return seal(payload)


# -- licences ----------------------------------------------------------------

def _parse_license_table(path: Path, expect: str | None) -> list[tuple[str, str, str | None]]:
    rows = []
    header_seen = False
    for number, line in enumerate(read_text(path).splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        cells = line.split("\t")
        if not header_seen:
            if tuple(cells) != LICENSE_HEADER:
                raise AuditError(
                    f"{path}:{number}: header must be "
                    + "/".join(LICENSE_HEADER) + ", got " + "/".join(cells)
                )
            header_seen = True
            continue
        if len(cells) != len(LICENSE_HEADER):
            raise AuditError(f"{path}:{number}: expected 3 columns, got {len(cells)}")
        package, licence, recorded = (cell.strip() for cell in cells)
        if expect is not None and package != expect:
            raise AuditError(
                f"{path}:{number}: names package {package!r}, file is for {expect!r}"
            )
        if not package:
            raise AuditError(f"{path}:{number}: empty package")
        if not licence:
            raise AuditError(f"{path}:{number}: empty licence")
        rows.append((package, licence, None if recorded in ("", "-") else recorded))
    if not header_seen:
        raise AuditError(f"{path}: no header row")
    if not rows:
        raise AuditError(f"{path}: no licence rows")
    return rows


def _license_manifests(directory: Path) -> list[tuple[str | None, Path]]:
    """(package, file) pairs; a top-level licenses.manifest is a combined table."""
    manifests: list[tuple[str | None, Path]] = []
    combined = directory / "licenses.manifest"
    if combined.is_file():
        manifests.append((None, combined))
    for path in sorted(directory.rglob("*")):
        if not path.is_file():
            continue
        if path.name.endswith(LICENSE_SUFFIX):
            package = path.name[:-len(LICENSE_SUFFIX)]
            if not package:
                raise AuditError(f"{path}: no package name in the file name")
            manifests.append((package, path))
        elif path.name == "licenses.manifest" and path.parent != directory:
            manifests.append((path.parent.name, path))
    return manifests


def licenses_section(entries: list[dict] | None, licenses_dir: Path,
                     problems: list[str]) -> dict:
    payload: dict = {
        "status": "missing",
        "count": 0,
        "with_entry": 0,
        "without_entry": 0,
        "entries": [],
        "missing": [],
        "unmatched": [],
    }
    if entries is None:
        return seal(payload)
    recorded: dict[str, dict] = {}
    try:
        manifests = _license_manifests(licenses_dir) if licenses_dir.is_dir() else []
        if licenses_dir.is_dir() and not manifests:
            problems.append(f"no licenses.manifest files under {licenses_dir}")
        elif not licenses_dir.is_dir():
            problems.append(f"licences directory does not exist: {licenses_dir}")
        for expect, path in manifests:
            for package, licence, recorded_file in _parse_license_table(path, expect):
                slot = recorded.setdefault(
                    package, {"licenses": set(), "files": set()}
                )
                slot["licenses"].add(licence)
                if recorded_file is not None:
                    slot["files"].add(recorded_file)
    except AuditError as exc:
        problems.append(str(exc))
        recorded = {}

    image_names = {entry["name"] for entry in entries}
    missing: list[str] = []
    rows = []
    for entry in entries:
        found = recorded.get(entry["name"])
        if found is None:
            missing.append(entry["name"])
            rows.append({
                "name": entry["name"],
                "version": entry["version"],
                "licenses": [],
                "files": [],
            })
        else:
            rows.append({
                "name": entry["name"],
                "version": entry["version"],
                "licenses": sorted(found["licenses"]),
                "files": sorted(found["files"]),
            })
    if not problems:
        payload["status"] = "partial" if missing else "ok"
    payload.update({
        "count": len(entries),
        "with_entry": len(entries) - len(missing),
        "without_entry": len(missing),
        "entries": rows,
        "missing": missing,
        "unmatched": sorted(set(recorded) - image_names),
    })
    return seal(payload)


# -- the four sections -------------------------------------------------------

def list_section(paths: dict, entries: list[dict] | None,
                 profiles: dict | None, problems: list[str]) -> dict:
    image_dir = paths["image_dir"]
    if not (image_dir / "profiles.json").is_file():
        problems.append(f"profiles.json does not exist in {image_dir}")
    if entries is None:
        packages = seal({"status": "missing", "count": 0, "entries": []})
    else:
        packages = seal({"status": "ok", "count": len(entries), "entries": entries})

    kernel = {"status": "missing", "release": None, "config_sha256": None}
    release_path = paths["kernel_release"]
    if release_path is None or not release_path.is_file():
        problems.append(
            f"kernel release does not exist: {release_path or '<no default>'}"
        )
    else:
        try:
            release = read_text(release_path).strip()
        except AuditError as exc:
            problems.append(str(exc))
        else:
            if not release:
                problems.append(f"{release_path}: empty kernel release")
            else:
                kernel["release"] = release
    config_path = paths["kernel_config"]
    if config_path is None or not config_path.is_file():
        problems.append(
            f"kernel config does not exist: {config_path or '<no default>'}"
        )
    else:
        try:
            symbols = parse_kernel_config(config_path)
        except AuditError as exc:
            problems.append(str(exc))
        else:
            kernel["config_sha256"] = digest_of({"symbols": symbols})
    if kernel["release"] and kernel["config_sha256"]:
        kernel["status"] = "ok"
    elif kernel["release"] or kernel["config_sha256"]:
        kernel["status"] = "partial"
    kernel = seal(kernel)

    rootfs: dict = {"status": "missing", "image": None, "count": 0, "entries": []}
    rootfs_path = paths["rootfs"]
    if rootfs_path is None:
        problems.append("no rootfs image; pass --rootfs")
    elif not rootfs_path.is_file():
        problems.append(f"rootfs image does not exist: {rootfs_path}")
    else:
        try:
            rootfs = rootfs_section(rootfs_path)
        except AuditError as exc:
            problems.append(str(exc))
            rootfs["status"] = "unreadable"
            rootfs["image"] = {
                "bytes": rootfs_path.stat().st_size,
                "sha256": sha256_file(rootfs_path),
            }
            rootfs = seal(rootfs)

    build = {
        "status": "partial",
        "target": None,
        "version_code": None,
        "version_string": None,
        "source_date_epoch": None,
        "profiles_sha256": None,
        "config_buildinfo_sha256": None,
        "feeds_buildinfo_sha256": None,
        "version_buildinfo_sha256": None,
    }
    if profiles is not None:
        build["target"] = profiles.get("target")
        build["version_code"] = profiles.get("version_code")
        build["source_date_epoch"] = profiles.get("source_date_epoch")
        # The epoch moves with the commit, not with the image content; keep
        # it out of the digest a before/after comparison reads.
        stable = {key: value for key, value in profiles.items()
                  if key != "source_date_epoch"}
        build["profiles_sha256"] = digest_of(stable)
    build["config_buildinfo_sha256"] = sha_or_none(image_dir / "config.buildinfo")
    build["feeds_buildinfo_sha256"] = sha_or_none(image_dir / "feeds.buildinfo")
    build["version_buildinfo_sha256"] = sha_or_none(image_dir / "version.buildinfo")
    version_path = image_dir / "version.buildinfo"
    if version_path.is_file():
        try:
            build["version_string"] = read_text(version_path).strip() or None
        except AuditError as exc:
            problems.append(str(exc))
    if all(build[key] is not None for key in (
            "profiles_sha256", "config_buildinfo_sha256",
            "feeds_buildinfo_sha256", "version_buildinfo_sha256")):
        build["status"] = "ok"
    build = seal(build)

    return seal({
        "packages": packages,
        "rootfs": rootfs,
        "kernel": kernel,
        "build": build,
    })


def kernel_config_section(path: Path | None, problems: list[str]) -> dict:
    if path is None or not path.is_file():
        problems.append(f"kernel config does not exist: {path or '<no default>'}")
        return seal({"status": "missing", "count": 0, "symbols": {}})
    try:
        symbols = parse_kernel_config(path)
    except AuditError as exc:
        problems.append(str(exc))
        return {"status": "unreadable", "count": 0, "digest": None, "symbols": {}}
    # The section's digest is the config digest the list section records too,
    # so a profile diff reads one value whichever mode produced the document.
    return {
        "status": "ok",
        "count": len(symbols),
        "digest": digest_of({"symbols": symbols}),
        "symbols": symbols,
    }


# -- compare -----------------------------------------------------------------

def _fmt(value) -> str:
    if value is None:
        return "null"
    if isinstance(value, str):
        return value
    return canonical_json(value)


def _diff_scalar(prefix: str, old, new) -> list[str]:
    if old == new:
        return []
    return [f"~ {prefix}: {_fmt(old)} -> {_fmt(new)}"]


def _diff_mapping(prefix: str, old: dict, new: dict) -> list[str]:
    out = []
    for key in sorted(set(old) | set(new)):
        if key == "digest":
            continue
        if key not in old:
            out.append(f"+ {prefix}.{key}: {_fmt(new[key])}")
        elif key not in new:
            out.append(f"- {prefix}.{key}: {_fmt(old[key])}")
        else:
            out += _diff_scalar(f"{prefix}.{key}", old[key], new[key])
    return out


def _entry_fields(entry: dict, key: str) -> str:
    fields = [f"{name}={_fmt(value)}" for name, value in sorted(entry.items())
              if name != key and value is not None]
    return " ".join(fields)


def _diff_entries(prefix: str, old: list, new: list, key: str) -> list[str]:
    out = []
    old_by = {entry[key]: entry for entry in old}
    new_by = {entry[key]: entry for entry in new}
    for name in sorted(set(old_by) | set(new_by)):
        if name not in old_by:
            fields = _entry_fields(new_by[name], key)
            out.append(f"+ {prefix}.{name}" + (f" {fields}" if fields else ""))
        elif name not in new_by:
            fields = _entry_fields(old_by[name], key)
            out.append(f"- {prefix}.{name}" + (f" {fields}" if fields else ""))
        else:
            before, after = old_by[name], new_by[name]
            for field in sorted(set(before) | set(after)):
                if field == key:
                    continue
                if before.get(field) != after.get(field):
                    out.append(
                        f"~ {prefix}.{name}.{field}: "
                        f"{_fmt(before.get(field))} -> {_fmt(after.get(field))}"
                    )
    return out


def _diff_set(prefix: str, old: list, new: list) -> list[str]:
    if not isinstance(old, list) or not isinstance(new, list):
        return _diff_scalar(prefix, old, new)
    out = [f"+ {prefix}.{item}" for item in sorted(set(new) - set(old))]
    out += [f"- {prefix}.{item}" for item in sorted(set(old) - set(new))]
    return out


def _diff_list_section(old: dict, new: dict) -> list[str]:
    out = []
    out += _diff_scalar("list.packages.status",
                        (old.get("packages") or {}).get("status"),
                        (new.get("packages") or {}).get("status"))
    out += _diff_entries("list.packages.entries",
                         (old.get("packages") or {}).get("entries") or [],
                         (new.get("packages") or {}).get("entries") or [],
                         key="name")
    out += _diff_scalar("list.rootfs.status",
                        (old.get("rootfs") or {}).get("status"),
                        (new.get("rootfs") or {}).get("status"))
    out += _diff_mapping("list.rootfs.image",
                         (old.get("rootfs") or {}).get("image") or {},
                         (new.get("rootfs") or {}).get("image") or {})
    out += _diff_entries("list.rootfs.entries",
                         (old.get("rootfs") or {}).get("entries") or [],
                         (new.get("rootfs") or {}).get("entries") or [],
                         key="path")
    out += _diff_mapping("list.kernel", old.get("kernel") or {},
                         new.get("kernel") or {})
    out += _diff_mapping("list.build", old.get("build") or {},
                         new.get("build") or {})
    return out


def _diff_kernel_config(old: dict, new: dict) -> list[str]:
    out = _diff_scalar("kernel-config.status", old.get("status"), new.get("status"))
    out += _diff_mapping("kernel-config.symbols",
                         old.get("symbols") or {}, new.get("symbols") or {})
    return out


def _diff_packages(old: dict, new: dict) -> list[str]:
    out = _diff_scalar("packages.status", old.get("status"), new.get("status"))
    out += _diff_set("packages.built_not_in_image",
                     old.get("built_not_in_image") or [],
                     new.get("built_not_in_image") or [])
    return out


def _diff_licenses(old: dict, new: dict) -> list[str]:
    out = _diff_scalar("licenses.status", old.get("status"), new.get("status"))
    out += _diff_entries("licenses.entries",
                         old.get("entries") or [], new.get("entries") or [],
                         key="name")
    out += _diff_set("licenses.missing", old.get("missing") or [],
                     new.get("missing") or [])
    out += _diff_set("licenses.unmatched", old.get("unmatched") or [],
                     new.get("unmatched") or [])
    return out


DIFFERS = {
    "list": _diff_list_section,
    "kernel-config": _diff_kernel_config,
    "packages": _diff_packages,
    "licenses": _diff_licenses,
}


def compare_documents(first: dict, second: dict) -> list[str]:
    out = []
    if first.get("schema") != second.get("schema"):
        out.append(f"~ schema: {_fmt(first.get('schema'))} -> {_fmt(second.get('schema'))}")
    if first.get("profile") != second.get("profile"):
        out.append(f"~ profile: {_fmt(first.get('profile'))} -> {_fmt(second.get('profile'))}")
    left = first.get("sections") or {}
    right = second.get("sections") or {}
    for name in sorted(set(left) | set(right)):
        if name not in left:
            out.append(f"+ sections.{name}: present")
            continue
        if name not in right:
            out.append(f"- sections.{name}: present")
            continue
        before, after = left[name], right[name]
        if canonical_json(before) == canonical_json(after):
            continue
        lines = DIFFERS[name](before, after) if name in DIFFERS else []
        if not lines:
            lines = _diff_mapping(f"sections.{name}", before, after)
        out += lines
    return out


def load_document(path: Path) -> dict:
    try:
        data = json.loads(read_text(path))
    except json.JSONDecodeError as exc:
        raise AuditError(f"{path}: not JSON: {exc}") from exc
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        raise AuditError(f"{path}: not a {SCHEMA} document")
    return data


# -- plumbing ----------------------------------------------------------------

def resolve_paths(args, need_image: bool) -> dict:
    explicit_root = args.build_root is not None
    build_root = Path(args.build_root) if explicit_root else Path(".")
    image_dir = select_image_dir(build_root, args.image_dir) if need_image else (
        Path(args.image_dir) if args.image_dir else build_root)
    profile = args.profile
    manifest = None
    manifest_error = None
    if need_image:
        try:
            manifest = select_manifest(image_dir, profile, args.manifest)
        except AuditError as exc:
            manifest_error = str(exc)
    profiles = None
    profiles_error = None
    if need_image:
        try:
            profiles = read_profiles(image_dir)
        except AuditError as exc:
            profiles_error = str(exc)
    audited = args.profile if not need_image else audited_profile(
        manifest, profile, profiles)
    if not need_image:
        rootfs = Path(args.rootfs) if args.rootfs else None
    elif args.rootfs:
        rootfs = Path(args.rootfs)
    else:
        rootfs = rootfs_from_profiles(image_dir, audited, profiles)
    # The kernel inputs normally sit beside the manifest in the image
    # directory; --build-root is the override for a split build tree.
    kernel_root = build_root if explicit_root else image_dir
    kernel_config = Path(args.kernel_config_file) if args.kernel_config_file else (
        kernel_root / "kernel.config")
    kernel_release = Path(args.kernel_release) if args.kernel_release else (
        kernel_root / "kernel.release")
    return {
        "image_dir": image_dir,
        "profile": audited,
        "manifest": manifest,
        "manifest_error": manifest_error,
        "profiles": profiles,
        "profiles_error": profiles_error,
        "rootfs": rootfs,
        "kernel_config": kernel_config,
        "kernel_release": kernel_release,
        "packages_dir": Path(args.packages_dir) if args.packages_dir else (
            image_dir / "packages"),
        "packages_explicit": args.packages_dir is not None,
        "licenses_dir": Path(args.licenses_dir) if args.licenses_dir else (
            image_dir / "licenses"),
        "out": Path(args.out),
    }


def parse_args(argv=None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description=__doc__.split("\n\n")[0],
        epilog="Exit codes: 0 ok; 1 a compare difference or missing licence; "
               "2 a missing or unparseable required input.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--build-root", default=None,
                    help="build root; overrides the image directory for the kernel inputs")
    ap.add_argument("--image-dir",
                    help="bin/targets/<target>/ (default: the single one under --build-root)")
    ap.add_argument("--manifest", help="the image *.manifest (default: the single one)")
    ap.add_argument("--profile", help="select *-<profile>.manifest and its rootfs image")
    ap.add_argument("--kernel-config-file",
                    help="the built kernel .config (default: <image-dir>/kernel.config, "
                         "or <build-root>/kernel.config when --build-root is passed)")
    ap.add_argument("--kernel-release",
                    help="kernel.release (default: <image-dir>/kernel.release, "
                         "or <build-root>/kernel.release when --build-root is passed)")
    ap.add_argument("--rootfs", help="the SquashFS image (default: the profile's rootfs_b image)")
    ap.add_argument("--packages-dir", help="built package index directory (default: <image-dir>/packages)")
    ap.add_argument("--licenses-dir", help="licence manifests (default: <image-dir>/licenses)")
    ap.add_argument("--fragments", nargs="*",
                    help="the profile fragments --kernel-profile judges against "
                         "(default: openwrt/target/config-6.18-{mt6990,lg6151m,hardening}.fragment)")
    ap.add_argument("--diag-fragment", action="append", default=[],
                    help="optional diagnostic override fragment for --kernel-profile")
    ap.add_argument("--out", default="out/v6-image-audit.json",
                    help="output JSON (default: out/v6-image-audit.json)")
    ap.add_argument("--require-licenses", action="store_true",
                    help="exit 1 when an image package has no licence entry")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--list", action="store_true",
                      help="the content list: packages, rootfs files, kernel identity")
    mode.add_argument("--kernel-config", action="store_true",
                      help="the kernel config as symbol -> value plus its digest")
    mode.add_argument("--packages", action="store_true",
                      help="the image package set and built packages not in it")
    mode.add_argument("--licenses", action="store_true",
                      help="the licence inventory; --require-licenses makes gaps fatal")
    mode.add_argument("--kernel-profile", action="store_true",
                      help="compare the built kernel config with the V6 profile fragments")
    mode.add_argument("--compare", nargs=2, metavar=("A", "B"),
                      help="judge two audit documents section by section")
    mode.add_argument("--elf-hardening", nargs="+", metavar="PATH",
                      help="verify ELF64 hardening flags (PIE, Full RELRO, NX, canary)")
    return ap.parse_args(argv)


ELF_MAGIC = b"\x7fELF"
ET_DYN = 3
PT_LOAD = 1
PT_DYNAMIC = 2
PT_INTERP = 3
PT_GNU_STACK = 0x6474E551
PT_GNU_RELRO = 0x6474E552
PF_X = 0x1
DT_NULL = 0
DT_HASH = 4
DT_STRTAB = 5
DT_SYMTAB = 6
DT_STRSZ = 10
DT_SYMENT = 11
DT_BIND_NOW = 24
DT_FLAGS = 30
DF_BIND_NOW = 0x8
DT_FLAGS_1 = 0x6FFFFFFB
DF_1_NOW = 0x1
DF_1_PIE = 0x08000000
SHT_SYMTAB = 2
SHT_DYNSYM = 11


def _vaddr_to_offset(loads: list[tuple[int, int, int]], vaddr: int) -> int | None:
    for p_vaddr, p_filesz, p_offset in loads:
        if p_vaddr <= vaddr < p_vaddr + p_filesz:
            return p_offset + (vaddr - p_vaddr)
    return None


def _has_canary_in_dynamic(data: bytes, endian: str,
                           loads: list[tuple[int, int, int]],
                           dyn_tags: dict[int, int]) -> bool:
    """Fallback canary check via PT_DYNAMIC for sstrip'd ELF64 (e_shnum == 0)."""
    strtab_va = dyn_tags.get(DT_STRTAB)
    strsz = dyn_tags.get(DT_STRSZ, 0)
    if strtab_va is None or strsz <= 0:
        return False
    str_off = _vaddr_to_offset(loads, strtab_va)
    if str_off is None or str_off + strsz > len(data):
        return False
    strtab = data[str_off:str_off + strsz]

    symtab_va = dyn_tags.get(DT_SYMTAB)
    syment = dyn_tags.get(DT_SYMENT, 0)
    hash_va = dyn_tags.get(DT_HASH)
    if hash_va is not None:
        # DT_HASH is present: validate and scan DT_SYMTAB strictly (fail closed
        # on malformed tables instead of falling through to DT_STRTAB).
        if symtab_va is None or syment < 24:
            return False
        sym_off = _vaddr_to_offset(loads, symtab_va)
        hash_off = _vaddr_to_offset(loads, hash_va)
        if sym_off is None or hash_off is None or hash_off + 8 > len(data):
            return False
        _nbucket, nchain = struct.unpack_from(endian + "II", data, hash_off)
        if sym_off + nchain * syment > len(data):
            return False
        for i in range(nchain):
            st_name = struct.unpack_from(endian + "I", data, sym_off + i * syment)[0]
            if st_name < len(strtab):
                end = strtab.find(b"\x00", st_name)
                if end != -1 and strtab[st_name:end] == b"__stack_chk_fail":
                    return True
        return False

    # GNU-hash-only sstrip'd binary: check exact NUL-delimited entries in DT_STRTAB.
    return b"__stack_chk_fail" in strtab.split(b"\x00")


def inspect_elf_hardening(path: Path) -> dict:
    """Inspect an ELF64 binary for PIE, Full RELRO, NX, and stack canary."""
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != ELF_MAGIC or data[4] != 2:
        raise AuditError(f"{path}: not an ELF64 binary")
    endian = "<" if data[5] == 1 else ">" if data[5] == 2 else ""
    if not endian:
        raise AuditError(f"{path}: invalid ELF endianness")

    e_type = struct.unpack_from(endian + "H", data, 16)[0]
    e_phoff, e_shoff = struct.unpack_from(endian + "QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from(
        endian + "HHHH", data, 54
    )

    has_relro = False
    has_nx = False
    has_interp = False
    bind_now = False
    is_pie_flag = False
    dyn_off = dyn_sz = 0
    loads: list[tuple[int, int, int]] = []
    dyn_tags: dict[int, int] = {}

    if e_phnum > 0 and e_phentsize < 56:
        raise AuditError(f"{path}: invalid program header entry size {e_phentsize}")
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            raise AuditError(f"{path}: truncated program header")
        p_type, p_flags, p_offset, p_vaddr, _p_paddr, p_filesz = struct.unpack_from(
            endian + "IIQQQQ", data, off
        )
        if p_type == PT_LOAD:
            loads.append((p_vaddr, p_filesz, p_offset))
        elif p_type == PT_GNU_RELRO:
            has_relro = True
        elif p_type == PT_GNU_STACK:
            has_nx = (p_flags & PF_X) == 0
        elif p_type == PT_INTERP:
            has_interp = True
        elif p_type == PT_DYNAMIC:
            dyn_off, dyn_sz = p_offset, p_filesz

    if dyn_sz > 0:
        if dyn_off == 0 or dyn_off + dyn_sz > len(data):
            raise AuditError(f"{path}: truncated PT_DYNAMIC segment")
        for off in range(dyn_off, dyn_off + dyn_sz - 15, 16):
            d_tag, d_val = struct.unpack_from(endian + "qQ", data, off)
            if d_tag == DT_NULL:
                break
            if d_tag in (DT_HASH, DT_STRTAB, DT_SYMTAB, DT_STRSZ, DT_SYMENT):
                dyn_tags[d_tag] = d_val
            if d_tag == DT_BIND_NOW:
                bind_now = True
            elif d_tag == DT_FLAGS and (d_val & DF_BIND_NOW):
                bind_now = True
            elif d_tag == DT_FLAGS_1:
                if d_val & DF_1_NOW:
                    bind_now = True
                if d_val & DF_1_PIE:
                    is_pie_flag = True

    # Check .dynsym and .symtab for __stack_chk_fail (stack protector emitted).
    has_canary = False
    sections = []
    if e_shnum > 0 and e_shentsize < 64:
        raise AuditError(f"{path}: invalid section header entry size {e_shentsize}")
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        if off + 64 > len(data):
            raise AuditError(f"{path}: truncated section header")
        sh = struct.unpack_from(endian + "IIQQQQIIQQ", data, off)
        sections.append(sh)
    for sh in sections:
        sh_type, sh_offset, sh_size, sh_link, sh_entsize = sh[1], sh[4], sh[5], sh[6], sh[9]
        if sh_type not in (SHT_SYMTAB, SHT_DYNSYM) or sh_entsize < 24 or sh_link >= len(sections):
            continue
        str_off, str_size = sections[sh_link][4], sections[sh_link][5]
        if sh_offset + sh_size > len(data) or str_off + str_size > len(data):
            continue
        strtab = data[str_off:str_off + str_size]
        for off in range(sh_offset, sh_offset + sh_size - 23, sh_entsize):
            st_name = struct.unpack_from(endian + "I", data, off)[0]
            if st_name < len(strtab):
                end = strtab.find(b"\x00", st_name)
                if end != -1 and strtab[st_name:end] == b"__stack_chk_fail":
                    has_canary = True
                    break
        if has_canary:
            break
    if not has_canary and e_shnum == 0 and dyn_tags and loads:
        has_canary = _has_canary_in_dynamic(data, endian, loads, dyn_tags)

    pie_ok = (e_type == ET_DYN) and (is_pie_flag or has_interp)
    relro_ok = has_relro and bind_now
    issues = []
    if not pie_ok:
        issues.append("no-PIE")
    if not relro_ok:
        issues.append("no-full-RELRO" if has_relro else "no-RELRO")
    if not has_nx:
        issues.append("no-NX")
    if not has_canary:
        issues.append("no-canary")
    return {
        "path": str(path),
        "pie": pie_ok,
        "full_relro": relro_ok,
        "nx": has_nx,
        "canary": has_canary,
        "issues": issues,
    }


def run(args) -> int:
    if args.elf_hardening:
        failed = 0
        checked = 0
        for raw in args.elf_hardening:
            p = Path(raw)
            if not p.is_file():
                raise AuditError(f"missing ELF file {p}")
            res = inspect_elf_hardening(p)
            checked += 1
            if res["issues"]:
                failed += 1
                print(f"FAIL {p}: {', '.join(res['issues'])}")
            else:
                print(f"OK   {p}: PIE FULL_RELRO NX CANARY")
        print(f"v6_image_audit: elf-hardening {'FAIL' if failed else 'OK'} ({checked - failed}/{checked} passed)")
        return 1 if failed else 0
    if args.kernel_profile:
        config = Path(args.kernel_config_file) if args.kernel_config_file else Path("kernel.config")
        fragments = [Path(p) for p in (args.fragments or PROFILE_FRAGMENTS)]
        diag_fragments = [Path(p) for p in args.diag_fragment]
        for path in [config, *fragments, *diag_fragments]:
            if not path.is_file():
                raise AuditError(f"missing {path}")
        lines = kernel_profile_lines(config, fragments, diag_fragments)
        for line in lines:
            print(line)
        symbols = {symbol for path in [*fragments, *diag_fragments] for symbol in parse_kernel_config(path)}
        print("v6_image_audit: %s (%d fragment symbol(s) over %d file(s))"
              % ("kernel profile OK" if not lines else "kernel profile FAIL",
                 len(symbols), len(fragments) + len(diag_fragments)))
        return 1 if lines else 0
    if args.compare:
        first = load_document(Path(args.compare[0]))
        second = load_document(Path(args.compare[1]))
        lines = compare_documents(first, second)
        for line in lines:
            print(line)
        return 1 if lines else 0

    all_mode = not any((args.list, args.kernel_config, args.packages, args.licenses))
    need_image = all_mode or args.list or args.packages or args.licenses
    paths = resolve_paths(args, need_image)
    problems: list[str] = []
    if paths["manifest_error"]:
        problems.append(paths["manifest_error"])
    if paths["profiles_error"]:
        problems.append(paths["profiles_error"])

    entries = None
    if paths["manifest"] is not None:
        try:
            entries = parse_manifest(paths["manifest"])
        except AuditError as exc:
            problems.append(str(exc))
    if need_image and paths["manifest"] is not None:
        check_coherence(paths["image_dir"], paths["profile"], paths["profiles"],
                        problems)

    sections = {}
    if all_mode or args.list:
        sections["list"] = list_section(paths, entries, paths["profiles"], problems)
    if all_mode or args.kernel_config:
        sections["kernel-config"] = kernel_config_section(
            paths["kernel_config"], problems)
    if all_mode or args.packages:
        sections["packages"] = packages_section(
            entries, paths["packages_dir"], paths["packages_explicit"], problems)
    licenses_missing = 0
    if all_mode or args.licenses:
        sections["licenses"] = licenses_section(
            entries, paths["licenses_dir"], problems)
        licenses_missing = sections["licenses"].get("without_entry", 0)

    doc = {
        "schema": SCHEMA,
        "profile": paths["profile"],
        "sections": sections,
    }
    out = paths["out"]
    out.parent.mkdir(parents=True, exist_ok=True)
    # Bytes are the audit's identity: a Windows text-mode write would turn
    # every \n into \r\n, and two runs would stop being byte-identical.
    out.write_bytes((json.dumps(doc, indent=2, sort_keys=True, ensure_ascii=False)
                     + "\n").encode("utf-8"))

    for problem in problems:
        print(f"v6_image_audit: {problem}", file=sys.stderr)
    if problems:
        return 2
    if args.require_licenses and licenses_missing:
        return 1
    return 0


def main(argv=None) -> int:
    args = parse_args(argv)
    try:
        return run(args)
    except AuditError as exc:
        print(f"v6_image_audit: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
