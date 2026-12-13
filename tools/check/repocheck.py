#!/usr/bin/env python3
"""Validate VERSION, CHANGELOG, registries, source pins and tracked binaries.

--release is the V5 release gate and the only place the major is pinned to 5;
the default path runs on both generations and judges the version by shape.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from _common import BIN_EXT, ROOT, TrackedSetRefused, read_tsv_rows, tracked_files_or_refuse

# The charter's ladder: alpha.N, beta.N, rc.N, x.y.z - and the intermediate a
# dev build carries, "<stage>.<next>.dev.<N>", which sorts below the number it
# follows (charter 5.1). release_versions() already treated ".dev." as a build
# and not a release; this is the same rule in the shape.
SEMVER = re.compile(
    r"^(?P<major>\d+)\.(?P<minor>\d+)\.(?P<patch>\d+)"
    r"(?:-(?P<pre>alpha|beta|rc)\.(?P<n>\d+)(?:\.dev\.(?P<dev>\d+))?)?$"
)
SHA256 = re.compile(r"^[0-9a-f]{64}$")

# Public repository baseline starts at beta+ (ADR-0058): no pre-charter or
# pre-manifest alpha releases are grandfathered here.
PRE_CHARTER_TAGS = frozenset()
PRE_MANIFEST_RELEASES = frozenset()
MANIFEST_FILES = ("manifest.json", "SHA256SUMS", "sbom.spdx.json")

# ADR-0058: from beta on, the manifest carries a detached SSH signature by the
# release key. The alpha releases keep their recorded, unsigned manifests.
RELEASE_SIGNING_FROM = "5.0.0-beta.1"
MANIFEST_SIG = "manifest.json.sig"


def read_tsv(path: Path, header: list[str]) -> list[dict[str,str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh, delimiter="\t")
        if reader.fieldnames != header:
            raise ValueError(f"{path.name}: header {reader.fieldnames}, expected {header}")
        return list(reader)


def git_files() -> list[Path]:
    # The binary/size scan names the set it judged; an unreadable or empty
    # tracked set is a refusal, not a pass over zero files.
    return [ROOT / name for name in tracked_files_or_refuse()]


def tag_is_signed(raw: str) -> bool:
    """Does this tag object carry a signature?

    Two shapes exist and only one was checked: GPG puts its signature in a
    `gpgsig` header, while an SSH signature (git's `gpg.format=ssh`, which is
    what this repository signs with) is armored and appended *after* the tag
    message. A gate that looked only for the header would have reported the
    first tag made under charter 5.3's rule as unsigned - which is exactly what
    happened when that tag was cut (2026-11-22).
    """
    return (chr(10) + "gpgsig ") in raw or "-----BEGIN SSH SIGNATURE-----" in raw


def tag_state(version, root=None):
    """(exists, annotated, signed) for tag v<version> in a checkout."""
    ref = "v" + version
    try:
        raw = subprocess.check_output(
            ["git", "-C", str(ROOT if root is None else root), "cat-file", "-p", ref],
            text=True, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return (False, False, False)
    annotated = raw.startswith("object ")
    return (True, annotated, tag_is_signed(raw))


def tag_problem(version, root=None):
    """Why a release tag fails charter 5.3, or None when it passes.

    PRE_CHARTER_TAGS is grandfathered: its tags were made before the rule was
    enforced, so their state is reported by --tag-audit but never fails the
    gate. Any other release must be annotated and signed.
    """
    exists, annotated, signed = tag_state(version, root)
    if not exists:
        reason = "has no tag (a build, not a release - charter 5.3)"
    elif not annotated:
        reason = "tag is not annotated"
    elif not signed:
        reason = "tag is unsigned (release.py --tag-only signs from the manifest)"
    else:
        return None
    return None if version in PRE_CHARTER_TAGS else reason


def _git_bytes(*args: str, root=None) -> bytes | None:
    try:
        return subprocess.check_output(
            ["git", "-C", str(ROOT if root is None else root), *args],
            stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return None


def tag_message(version, root=None) -> str:
    """The message of tag v<version>; empty when there is no annotated tag."""
    raw = _git_bytes("cat-file", "-p", "v" + version, root=root)
    if raw is None or not raw.startswith(b"object "):
        return ""
    return raw.decode("utf-8", "replace").split("\n\n", 1)[1]


def version_key(version: str) -> tuple[int, ...]:
    """A sortable key for a release version; dev builds never reach this gate."""
    m = SEMVER.match(version)
    if not m:
        return (0, 0, 0, 0, 0, 0)
    stage = {"alpha": 0, "beta": 1, "rc": 2, None: 3}[m.group("pre")]
    # A dev build sorts below the number it follows: alpha.1.dev.1 < alpha.1.
    return (int(m.group("major")), int(m.group("minor")), int(m.group("patch")),
            stage, int(m.group("n") or 0), 0 if m.group("dev") else 1)


def requires_manifest_signature(version: str) -> bool:
    return version_key(version) >= version_key(RELEASE_SIGNING_FROM)


def manifest_signature_problem(version, root=None):
    """Why a beta-or-later manifest signature fails ADR-0058, or None.

    The signed root is manifest.json, not SHA256SUMS: the checksum list only
    covers files in git and cannot name the images. The signature is checked
    against the tracked release_allowed_signers with the release principal.
    """
    if not requires_manifest_signature(version):
        return None
    ref = "v" + version
    folder = "releases/%s/" % version
    signature = _git_bytes("cat-file", "-p", ref + ":" + folder + MANIFEST_SIG, root=root)
    if signature is None:
        return "tag does not carry %s%s (ADR-0058)" % (folder, MANIFEST_SIG)
    manifest = _git_bytes("cat-file", "-p", ref + ":" + folder + "manifest.json", root=root)
    if manifest is None:
        return "tag does not carry %smanifest.json (ADR-0058)" % folder
    signers = _git_bytes("cat-file", "-p",
                         ref + ":docs/reference/release_allowed_signers", root=root)
    if signers is None:
        return "tag does not carry docs/reference/release_allowed_signers (ADR-0058)"
    with tempfile.TemporaryDirectory() as td:
        manifest_path = Path(td) / "manifest.json"
        signature_path = Path(td) / MANIFEST_SIG
        signers_path = Path(td) / "release_allowed_signers"
        manifest_path.write_bytes(manifest)
        signature_path.write_bytes(signature)
        signers_path.write_bytes(signers)
        principal = "release@lg6151m" if version.startswith("6.") else "release@v5"
        namespace = "lg6151m-release" if version.startswith("6.") else "v5-release"
        try:
            with manifest_path.open("rb") as fh:
                res = subprocess.run(
                    ["ssh-keygen", "-Y", "verify", "-f", str(signers_path),
                     "-I", principal, "-n", namespace, "-s", str(signature_path)],
                    stdin=fh, capture_output=True, text=True)
        except OSError as exc:
            return "ssh-keygen: %s" % exc
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip()
        return "manifest signature does not verify: %s" % detail
    return None


def manifest_problem(version, root=None):
    """Why a release fails the manifest half of charter 5.3, or None when it passes.

    Charter 5.3: a release is a tag whose tree carries releases/<version>/
    with a manifest, a checksum list and an SBOM that name one another, and a
    tag message that names the manifest's digest. Everything is read from the
    tag's own tree, so the gate judges what was released and not what the
    working copy holds today. The pre-charter tags and the pre-manifest
    releases are grandfathered; every other release must carry all of it.
    """
    if version in PRE_CHARTER_TAGS or version in PRE_MANIFEST_RELEASES:
        return None
    ref = "v" + version
    folder = "releases/%s/" % version
    for name in MANIFEST_FILES:
        if _git_bytes("cat-file", "-p", ref + ":" + folder + name, root=root) is None:
            return "tag does not carry %s%s (charter 5.3)" % (folder, name)
    try:
        manifest = json.loads(_git_bytes("cat-file", "-p", ref + ":" + folder + "manifest.json",
                                         root=root))
    except ValueError:
        return "%smanifest.json is not JSON" % folder
    if manifest.get("version") != version:
        return "%smanifest.json names version %r" % (folder, manifest.get("version"))
    sums = _git_bytes("cat-file", "-p", ref + ":" + folder + "SHA256SUMS", root=root)
    digest = hashlib.sha256(sums).hexdigest()
    if manifest.get("manifest_sha256") != digest:
        return "%smanifest.json does not name the digest of its SHA256SUMS" % folder
    for artifact in manifest.get("artifacts", []):
        path = artifact.get("path", "")
        data = _git_bytes("cat-file", "-p", ref + ":" + path, root=root)
        if data is None or hashlib.sha256(data).hexdigest() != artifact.get("sha256"):
            return "tag does not carry %s as the manifest hashes it" % path
    if digest not in tag_message(version, root):
        return "tag message does not name manifest sha256 %s" % digest
    signature_problem = manifest_signature_problem(version, root=root)
    if signature_problem:
        return signature_problem
    return None


def version_problem(version, release=False, generation="v5"):
    """The version's shape, and - only under --release - its generation.

    The major is not judged in the default path. This repository carries two
    generations at once: V5 on release/5.0 and V6 on main. The default check
    runs on both, so it judges the shape. What a release may call itself is
    judged at the one moment it matters, by --release (charter 5.3,
    runbooks/release.md). Returns None when there is nothing to report.
    """
    m = SEMVER.match(version)
    if not m:
        return f"VERSION: invalid semver {version!r}"
    expected_major = "6" if generation == "v6" else "5"
    if release and m.group("major") != expected_major:
        return f"release: VERSION {version!r} is not a {expected_major}.x {generation.upper()} release"
    return None


def release_versions(root=None):
    """The ledger's releases: every VERSIONS.tsv version that is not a dev
    build (charter 5.3: a build without a signed tag is not a release).

    A generation label (`g18`) is a kernel build recorded in the same ledger,
    not a release: it has no tag and must not be asked for one.
    """
    out = []
    with ((ROOT if root is None else Path(root)) / "VERSIONS.tsv").open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh, delimiter=chr(9)):
            v = (row.get("version") or "").strip()
            if v.startswith("g") and v[1:].isdigit():
                continue
            if v and ".dev." not in v and v not in out:
                out.append(v)
    return out


def generation_registry(root=None):
    """The generation registry's rows, and the errors of its shape (ADR-0046 T10).

    The rule is docs/reference/kernel-build-governance.md section 4.4: a row
    is `g<N>`, staged, current or retired, built under the commit clock or
    the legacy one; its digests are real and its recipe is the hash of its
    five parts; an unpinned row (a generation whose recipe is not on record)
    is retired and legacy, or it is nothing; exactly one row is current and
    it is the generation the newest p25 row of flash-state.tsv names; every
    `g<N>` in VERSIONS.tsv has a row; and against HEAD nothing immutable
    moved. `root` is a parameter because a host test builds its own.
    """
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "build"))
    import kernel_identity as ki

    home = ROOT if root is None else Path(root)
    path = home / ki.REGISTRY
    if not path.is_file():
        return [], [f"{ki.REGISTRY}: missing - every kernel generation is a row of it (ADR-0046)"]
    try:
        rows = [dict(zip(ki.REGISTRY_HEADER, cells))
                for cells in read_tsv_rows(path, header=ki.REGISTRY_HEADER)]
    except ValueError as exc:
        return [], [str(exc)]
    errors: list[str] = []
    seen: set[str] = set()
    digest = re.compile(SHA256)
    for row in rows:
        where = f"{ki.REGISTRY} {row['gen'] or '?'}"
        if not ki.GEN.fullmatch(row["gen"]):
            errors.append(f"{where}: gen is not g<N>")
        if row["gen"] in seen:
            errors.append(f"{where}: the generation appears twice")
        seen.add(row["gen"])
        if row["status"] not in ki.STATUS:
            errors.append(f"{where}: status {row['status']!r} is not one of {', '.join(ki.STATUS)}")
        if row["clock"] not in ki.CLOCK:
            errors.append(f"{where}: clock {row['clock']!r} is not one of {', '.join(ki.CLOCK)}")
        parts = {name: row[name] for name in ki.PARTS}
        pinned = any(digest.fullmatch(value) for value in parts.values())
        if pinned:
            for name, value in {**parts, "recipe": row["recipe"]}.items():
                if not digest.fullmatch(value):
                    errors.append(f"{where}: {name} is not a sha256")
            if all(digest.fullmatch(value) for value in parts.values()) and row["recipe"] != ki.recipe(parts):
                errors.append(f"{where}: recipe is not the hash of its five parts")
            for name in ("image_sha256", "dtb_sha256"):
                if not digest.fullmatch(row[name]):
                    errors.append(f"{where}: {name} is not a sha256")
        elif (row["status"], row["clock"]) != ("retired", "legacy") or any(
                value not in ("", ki.UNKNOWN) for value in {**parts, "recipe": row["recipe"]}.values()):
            errors.append(f"{where}: a row without a recipe must be retired and legacy, its digests"
                          f" all '{ki.UNKNOWN}'")
        for name in ("boot_img_sha256", *("image_sha256", "dtb_sha256")):
            if row[name] and not digest.fullmatch(row[name]):
                errors.append(f"{where}: {name} is not a sha256")
    current = [row["gen"] for row in rows if row["status"] == "current"]
    if len(current) != 1:
        errors.append(f"{ki.REGISTRY}: {len(current)} rows are current, exactly one must be")
    else:
        flash_path = next((p for p in (home / "_local" / "flash-state.tsv", home / "flash-state.tsv") if p.is_file()), None)
        if flash_path is not None:
            try:
                newest = ki.flash_generation(flash_path.read_text(encoding="utf-8", errors="replace"))
            except ki.IdentityError as exc:
                errors.append(str(exc))
            else:
                if current[0] != newest:
                    errors.append(f"{ki.REGISTRY}: {current[0]} is current but {flash_path.name} names"
                                  f" boot-{newest}: the row follows the slot in the same change")
    with (home / "VERSIONS.tsv").open(encoding="utf-8", newline="") as fh:
        named = {row["version"].strip() for row in csv.DictReader(fh, delimiter=chr(9))
                 if ki.GEN.fullmatch((row.get("version") or "").strip())}
    for gen in sorted(named - seen, key=lambda text: int(text[1:])):
        errors.append(f"{ki.REGISTRY}: VERSIONS.tsv records {gen} and the registry has no row for it")
    return rows, errors


def registry_drift(root=None) -> list[str]:
    """What an edit changed in a row that is written once (against HEAD)."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "build"))
    import kernel_identity as ki

    home = ROOT if root is None else Path(root)
    now, _ = generation_registry(home)
    if not now:
        return []
    try:
        was = subprocess.check_output(["git", "-C", str(home), "show", f"HEAD:{ki.REGISTRY}"],
                                      text=True, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return []
    before = {row[ki.REGISTRY_HEADER.index("gen")]: row
              for row in read_tsv_rows_text(was, header=ki.REGISTRY_HEADER)}
    errors = []
    for row in now:
        old = before.get(row["gen"])
        if old is None:
            continue
        for name in ki.IMMUTABLE:
            if old[ki.REGISTRY_HEADER.index(name)] not in ("", ki.UNKNOWN) and \
                    old[ki.REGISTRY_HEADER.index(name)] != row[name]:
                errors.append(f"{ki.REGISTRY} {row['gen']}: {name} is written once; HEAD has"
                              f" {old[ki.REGISTRY_HEADER.index(name)][:16]}, the tree has {row[name][:16]}")
    return errors


def read_tsv_rows_text(text: str, header: tuple[str, ...]) -> list[list[str]]:
    rows: list[list[str]] = []
    seen = False
    for cells in (line.split("\t") for line in text.splitlines()):
        if not cells or not cells[0].strip() or cells[0].startswith("#"):
            continue
        if not seen:
            if tuple(cell.strip() for cell in cells) != tuple(header):
                raise ValueError("header")
            seen = True
            continue
        rows.append([cell.strip() for cell in cells])
    return rows

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--release", action="store_true", help="also require a clean tree, matching tag, and a signed tag per release row")
    ap.add_argument("--generation", choices=("v5", "v6"), default="v5", help="target generation for --release")
    ap.add_argument("--tag-audit", action="store_true", help="print the per-release tag table (existence, annotation, signature, manifest) and exit")
    args = ap.parse_args()
    if args.tag_audit:
        rows = 0
        pre = 0
        problems = 0
        for ledger_version in release_versions():
            exists, annotated, signed = tag_state(ledger_version)
            rows += 1
            if ledger_version in PRE_CHARTER_TAGS or ledger_version in PRE_MANIFEST_RELEASES:
                flag = "  pre-charter" if ledger_version in PRE_CHARTER_TAGS else "  pre-manifest"
                pre += 1
                manifest = "recorded"
            elif exists and annotated and signed and manifest_problem(ledger_version) is None:
                flag = ""
                manifest = "ok"
            else:
                flag = "  <-- gap"
                problems += 1
                manifest = manifest_problem(ledger_version) or "ok"
            print(f"v{ledger_version}: exists={exists} annotated={annotated} signed={signed} "
                  f"manifest={manifest}{flag}")
        print(f"tag-audit: {rows} releases, {pre} grandfathered, {problems} enforced gaps")
        return 1 if problems else 0
    errors: list[str] = []
    version = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
    problem = version_problem(version, release=args.release, generation=args.generation)
    if problem:
        errors.append(problem)
    changelog = (ROOT / "CHANGELOG.md").read_text(encoding="utf-8")
    if f"## [{version}]" not in changelog:
        errors.append(f"CHANGELOG: missing heading for {version}")
    if not (ROOT / "COMPATIBILITY.md").exists():
        errors.append("COMPATIBILITY.md missing")

    try:
        versions = read_tsv(ROOT / "VERSIONS.tsv", ["path","version","kind","target","sha256","source","notes"])
    except Exception as exc:
        errors.append(str(exc))
        versions = []
    for row in versions:
        if not row["path"] or not row["version"] or not row["kind"]:
            errors.append(f"VERSIONS: incomplete row {row}")

    try:
        sources = read_tsv(ROOT / "sources.lock", ["name","url","ref","sha256","license","notes"])
    except Exception as exc:
        errors.append(str(exc))
        sources = []
    for row in sources:
        if not row["url"].startswith("https://"):
            errors.append(f"sources.lock: {row['name']} URL is not https")
        if row["ref"].lower() == "latest":
            errors.append(f"sources.lock: {row['name']} uses latest")
        if not SHA256.match(row["sha256"]):
            errors.append(f"sources.lock: {row['name']} sha256 invalid")

    try:
        firmware = read_tsv(ROOT / "firmware.lock", ["name","path","bytes","sha256","origin","redistributable","notes"])
    except Exception as exc:
        errors.append(str(exc))
        firmware = []
    names = set()
    for row in firmware:
        if row["name"] in names:
            errors.append(f"firmware.lock: duplicate {row['name']}")
        names.add(row["name"])
        if not SHA256.match(row["sha256"]):
            errors.append(f"firmware.lock: {row['name']} sha256 invalid")
        try:
            if int(row["bytes"]) <= 0:
                raise ValueError
        except ValueError:
            errors.append(f"firmware.lock: {row['name']} bytes invalid")
        p = Path(row["path"])
        if not p.is_absolute() and (ROOT / p).exists():
            errors.append(f"firmware.lock: binary present in repo {row['path']}")

    try:
        toolchain = read_tsv(ROOT / "toolchain.lock", ["name","version","source","sha256","notes"])
    except Exception as exc:
        errors.append(str(exc))
        toolchain = []
    for row in toolchain:
        if not row["version"]:
            errors.append(f"toolchain.lock: {row['name']} missing version")
        if row["sha256"] != "-" and not SHA256.match(row["sha256"]):
            errors.append(f"toolchain.lock: {row['name']} sha256 invalid")

    # The generation registry (ADR-0046): checked when V5 kernel governance is present.
    generations: list = []
    if (ROOT / "configs" / "kernel" / "generations.tsv").is_file():
        generations, problems = generation_registry()
        errors.extend(problems)
        errors.extend(registry_drift())

    try:
        tracked = git_files()
    except TrackedSetRefused as exc:
        errors.append(str(exc))
        tracked = []
    for path in tracked:
        if path.suffix.lower() in BIN_EXT:
            errors.append(f"tracked binary: {path.relative_to(ROOT)}")
        try:
            if path.stat().st_size > 10 * 1024 * 1024:
                errors.append(f"tracked file >10MB: {path.relative_to(ROOT)}")
        except OSError:
            pass


    if args.release:
        try:
            dirty = subprocess.check_output(["git", "-C", str(ROOT), "status", "--porcelain"]).strip()
            tags = subprocess.check_output(["git", "-C", str(ROOT), "tag", "--points-at", "HEAD"], text=True).split()
        except (OSError, subprocess.CalledProcessError) as exc:
            errors.append(f"release: git check failed: {exc}")
            dirty, tags = b"x", []
        if dirty:
            errors.append("release: working tree is not clean")
        if f"v{version}" not in tags:
            errors.append(f"release: HEAD is not tagged v{version}")
        # W14: the whole ledger, not just HEAD. Nine releases had no tag at
        # all and all twenty-seven existing tags were unsigned, while
        # release-check stayed silent; the gate now names every offender -
        # except the frozen pre-charter set, which is recorded rather than
        # rewritten (--tag-audit is the record; docs/runbooks/release.md).
        # Since 2026-12-03 the manifest directory is judged the same way.
        for ledger_version in release_versions():
            reason = tag_problem(ledger_version) or manifest_problem(ledger_version)
            if reason:
                errors.append(f"release: v{ledger_version} {reason}")

    if errors:
        for error in errors:
            print(f"ERROR {error}")
        print(f"repocheck: FAIL ({len(errors)} errors)")
        return 1
    print(f"repocheck: OK (version {version}, {len(sources)} sources, {len(firmware)} firmware,"
          f" {len(toolchain)} toolchain, {len(generations)} kernel generations)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
