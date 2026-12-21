#!/usr/bin/env python3
"""Validate VERSION, CHANGELOG, registries, source pins and tracked binaries.

--release enforces clean tree, matching tag, and signed manifest checks for the
target generation (default v6); the default path validates version shape.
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

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from _common import BIN_EXT, ROOT, TrackedSetRefused, tracked_files_or_refuse

from _release_contract import (
    ALLOWED_DEPLOY_KINDS,
    REQUIRED_DEPLOY_KINDS,
    load_versions,
    load_versions_text,
    manifest_policy,
    registry_row_bytes,
    row_basename,
    rows_for_version,
    safe_basename,
    safe_relative_path,
    valid_bytes,
    valid_sha256,
    verification_record_problem,
)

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
PRE_CHARTER_TAGS: frozenset[str] = frozenset()
PRE_MANIFEST_RELEASES: frozenset[str] = frozenset()
MANIFEST_FILES = ("manifest.json", "SHA256SUMS", "sbom.spdx.json")

# ADR-0058: from beta on, the manifest carries a detached SSH signature by the
# release key. The alpha releases keep their recorded, unsigned manifests.
RELEASE_SIGNING_FROM = "5.0.0-beta.1"
MANIFEST_SIG = "manifest.json.sig"


from lglib.tsv import read_tsv_dicts  # noqa: E402


def read_tsv(path: Path, header: list[str]) -> list[dict[str, str]]:
    return read_tsv_dicts(path, header, skip_comments=False)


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


SHA256SUMS_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")


def _parse_sums_text(text: str):
    rows: dict[str, str] = {}
    problems: list[str] = []
    for number, line in enumerate(text.splitlines(), 1):
        match = SHA256SUMS_LINE.match(line)
        if not match:
            problems.append(f"SHA256SUMS:{number}: malformed row")
            continue
        digest, path = match.group(1), match.group(2)
        if not safe_relative_path(path):
            problems.append(f"SHA256SUMS:{number}: unsafe path")
            continue
        if path in rows:
            problems.append(f"SHA256SUMS:{number}: duplicate path {path}")
            continue
        rows[path] = digest
    if text and not text.endswith("\n"):
        problems.append("SHA256SUMS: missing final newline")
    return rows, problems


def _manifest_shape_problems(manifest: dict, policy: str) -> list[str]:
    problems: list[str] = []
    for key in ("schema", "version", "tag", "commit", "created_at", "kind",
                "floor", "notes", "signature"):
        val = manifest.get(key)
        if not isinstance(val, str) or not val.strip():
            problems.append(f"manifest {key}: required non-empty string")
        elif key == "tag" and manifest.get(key) != "v" + str(manifest.get("version")):
            problems.append("manifest tag is not v<version>")
    if not isinstance(manifest.get("flashable"), bool):
        problems.append("manifest flashable: required boolean")
    for key in ("manifest_sha256", "sbom_sha256"):
        if not valid_sha256(manifest.get(key)):
            problems.append(f"manifest {key}: required lowercase sha256")
    if not isinstance(manifest.get("locks"), dict):
        problems.append("manifest locks: required object")
    else:
        for name, value in manifest["locks"].items():
            if not isinstance(name, str) or not valid_sha256(value):
                problems.append(f"manifest locks.{name}: sha256 required")
    if "release_key" not in manifest or not isinstance(manifest.get("release_key"), (dict, type(None))):
        problems.append("manifest release_key: required object or null")
    artifacts = manifest.get("artifacts")
    deploys = manifest.get("deploy_artifacts")
    if not isinstance(artifacts, list):
        problems.append("manifest artifacts: required array")
    if not isinstance(deploys, list):
        problems.append("manifest deploy_artifacts: required array")
    if not isinstance(artifacts, list) or not isinstance(deploys, list):
        return problems
    if not artifacts:
        problems.append("manifest artifacts: must list at least one signed artifact")
    seen_paths: set[str] = set()
    seen_basenames: set[str] = set()

    def note_identity(path, basename) -> None:
        if path in seen_paths:
            problems.append(f"duplicate manifest path: {path}")
        seen_paths.add(path)
        if basename in seen_basenames:
            problems.append(f"duplicate manifest basename: {basename}")
        seen_basenames.add(basename)

    for index, row in enumerate(artifacts):
        label = f"artifacts[{index}]"
        if not isinstance(row, dict):
            problems.append(f"{label}: must be an object")
            continue
        path = row.get("path")
        if not isinstance(path, str) or not safe_relative_path(path):
            problems.append(f"{label}.path: missing or unsafe relative path")
            continue
        if not valid_bytes(row.get("bytes")):
            problems.append(f"{label}.bytes: required non-negative integer")
        if not valid_sha256(row.get("sha256")):
            problems.append(f"{label}.sha256: required lowercase sha256")
        note_identity(path, Path(path).name)

    for index, row in enumerate(deploys):
        label = f"deploy_artifacts[{index}]"
        if not isinstance(row, dict):
            problems.append(f"{label}: must be an object")
            continue
        path = row.get("path")
        if not isinstance(path, str) or not safe_basename(path):
            problems.append(f"{label}.path: required safe basename (no traversal)")
            continue
        if not valid_bytes(row.get("bytes")):
            if not (policy == "legacy" and row.get("bytes") is None):
                problems.append(f"{label}.bytes: required non-negative integer")
        if not valid_sha256(row.get("sha256")):
            problems.append(f"{label}.sha256: required lowercase sha256")
        note_identity(path, path)
        if policy == "strict":
            if row.get("kind") not in ALLOWED_DEPLOY_KINDS:
                problems.append(f"{label}.kind: missing or unknown deploy kind")
            for key in ("target", "source"):
                val = row.get(key)
                if not isinstance(val, str) or not val.strip():
                    problems.append(f"{label}.{key}: required non-empty string")
            if row.get("version") != manifest.get("version"):
                problems.append(f"{label}.version: does not match manifest version")
            if row.get("redistributable") != "yes":
                problems.append(f"{label}.redistributable: strict manifests require the controlled value 'yes'")
            evidence_problem = verification_record_problem(row)
            if evidence_problem:
                problems.append(f"{label}: {evidence_problem}")
        elif "verified" in row and type(row.get("verified")) is not bool:
            problems.append(f"{label}.verified: boolean required")

    if policy == "strict":
        if not deploys:
            problems.append(
                "manifest deploy_artifacts: non-empty deploy_artifacts set is required for a strict manifest")
        artifacts_with_sbom = [row for row in artifacts
                               if isinstance(row, dict) and isinstance(row.get("path"), str)
                               and Path(row["path"]).name == "sbom.spdx.json"]
        if len(artifacts_with_sbom) != 1:
            problems.append("manifest artifacts: exactly one sbom.spdx.json artifact is required")
        elif artifacts_with_sbom[0].get("sha256") != manifest.get("sbom_sha256"):
            problems.append("manifest sbom_sha256 does not name the signed sbom.spdx.json artifact")
    return problems


def _controlled_veto_problem(ref, image_sha: str, root) -> str | None:
    for rel in ("firmware.lock", "packages/p4-firmware-inventory.tsv"):
        data = _git_bytes("cat-file", "-p", ref + ":" + rel, root=root)
        if data is None:
            continue
        lines = [line for line in data.decode("utf-8", "replace").splitlines()
                 if line.strip() and not line.startswith("#")]
        if not lines:
            return f"{rel}: controlled table has no header"
        header = [cell.strip() for cell in lines[0].split(chr(9))]
        if "sha256" not in header or "redistributable" not in header:
            return f"{rel}: controlled table lacks sha256/redistributable columns"
        for line in lines[1:]:
            cells = line.split(chr(9))
            cells += [""] * (len(header) - len(cells))
            row = dict(zip(header, [cell.strip() for cell in cells], strict=False))
            if (row.get("sha256") or "").lower() == image_sha and (row.get("redistributable") or "").lower() == "no":
                return f"deploy artifact {image_sha} matches redistributable=no in {rel}"
    return None


def _deploy_registry_problem(manifest: dict, policy: str, generation: str | None,
                             version: str, ref, root) -> str | None:
    raw = _git_bytes("cat-file", "-p", ref + ":VERSIONS.tsv", root=root)
    if raw is None:
        if policy == "legacy":
            return "tag does not carry VERSIONS.tsv for the deploy records"
        return "tag does not carry VERSIONS.tsv (the registry tree must match the manifest)"
    try:
        ledger = load_versions_text(raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        return f"tag VERSIONS.tsv: {exc}"
    registry = rows_for_version(ledger, version)
    by_base: dict[str, dict] = {}
    by_path: set[str] = set()
    for row in registry:
        rel = row.get("path", "")
        base = row_basename(row)
        if not rel or not row.get("kind") or not row.get("target") or not row.get("source"):
            return f"VERSIONS.tsv row for {base or '<empty>'} is incomplete"
        if row.get("kind") not in ALLOWED_DEPLOY_KINDS:
            return f"VERSIONS.tsv row for {base} has unknown kind {row.get('kind')!r}"
        if not valid_sha256(row.get("sha256")):
            return f"VERSIONS.tsv row for {base} has an invalid sha256"
        if not safe_basename(base):
            return f"VERSIONS.tsv row for {base} has an unsafe basename"
        if base in by_base or rel in by_path:
            return f"VERSIONS.tsv has duplicate deploy identity {base!r}"
        by_base[base] = row
        by_path.add(rel)
        try:
            registry_row_bytes(row)
        except ValueError as exc:
            return str(exc)
        if (row.get("redistributable") or "").strip().lower() == "no":
            return f"VERSIONS.tsv marks {base} redistributable=no"

    deploys = [row for row in manifest.get("deploy_artifacts", []) if isinstance(row, dict)]
    for row in deploys:
        dep_base = row.get("path")
        reg = by_base.get(dep_base) if isinstance(dep_base, str) else None
        if reg is None:
            return f"deploy artifact {dep_base!r} is not registered in VERSIONS.tsv for {version}"
        if row.get("kind") != reg.get("kind"):
            return f"deploy artifact {dep_base}: kind does not match VERSIONS.tsv"
        if row.get("sha256") != reg.get("sha256"):
            return f"deploy artifact {dep_base}: sha256 does not match VERSIONS.tsv"
        for key in ("source", "target", "version"):
            if row.get(key) != reg.get(key):
                return f"deploy artifact {dep_base}: {key} does not match VERSIONS.tsv"
        reg_bytes = registry_row_bytes(reg)
        if policy == "strict" and reg_bytes is None:
            return f"deploy artifact {dep_base}: VERSIONS.tsv bytes is required for a strict release"
        if reg_bytes is not None:
            if policy == "strict" and row.get("bytes") != reg_bytes:
                return f"deploy artifact {dep_base}: bytes does not match VERSIONS.tsv"
            if policy == "legacy" and row.get("bytes") is not None and row.get("bytes") != reg_bytes:
                return f"deploy artifact {dep_base}: bytes does not match VERSIONS.tsv"
        if policy == "strict":
            controlled = (reg.get("redistributable") or "").strip().lower()
            if controlled != "yes":
                return (f"deploy artifact {dep_base}: VERSIONS.tsv redistributable is "
                        f"{controlled or 'missing'!r}, not controlled 'yes'")
            veto = _controlled_veto_problem(ref, row.get("sha256", ""), root)
            if veto:
                return veto
            evidence_problem = verification_record_problem(row)
            if evidence_problem:
                return f"deploy artifact {dep_base}: {evidence_problem}"

    if policy == "strict":
        if not deploys:
            return "manifest deploy_artifacts: non-empty deploy_artifacts set is required for a strict manifest"
        if manifest.get("flashable") is True:
            if not deploys:
                return "manifest flashable=true requires a non-empty deploy_artifacts set"
            if not registry:
                return "manifest flashable=true has no VERSIONS.tsv rows for its version"
            deploy_names = {p for row in deploys if isinstance(p := row.get("path"), str)}
            registry_names = set(by_base)
            missing = sorted(registry_names - deploy_names)
            extra = sorted(deploy_names - registry_names)
            if missing:
                return "flashable manifest is missing registered deploy row(s): " + ", ".join(missing)
            if extra:
                return "flashable manifest lists unregistered deploy row(s): " + ", ".join(extra)
            for row in deploys:
                if row.get("verified") is not True:
                    return f"flashable manifest deploy row {row.get('path')} is not verified"
            present = {row.get("kind") for row in deploys}
            for kind in REQUIRED_DEPLOY_KINDS.get(generation or "", ()):
                if kind not in present:
                    return f"flashable manifest is missing deploy kind {kind!r}"
    return None


def manifest_problem(version, root=None):
    """Why a release fails the manifest half of charter 5.3, or None when it passes.

    Charter 5.3: a release is a tag whose tree carries releases/<version>/
    with a manifest, a checksum list and an SBOM that name one another, and a
    tag message that names the manifest's digest. Everything is read from the
    tag's own tree, so the gate judges what was released and not what the
    working copy holds today.  New strict schemas are judged against the
    tag's VERSIONS.tsv tree; the one recorded legacy manifest keeps its old
    claims without upgrading them, and all other old-schema manifests fail.
    """
    if version in PRE_CHARTER_TAGS or version in PRE_MANIFEST_RELEASES:
        return None
    ref = "v" + version
    folder = "releases/%s/" % version
    for name in MANIFEST_FILES:
        if _git_bytes("cat-file", "-p", ref + ":" + folder + name, root=root) is None:
            return "tag does not carry %s%s (charter 5.3)" % (folder, name)
    manifest_raw = _git_bytes("cat-file", "-p", ref + ":" + folder + "manifest.json",
                              root=root)
    if manifest_raw is None:
        return "tag does not carry %smanifest.json (charter 5.3)" % folder
    try:
        manifest = json.loads(manifest_raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError):
        return "%smanifest.json is not JSON" % folder
    if not isinstance(manifest, dict):
        return "%smanifest.json is not a JSON object" % folder
    if manifest.get("version") != version:
        return "%smanifest.json names version %r" % (folder, manifest.get("version"))
    decision = manifest_policy(manifest, manifest_raw)
    if decision is None:
        schema = manifest.get("schema")
        return ("%smanifest.json uses unsupported schema %r; legacy schemas are accepted only "
                "for the recorded frozen manifest bytes" % (folder, schema))
    policy, generation = decision
    shape = _manifest_shape_problems(manifest, policy)
    if shape:
        return "%smanifest.json: %s" % (folder, "; ".join(shape))
    sums = _git_bytes("cat-file", "-p", ref + ":" + folder + "SHA256SUMS", root=root)
    if sums is None:
        return "tag does not carry %sSHA256SUMS (charter 5.3)" % folder
    digest = hashlib.sha256(sums).hexdigest()
    if manifest.get("manifest_sha256") != digest:
        return "%smanifest.json does not name the digest of its SHA256SUMS" % folder

    artifacts = manifest.get("artifacts", [])
    expected = {row["path"]: row["sha256"] for row in artifacts if isinstance(row, dict)}
    for artifact in artifacts:
        if not isinstance(artifact, dict):
            continue
        path = artifact.get("path", "")
        data = _git_bytes("cat-file", "-p", ref + ":" + path, root=root)
        if data is None or hashlib.sha256(data).hexdigest() != artifact.get("sha256"):
            return "tag does not carry %s as the manifest hashes it" % path
        if len(data) != artifact.get("bytes"):
            return "tag does not carry %s with the manifest byte count" % path
    sums_rows, sums_problems = _parse_sums_text(sums.decode("utf-8", "replace"))
    if sums_problems:
        return "%sSHA256SUMS: %s" % (folder, "; ".join(sums_problems))
    if sums_rows != expected:
        return "%sSHA256SUMS rows do not match the manifest artifacts[] rows" % folder
    sbom_rows = [row for row in artifacts if isinstance(row, dict)
                 and Path(str(row.get("path", ""))).name == "sbom.spdx.json"]
    if len(sbom_rows) == 1 and manifest.get("sbom_sha256") != sbom_rows[0].get("sha256"):
        return "%smanifest.json sbom_sha256 does not match its signed sbom.spdx.json" % folder

    deploy_problem = _deploy_registry_problem(manifest, policy, generation, version, ref, root)
    if deploy_problem:
        return deploy_problem
    if digest not in tag_message(version, root):
        return "tag message does not name manifest sha256 %s" % digest
    signature_problem = manifest_signature_problem(version, root=root)
    if signature_problem:
        return signature_problem
    return None



def version_problem(version, release=False, generation="v6"):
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


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--release", action="store_true", help="also require a clean tree, matching tag, and a signed tag per release row")
    ap.add_argument("--generation", choices=("v5", "v6"), default="v6", help="target generation for --release")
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
        versions = load_versions(ROOT / "VERSIONS.tsv")
    except Exception as exc:
        errors.append(str(exc))
        versions = []
    for row in versions:
        if not row.get("path") or not row.get("version") or not row.get("kind"):
            errors.append(f"VERSIONS: incomplete row {row}")
        try:
            registry_row_bytes(row)
        except ValueError as exc:
            errors.append(str(exc))
        value = (row.get("redistributable") or "").strip().lower()
        if value and value not in ("yes", "no", "unknown"):
            errors.append(f"VERSIONS: {row_basename(row)} has invalid redistributable {value!r}")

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
          f" {len(toolchain)} toolchain)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
