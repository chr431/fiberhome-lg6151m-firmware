#!/usr/bin/env python3
"""Verify a downloaded release: the manifest signature and every named file.

The signed root is manifest.json; manifest.json.sig is an SSH signature made
with the release key (ADR-0058). This tool checks the signature, validates the
whole manifest surface (artifacts[] and deploy_artifacts[]), checks SHA256SUMS
against manifest_sha256 and the artifact rows, checks sbom_sha256 against the
signed sbom.spdx.json artifact, and hashes every named local file by basename.
It uses ssh-keygen and Python's hashlib only - no network, no package.

Exit codes: 0 verified, 1 signature failure, 2 missing file or bad manifest
(schema, required fields, unsafe/duplicate paths, inconsistent claims),
3 artifact content or digest mismatch (including SHA256SUMS and SBOM digests).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from _release_contract import (  # noqa: E402
    ALLOWED_DEPLOY_KINDS,
    LEGACY_SCHEMAS,
    REQUIRED_DEPLOY_KINDS,
    STRICT_SCHEMAS,
    manifest_policy,
    safe_basename,
    safe_relative_path,
    valid_bytes,
    valid_sha256,
    verification_record_problem,
)

DEFAULT_SIGNERS = ROOT / "docs" / "reference" / "release_allowed_signers"
PRINCIPAL = "release@v5"
NAMESPACE = "v5-release"
V6_PRINCIPAL = "release@lg6151m"
V6_NAMESPACE = "lg6151m-release"
SHA256SUMS_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def verify_signature(manifest: Path, signature: Path, signers: Path,
                     principal: str = PRINCIPAL, namespace: str = NAMESPACE) -> tuple[bool, str]:
    """Verify the detached SSH signature over the exact manifest bytes."""
    cmd = ["ssh-keygen", "-Y", "verify", "-f", str(signers), "-I", principal,
           "-n", namespace, "-s", str(signature)]
    try:
        with manifest.open("rb") as fh:
            res = subprocess.run(cmd, stdin=fh, capture_output=True, text=True)
    except OSError as exc:
        return False, f"ssh-keygen: {exc}"
    detail = (res.stdout or res.stderr).strip()
    return res.returncode == 0, detail


def artifact_rows(manifest: dict) -> list[dict]:
    """The deploy rows, without falling back to (or substituting for) artifacts."""
    rows = manifest.get("deploy_artifacts") if isinstance(manifest, dict) else None
    return rows if isinstance(rows, list) else []


def _top_level_problems(manifest: dict, policy: str) -> list[str]:
    problems: list[str] = []
    if not isinstance(manifest, dict):
        return ["manifest is not a JSON object"]
    required_strings = ("schema", "version", "tag", "commit", "created_at", "kind",
                        "floor", "notes", "signature")
    for key in required_strings:
        if not isinstance(manifest.get(key), str) or not manifest.get(key).strip():
            problems.append(f"manifest {key}: required non-empty string")
        elif key == "tag" and manifest.get(key) != "v" + str(manifest.get("version")):
            problems.append("manifest tag is not v<version>")
    if not isinstance(manifest.get("flashable"), bool):
        problems.append("manifest flashable: required boolean")
    for key in ("manifest_sha256", "sbom_sha256"):
        value = manifest.get(key)
        if not valid_sha256(value):
            problems.append(f"manifest {key}: required lowercase sha256")
    if not isinstance(manifest.get("locks"), dict):
        problems.append("manifest locks: required object")
    else:
        for name, value in manifest["locks"].items():
            if not isinstance(name, str) or not valid_sha256(value):
                problems.append(f"manifest locks.{name}: sha256 required")
    if "release_key" not in manifest or not isinstance(manifest.get("release_key"), (dict, type(None))):
        problems.append("manifest release_key: required object or null")
    if not isinstance(manifest.get("artifacts"), list):
        problems.append("manifest artifacts: required array")
    if not isinstance(manifest.get("deploy_artifacts"), list):
        problems.append("manifest deploy_artifacts: required array")
    return problems


def validate_structure(manifest: dict, policy: str,
                       generation: str | None = None) -> list[str]:
    """Validate types, required fields, safe paths and duplicate identities."""
    problems = _top_level_problems(manifest, policy)
    if problems and any("manifest is not" in item for item in problems):
        return problems
    if not isinstance(manifest.get("artifacts"), list) or not isinstance(manifest.get("deploy_artifacts"), list):
        return problems
    artifacts = manifest["artifacts"]
    deploys = manifest["deploy_artifacts"]
    if not artifacts:
        problems.append("manifest artifacts: must list at least one signed artifact")
    if not isinstance(manifest.get("flashable"), bool):
        return problems
    if policy == "strict" and generation is None:
        generation = STRICT_SCHEMAS.get(manifest.get("schema"))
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
        path, size, digest = row.get("path"), row.get("bytes"), row.get("sha256")
        if not isinstance(path, str) or not safe_relative_path(path):
            problems.append(f"{label}.path: missing or unsafe relative path")
            continue
        if not valid_bytes(size):
            problems.append(f"{label}.bytes: required non-negative integer")
        if not valid_sha256(digest):
            problems.append(f"{label}.sha256: required lowercase sha256")
        note_identity(path, Path(path).name)

    for index, row in enumerate(deploys):
        label = f"deploy_artifacts[{index}]"
        if not isinstance(row, dict):
            problems.append(f"{label}: must be an object")
            continue
        path, size, digest = row.get("path"), row.get("bytes"), row.get("sha256")
        if not isinstance(path, str) or not safe_basename(path):
            problems.append(f"{label}.path: required safe basename (no traversal)")
            continue
        path_ok = isinstance(path, str) and safe_basename(path)
        if not valid_bytes(size):
            if not (policy == "legacy" and size is None):
                problems.append(f"{label}.bytes: required non-negative integer")
        if not valid_sha256(digest):
            problems.append(f"{label}.sha256: required lowercase sha256")
        if policy == "strict":
            if row.get("kind") not in ALLOWED_DEPLOY_KINDS:
                problems.append(f"{label}.kind: missing or unknown deploy kind")
            for key in ("target", "source"):
                if not isinstance(row.get(key), str) or not row.get(key).strip():
                    problems.append(f"{label}.{key}: required non-empty string")
            if row.get("version") != manifest.get("version"):
                problems.append(f"{label}.version: does not match manifest version")
            if row.get("redistributable") != "yes":
                problems.append(f"{label}.redistributable: strict manifests require the controlled value 'yes'")
            evidence_problem = verification_record_problem(row)
            if evidence_problem:
                problems.append(f"{label}: {evidence_problem}")
        else:
            if "verified" in row and type(row.get("verified")) is not bool:
                problems.append(f"{label}.verified: boolean required")
        if isinstance(path, str):
            note_identity(path, path)

    if policy == "strict":
        if not deploys:
            problems.append(
                "manifest deploy_artifacts: non-empty deploy_artifacts set is required for a strict manifest")
        if manifest.get("flashable") is True:
            if not deploys:
                problems.append("manifest flashable=true requires a non-empty deploy_artifacts set")
            for index, row in enumerate(deploys):
                if isinstance(row, dict) and row.get("verified") is not True:
                    problems.append(f"deploy_artifacts[{index}]: flashable=true requires every deploy row verified")
            present = {row.get("kind") for row in deploys if isinstance(row, dict)}
            expected = REQUIRED_DEPLOY_KINDS.get(generation or "", ())
            for kind in expected:
                if kind not in present:
                    problems.append(f"manifest flashable=true is missing deploy kind {kind!r}")
        artifacts_with_sbom = [row for row in artifacts
                               if isinstance(row, dict) and isinstance(row.get("path"), str)
                               and Path(row["path"]).name == "sbom.spdx.json"]
        if len(artifacts_with_sbom) != 1:
            problems.append("manifest artifacts: exactly one sbom.spdx.json artifact is required")
    return problems


def _parse_sums(text: str) -> tuple[dict[str, str], list[str]]:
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
    if not text.endswith("\n"):
        problems.append("SHA256SUMS: missing final newline")
    return rows, problems


def _verify_content(manifest: dict, base: Path, policy: str) -> tuple[int, list[str]]:
    problems: list[str] = []
    checked = 0
    sums_path = base / "SHA256SUMS"
    artifacts = manifest.get("artifacts", [])
    deploys = manifest.get("deploy_artifacts", [])
    if sums_path.is_file():
        sums_bytes = sums_path.read_bytes()
        actual_sums = hashlib.sha256(sums_bytes).hexdigest()
        if manifest.get("manifest_sha256") != actual_sums:
            problems.append(
                f"SHA256SUMS: manifest_sha256 {manifest.get('manifest_sha256')} != actual {actual_sums}")
        sums_rows, parse_problems = _parse_sums(sums_bytes.decode("utf-8", "replace"))
        problems.extend(parse_problems)
        expected = {row.get("path"): row.get("sha256") for row in artifacts if isinstance(row, dict)}
        for path in sorted(set(expected) - set(sums_rows)):
            problems.append(f"SHA256SUMS: missing artifact row {path}")
        for path in sorted(set(sums_rows) - set(expected)):
            problems.append(f"SHA256SUMS: extra row not in artifacts: {path}")
        for path in sorted(set(expected) & set(sums_rows)):
            if expected[path] != sums_rows[path]:
                problems.append(f"SHA256SUMS: row digest differs for {path}")
    else:
        problems.append("SHA256SUMS: missing")

    for row in artifacts:
        if not isinstance(row, dict):
            continue
        raw_path = str(row.get("path", ""))
        name = Path(raw_path).name
        if not name or not isinstance(row.get("sha256"), str):
            continue
        path = base / name
        if not path.is_file():
            problems.append(f"{name}: missing")
            continue
        actual = sha256_file(path)
        actual_size = path.stat().st_size
        if actual != row.get("sha256"):
            problems.append(f"{name}: sha256 {actual} != {row.get('sha256')}")
            continue
        if valid_bytes(row.get("bytes")) and actual_size != row.get("bytes"):
            problems.append(f"{name}: size {actual_size} != {row.get('bytes')}")
            continue
        checked += 1

    for row in deploys:
        if not isinstance(row, dict):
            continue
        name = row.get("path")
        if not isinstance(name, str):
            continue
        path = base / name
        if not path.is_file():
            problems.append(f"{name}: missing")
            continue
        actual = sha256_file(path)
        actual_size = path.stat().st_size
        if actual != row.get("sha256"):
            problems.append(f"{name}: sha256 {actual} != {row.get('sha256')}")
            continue
        if valid_bytes(row.get("bytes")) and actual_size != row.get("bytes"):
            problems.append(f"{name}: size {actual_size} != {row.get('bytes')}")
            continue
        checked += 1

    sbom_name = "sbom.spdx.json"
    sbom_rows = [row for row in artifacts if isinstance(row, dict)
                 and Path(str(row.get("path", ""))).name == sbom_name]
    if len(sbom_rows) == 1 and manifest.get("sbom_sha256") is not None:
        if sbom_rows[0].get("sha256") != manifest.get("sbom_sha256"):
            problems.append("sbom_sha256 does not match the signed artifacts sbom.spdx.json row")
        sbom_path = base / sbom_name
        if sbom_path.is_file():
            actual_sbom = sha256_file(sbom_path)
            if manifest.get("sbom_sha256") != actual_sbom:
                problems.append(f"sbom_sha256 {manifest.get('sbom_sha256')} != actual {actual_sbom}")
    return checked, problems


def verify_artifacts(manifest: dict, base: Path) -> tuple[int, list[str]]:
    """Validate the whole manifest surface against the local download base.

    Kept as the small programmatic entry point used by tests; it derives the
    schema policy the same measured way as main().  A legacy schema is only
    accepted for the exact recorded manifest bytes in base/manifest.json.
    """
    schema = manifest.get("schema") if isinstance(manifest, dict) else None
    if schema in STRICT_SCHEMAS:
        policy, generation = "strict", STRICT_SCHEMAS[schema]
    elif schema in LEGACY_SCHEMAS:
        manifest_path = base / "manifest.json"
        if not manifest_path.is_file():
            return 0, ["legacy manifest has no base/manifest.json for its compatibility check"]
        raw = manifest_path.read_bytes()
        result = manifest_policy(manifest, raw)
        if result is None:
            return 0, ["unsupported legacy manifest (not the recorded frozen manifest)"]
        policy, generation = result
    else:
        return 0, [f"unsupported manifest schema {schema!r}"]
    structural = validate_structure(manifest, policy, generation)
    if structural:
        return 0, structural
    checked, problems = _verify_content(manifest, base, policy)
    return checked, problems


def default_signers() -> Path:
    """The repository's pinned signer list; never a file beside the download."""
    return DEFAULT_SIGNERS


def verify_rebuild(manifest: dict, base: Path, local_rootfs: Path | None,
                   local_boot_unsigned: Path | None) -> list[str]:
    """Verify published artifacts match locally rebuilt unsigned images (ADR-0059)."""
    problems: list[str] = []
    rows = [row for row in artifact_rows(manifest) if isinstance(row, dict)]
    if local_rootfs is not None:
        if not local_rootfs.is_file():
            problems.append(f"local rootfs not found: {local_rootfs}")
        else:
            local_sha = sha256_file(local_rootfs)
            matches = [r for r in rows if Path(str(r.get("path", ""))).name.endswith(".squashfs")]
            if not matches:
                problems.append("manifest lists no .squashfs artifact to compare")
            else:
                for r in matches:
                    if r.get("sha256") != local_sha:
                        problems.append(
                            f"rebuild rootfs mismatch: published {r.get('sha256')} != local {local_sha}"
                        )
    if local_boot_unsigned is not None:
        if not local_boot_unsigned.is_file():
            problems.append(f"local unsigned boot image not found: {local_boot_unsigned}")
        else:
            local_boot_sha = sha256_file(local_boot_unsigned)
            rec_sha = manifest.get("boot_unsigned_sha256")
            if rec_sha and rec_sha != local_boot_sha:
                problems.append(
                    f"rebuild boot-unsigned mismatch: manifest {rec_sha} != local {local_boot_sha}"
                )
            boot_rows = [
                r for r in rows
                if Path(str(r.get("path", ""))).name.startswith("boot")
                and Path(str(r.get("path", ""))).name.endswith(".img")
            ]
            if not boot_rows:
                problems.append("manifest lists no boot .img artifact to compare")
            else:
                sys.path.insert(0, str(ROOT / "tools" / "build"))
                import mtk_sign  # noqa: E402
                unsigned_bytes = local_boot_unsigned.read_bytes()
                for r in boot_rows:
                    signed_path = base / Path(str(r.get("path", ""))).name
                    if not signed_path.is_file():
                        problems.append(f"{signed_path.name}: missing")
                        continue
                    signed_bytes = signed_path.read_bytes()
                    try:
                        mtk_sign.verify(signed_bytes, unsigned_bytes)
                    except mtk_sign.SignError as exc:
                        problems.append(f"{signed_path.name}: MTK unsigned payload mismatch ({exc})")
    return problems


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", required=True, help="directory holding the downloaded release")
    ap.add_argument("--manifest", default="manifest.json")
    ap.add_argument("--signature", default="manifest.json.sig")
    ap.add_argument("--allowed-signers", default=None,
                    help="explicit trust anchor override (default: repository release_allowed_signers; "
                         "a signers file in the download directory is never trusted automatically)")
    ap.add_argument("--principal", default=None)
    ap.add_argument("--namespace", default=None)
    ap.add_argument("--verify-rebuild", action="store_true",
                    help="compare published images against local from-zero build outputs")
    ap.add_argument("--local-rootfs", type=Path, default=None,
                    help="locally built rootfs-*.squashfs to compare")
    ap.add_argument("--local-boot-unsigned", type=Path, default=None,
                    help="locally built boot-*-unsigned.img to compare against signed boot.img")
    args = ap.parse_args(argv)

    base = Path(args.dir)
    manifest_path = base / args.manifest
    signature_path = base / args.signature
    if not manifest_path.is_file():
        print(f"verify_release: missing {manifest_path}", file=sys.stderr)
        return 2
    if not signature_path.is_file():
        print(f"verify_release: missing {signature_path}", file=sys.stderr)
        return 2
    signers = Path(args.allowed_signers) if args.allowed_signers else default_signers()
    if not signers.is_file():
        print(f"verify_release: missing signers file {signers}", file=sys.stderr)
        return 2

    raw_manifest = manifest_path.read_bytes()
    try:
        manifest = json.loads(raw_manifest.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as exc:
        print(f"verify_release: manifest is not JSON: {exc}", file=sys.stderr)
        return 2
    if not isinstance(manifest, dict):
        print("verify_release: manifest must be a JSON object", file=sys.stderr)
        return 2
    policy_result = manifest_policy(manifest, raw_manifest)
    if policy_result is None:
        schema = manifest.get("schema")
        print(f"verify_release: unsupported manifest schema {schema!r}; legacy schemas are accepted "
              "only for the recorded frozen manifest bytes", file=sys.stderr)
        return 2
    policy, generation = policy_result
    principal = args.principal or (V6_PRINCIPAL if generation == "v6" else PRINCIPAL)
    namespace = args.namespace or (V6_NAMESPACE if generation == "v6" else NAMESPACE)

    ok, detail = verify_signature(manifest_path, signature_path, signers, principal, namespace)
    if not ok:
        print(f"verify_release: signature FAILED: {detail}", file=sys.stderr)
        return 1
    print(f"verify_release: signature OK ({principal}, {detail})")

    structural = validate_structure(manifest, policy, generation)
    if structural:
        for problem in structural:
            print(f"verify_release: {problem}", file=sys.stderr)
        return 2
    checked, problems = _verify_content(manifest, base, policy)
    if problems:
        for problem in problems:
            print(f"verify_release: {problem}", file=sys.stderr)
        return 3
    if args.verify_rebuild:
        rebuild_problems = verify_rebuild(manifest, base, args.local_rootfs, args.local_boot_unsigned)
        if rebuild_problems:
            for problem in rebuild_problems:
                print(f"verify_release: {problem}", file=sys.stderr)
            return 3
    mode = "" if policy == "strict" else " [recorded legacy manifest; claims not upgraded]"
    print(f"verify_release: manifest {manifest.get('version', '?')} from {manifest.get('commit', '?')}; "
          f"{len(manifest.get('artifacts', []))} artifact(s) and "
          f"{len(manifest.get('deploy_artifacts', []))} deploy artifact(s) OK{mode}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
