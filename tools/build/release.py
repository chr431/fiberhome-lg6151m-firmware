#!/usr/bin/env python3
"""Prepare a reproducible V5 release directory from a clean tagged commit.

The tool is host-only. It writes only text manifests under releases/<version>/
and out/sbom.spdx.json; firmware images remain outside git. --tag creates an
SSH-signed annotated tag with the manifest digest in the message.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import csv
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "check"))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from _common import ROOT
from _release_contract import (
    ALLOWED_DEPLOY_KINDS,
    REQUIRED_DEPLOY_KINDS,
    STRICT_SCHEMA_FIVE,
    V6_STRICT_SCHEMA,
    VERIFICATION_COMMAND,
    VERIFICATION_METHOD,
    VERIFICATION_REGISTRY,
    load_versions,
    registry_row_bytes,
    rows_for_version,
    row_basename,
    valid_sha256,
    safe_basename,
)


class ReleaseRefused(Exception):
    """A release invariant failed; main prints the reason and returns 2."""


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def git(*args: str) -> str:
    return subprocess.check_output(["git", "-C", str(ROOT), *args], text=True).strip()


def git_blob_bytes(rel: str) -> bytes | None:
    """Read the exact bytes stored in HEAD for a tracked file (LF-normalized)."""
    res = subprocess.run(
        ["git", "-C", str(ROOT), "cat-file", "-p", f"HEAD:{rel}"],
        capture_output=True,
    )
    return res.stdout if res.returncode == 0 else None


def _control_table_rows(path: Path) -> list[dict]:
    """Rows of a controlled TSV that carries sha256 and redistributable."""
    lines = [line for line in path.read_text(encoding="utf-8").splitlines()
             if line.strip() and not line.startswith("#")]
    if not lines:
        raise ReleaseRefused(f"{path.name}: no header row")
    header = [cell.strip() for cell in lines[0].split("\t")]
    if "sha256" not in header or "redistributable" not in header:
        raise ReleaseRefused(f"{path.name}: missing sha256/redistributable columns")
    rows = []
    for line in lines[1:]:
        cells = line.split("\t")
        if len(cells) > len(header):
            raise ReleaseRefused(f"{path.name}: a row has more cells than the header")
        cells += [""] * (len(header) - len(cells))
        rows.append({name: cell.strip() for name, cell in zip(header, cells, strict=True)})
    return rows


def _redistributable(row: dict, image_sha: str, image_bytes: int | None) -> str:
    """Derive yes/no/unknown from the registry and the controlled tables.

    The registry row is the release's controlled declaration; firmware.lock and
    an inventory, when present, are joins by digest that can veto it.  No
    absence of a row and no existence of a file is ever read as 'yes'.
    """
    value = (row.get("redistributable") or "").strip().lower()
    if value == "no":
        raise ReleaseRefused(
            f"{row_basename(row)} is marked redistributable=no in VERSIONS.tsv; it cannot be released")
    if value not in ("", "yes", "unknown"):
        raise ReleaseRefused(f"{row_basename(row)}: invalid VERSIONS.tsv redistributable value {value!r}")
    statuses: list[tuple[str, str]] = []
    for rel in ("firmware.lock", "packages/p4-firmware-inventory.tsv"):
        table_path = ROOT / rel
        if not table_path.is_file():
            continue
        for table_row in _control_table_rows(table_path):
            if (table_row.get("sha256") or "").lower() != image_sha:
                continue
            raw_bytes = (table_row.get("bytes") or "").strip()
            if raw_bytes:
                try:
                    table_bytes = int(raw_bytes)
                except ValueError as exc:
                    raise ReleaseRefused(f"{rel}: invalid bytes for {table_row.get('name', '?')}") from exc
                if image_bytes is not None and table_bytes != image_bytes:
                    continue
            statuses.append((rel, (table_row.get("redistributable") or "").strip().lower()))
    for source, status in statuses:
        if status == "no":
            raise ReleaseRefused(
                f"{row_basename(row)} matches a redistributable=no row in {source}; it cannot be released")
    if value == "yes":
        return "yes"
    if value == "unknown":
        return "unknown"
    if statuses and all(status == "yes" for _source, status in statuses):
        return "yes"
    return "unknown"


def _registry_rows_for_release(version: str) -> list[dict]:
    try:
        ledger = load_versions(ROOT / "VERSIONS.tsv")
    except (OSError, ValueError) as exc:
        raise ReleaseRefused(f"cannot read VERSIONS.tsv: {exc}") from exc
    rows = rows_for_version(ledger, version)
    seen_basenames: set[str] = set()
    seen_paths: set[str] = set()
    for row in rows:
        rel = row.get("path", "")
        base = row_basename(row)
        where = base or "<empty path>"
        if not rel or not row.get("kind") or not row.get("target") or not row.get("source"):
            raise ReleaseRefused(f"VERSIONS.tsv row for {where} is incomplete")
        if row.get("kind") not in ALLOWED_DEPLOY_KINDS:
            raise ReleaseRefused(f"VERSIONS.tsv row for {where} has unknown kind {row.get('kind')!r}")
        if not valid_sha256(row.get("sha256", "")):
            raise ReleaseRefused(f"VERSIONS.tsv row for {where} has an invalid sha256")
        if not safe_basename(base):
            raise ReleaseRefused(f"VERSIONS.tsv row for {where} has an unsafe basename")
        if base in seen_basenames:
            raise ReleaseRefused(f"VERSIONS.tsv has duplicate basename {base!r} for version {version}")
        if rel in seen_paths:
            raise ReleaseRefused(f"VERSIONS.tsv has duplicate path {rel!r} for version {version}")
        seen_basenames.add(base)
        seen_paths.add(rel)
        try:
            recorded_bytes = registry_row_bytes(row)
        except ValueError as exc:
            raise ReleaseRefused(str(exc)) from exc
        if recorded_bytes is None:
            raise ReleaseRefused(f"{base}: VERSIONS.tsv bytes is required for a strict release")
        controlled = (row.get("redistributable") or "").strip().lower()
        if controlled != "yes":
            raise ReleaseRefused(
                f"{base}: VERSIONS.tsv redistributable is {controlled or 'missing'!r}; "
                "a strict release requires the reviewed value 'yes'")
    return rows


def _validate_audit_rootfs(audit_doc: dict | None, row: dict, digest: str, size: int) -> None:
    """Use the V6 audit's rootfs identity when the audit actually records one."""
    if audit_doc is None or row.get("kind") != "rootfs":
        return
    try:
        image = audit_doc["sections"]["list"]["rootfs"]["image"]
    except (KeyError, TypeError):
        return
    if not isinstance(image, dict):
        return
    expected_sha = image.get("sha256")
    expected_bytes = image.get("bytes")
    if expected_sha is not None and expected_sha != digest:
        raise ReleaseRefused(f"rootfs sha256 does not match the supplied V6 audit ({expected_sha})")
    if expected_bytes is not None and expected_bytes != size:
        raise ReleaseRefused(f"rootfs bytes {size} do not match the supplied V6 audit ({expected_bytes})")


RELEASE_NAMESPACE = "v5-release"
RELEASE_PRINCIPAL = "release@v5"
DEFAULT_RELEASE_KEY = "_local/keys/release_ed25519.pub"
V6_RELEASE_NAMESPACE = "lg6151m-release"
V6_RELEASE_PRINCIPAL = "release@lg6151m"
V6_DEFAULT_RELEASE_KEY = "_local/keys/lg6151m_release_ed25519.pub"
DEFAULT_ALLOWED_SIGNERS = "docs/reference/release_allowed_signers"


def run_keygen(args, **kwargs):
    return subprocess.run(["ssh-keygen", *args], capture_output=True, text=True, **kwargs)


def key_fingerprint(pub: Path) -> str:
    res = run_keygen(["-lf", str(pub)])
    if res.returncode != 0:
        raise RuntimeError((res.stderr or res.stdout).strip())
    fields = res.stdout.split()
    if len(fields) < 2:
        raise RuntimeError("ssh-keygen -lf printed no fingerprint")
    return fields[1]


def sign_manifest(manifest: Path, key: Path, signers: Path,
                  principal: str = RELEASE_PRINCIPAL,
                  namespace: str = RELEASE_NAMESPACE) -> Path:
    """Sign the exact manifest bytes, then verify before returning."""
    signature = manifest.with_name(manifest.name + ".sig")
    if signature.exists():
        signature.unlink()
    res = run_keygen(["-Y", "sign", "-f", str(key), "-n", namespace, str(manifest)])
    if res.returncode != 0:
        raise RuntimeError((res.stderr or res.stdout).strip())
    verify_manifest(manifest, signature, signers, principal=principal, namespace=namespace)
    return signature


def verify_manifest(manifest: Path, signature: Path, signers: Path,
                    principal: str = RELEASE_PRINCIPAL,
                    namespace: str = RELEASE_NAMESPACE) -> None:
    with manifest.open("rb") as fh:
        res = run_keygen(["-Y", "verify", "-f", str(signers), "-I", principal,
                          "-n", namespace, "-s", str(signature)], stdin=fh)
    if res.returncode != 0:
        raise RuntimeError((res.stderr or res.stdout).strip())


def lock_digests() -> dict[str, str]:
    return {name: sha256(ROOT / name)
            for name in ("sources.lock", "firmware.lock", "toolchain.lock",
                         "openwrt/feeds.lock", "openwrt/target/overlay.tsv",
                         "openwrt/kernel/series.map")
            if (ROOT / name).is_file()}


def v6_identity(audit_path: Path | None) -> dict[str, str]:
    """Collect V6 base-tree pin, feeds lock digest, and kernel identity from audit."""
    ident: dict[str, str] = {}
    sources_path = ROOT / "sources.lock"
    if sources_path.is_file():
        with sources_path.open(encoding="utf-8", newline="") as fh:
            for row in csv.DictReader(fh, delimiter="\t"):
                if row.get("name") == "openwrt-upstream":
                    ident["base_tree_pin"] = (row.get("ref") or "").strip()
                    break
    feeds_lock = ROOT / "openwrt" / "feeds.lock"
    if feeds_lock.is_file():
        ident["feeds_lock_sha256"] = sha256(feeds_lock)
    if audit_path is not None and audit_path.is_file():
        audit_doc = json.loads(audit_path.read_text(encoding="utf-8"))
        sections = audit_doc.get("sections", {})
        kc_sec = sections.get("kernel-config", {})
        if kc_sec.get("digest"):
            ident["kernel_config_sha256"] = str(kc_sec["digest"])
        k_list = sections.get("list", {}).get("kernel", {})
        if isinstance(k_list, dict):
            if k_list.get("release"):
                ident["kernel_release"] = str(k_list["release"])
            if k_list.get("dtb_sha256"):
                ident["dtb_sha256"] = str(k_list["dtb_sha256"])
    return ident


def sign_tag(tag, kind, manifest_hash, key):
    """The charter's tag: annotated, SSH-signed, carrying the manifest
    sha256. One shape, used by both --tag (fresh manifest) and --tag-only
    (existing manifest) - the `if False` this replaces had let the path
    rot while --tag-only kept a private copy (audit W14)."""
    subprocess.check_call([
        "git", "-C", str(ROOT), "-c", "gpg.format=ssh", "-c", f"user.signingkey={key}",
        "tag", "-s", tag, "-m", f"{tag}: {kind}; manifest sha256 {manifest_hash}",
    ])
    print(f"release: created SSH-signed annotated tag {tag}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--version", required=True)
    ap.add_argument("--kind", default="p2-p5-skeleton")
    ap.add_argument("--notes", default="")
    ap.add_argument("--commit", default=None, help="source commit used for the image build")
    ap.add_argument("--device-image", default=None, help="verify this deploy artifact against VERSIONS.tsv")
    ap.add_argument("--sbom", action="store_true", help="write SBOM into the release directory (required by strict manifests)")
    ap.add_argument("--tag-only", action="store_true", help="create a signed tag from an existing clean manifest")
    ap.add_argument("--tag", action="store_true", help="create an SSH-signed annotated tag")
    ap.add_argument("--generation", choices=("v5", "v6"), default=None,
                    help="release schema & identity (auto-detected from --version major)")
    ap.add_argument("--signing-key", default=None,
                    help="release key public half; the private key must sit beside it without .pub")
    ap.add_argument("--allowed-signers", default=DEFAULT_ALLOWED_SIGNERS,
                    help="tracked release_allowed_signers file")
    ap.add_argument("--no-sign", action="store_true",
                    help="write an unsigned manifest (tests/pre-beta only; the release gate refuses it for beta+)")
    ap.add_argument("--flashable", action="store_true",
                    help="claim a complete flashable release: every registered deploy row must be verified")
    ap.add_argument("--boot", default=None, help="signed boot image for full-image release")
    ap.add_argument("--boot-unsigned", default=None,
                    help="unsigned boot image whose sha256 is recorded for rebuild verification")
    ap.add_argument("--rootfs", default=None, help="rootfs squashfs image for full-image release")
    ap.add_argument("--bundle", default=None, help="signed .v5u update bundle for full-image release")
    ap.add_argument("--sysupgrade", default=None, help="signed V6 lg6151m-v6-sysupgrade.tar")
    ap.add_argument("--audit", default=None, help="V6 v6-image-audit.json provenance document")
    args = ap.parse_args()
    generation = args.generation or ("v6" if args.version.startswith("6.") else "v5")
    rel_namespace = V6_RELEASE_NAMESPACE if generation == "v6" else RELEASE_NAMESPACE
    rel_principal = V6_RELEASE_PRINCIPAL if generation == "v6" else RELEASE_PRINCIPAL
    default_key = V6_DEFAULT_RELEASE_KEY if generation == "v6" else DEFAULT_RELEASE_KEY
    sign = not args.no_sign
    signing_key = Path(args.signing_key or default_key)
    if not signing_key.is_absolute():
        signing_key = ROOT / signing_key
    allowed_signers = Path(args.allowed_signers)
    if not allowed_signers.is_absolute():
        allowed_signers = ROOT / allowed_signers
    fingerprint = ""
    if sign:
        if not signing_key.is_file():
            print(f"release: release key not found: {signing_key}", file=sys.stderr)
            return 2
        if not allowed_signers.is_file():
            print(f"release: allowed signers not found: {allowed_signers}", file=sys.stderr)
            return 2
        try:
            fingerprint = key_fingerprint(signing_key)
        except RuntimeError as exc:
            print(f"release: cannot fingerprint {signing_key}: {exc}", file=sys.stderr)
            return 2
    version = args.version
    tag = "v" + version
    if (ROOT / "VERSION").read_text(encoding="utf-8").strip() != version:
        print("release: VERSION does not match requested version", file=sys.stderr)
        return 2
    dirty = git("status", "--porcelain")
    if dirty:
        print("release: working tree is not clean", file=sys.stderr)
        return 2
    commit = args.commit or git("rev-parse", "HEAD")
    date = os.environ.get("SOURCE_DATE_EPOCH")
    created = (dt.datetime.fromtimestamp(int(date), dt.timezone.utc)
               if date else dt.datetime.now(dt.timezone.utc)).strftime("%Y-%m-%dT%H:%M:%SZ")
    out_dir = ROOT / "releases" / version
    if args.tag_only:
        manifest_path = out_dir / "manifest.json"
        if not manifest_path.is_file():
            print("release: tag-only requires an existing manifest", file=sys.stderr)
            return 2
        if dirty:
            print("release: working tree is not clean", file=sys.stderr)
            return 2
        if sign:
            signature = out_dir / "manifest.json.sig"
            if not signature.is_file():
                print("release: tag-only requires manifest.json.sig (run without --no-sign)",
                      file=sys.stderr)
                return 2
            try:
                verify_manifest(manifest_path, signature, allowed_signers,
                                principal=rel_principal, namespace=rel_namespace)
            except RuntimeError as exc:
                print(f"release: manifest signature does not verify: {exc}", file=sys.stderr)
                return 2
        manifest_hash = hashlib.sha256((out_dir / "SHA256SUMS").read_bytes()).hexdigest()
        sign_tag(tag, args.kind, manifest_hash, str(signing_key))
        return 0

    try:
        if not args.sbom:
            raise ReleaseRefused("strict manifests require --sbom (sbom_sha256 must name an artifact)")

        artifact_names = ["VERSION", "CHANGELOG.md", f"docs/releases/v{version}.md"]
        rows = []
        for rel in artifact_names:
            p = ROOT / rel
            if not p.is_file():
                raise ReleaseRefused(f"missing artifact {rel}")
            blob = git_blob_bytes(rel)
            if blob is not None:
                rows.append((rel, len(blob), hashlib.sha256(blob).hexdigest()))
            else:
                rows.append((rel, p.stat().st_size, sha256(p)))

        sbom = ROOT / "out" / "sbom.spdx.json"
        sbom_cmd = [sys.executable, str(ROOT / "tools/build/sbom.py"),
                    "--out", str(sbom), "--created", created]
        if generation == "v6" and args.audit:
            sbom_cmd += ["--v6-audit", args.audit]
        subprocess.check_call(sbom_cmd, cwd=str(ROOT))
        sbom_bytes = sbom.read_bytes()
        sbom_sha = hashlib.sha256(sbom_bytes).hexdigest()
        rows.append((f"releases/{version}/sbom.spdx.json", len(sbom_bytes), sbom_sha))

        audit_sha = None
        audit_file: Path | None = None
        audit_bytes: bytes | None = None
        audit_doc = None
        if args.audit:
            ap_path = Path(args.audit)
            if not ap_path.is_absolute():
                ap_path = ROOT / ap_path
            if not ap_path.is_file():
                raise ReleaseRefused(f"missing --audit: {ap_path}")
            audit_file = ap_path
            audit_bytes = ap_path.read_bytes()
            audit_sha = hashlib.sha256(audit_bytes).hexdigest()
            try:
                audit_doc = json.loads(audit_bytes.decode("utf-8"))
            except ValueError as exc:
                raise ReleaseRefused(f"--audit is not JSON: {exc}") from exc
            rows.append((f"releases/{version}/v6-image-audit.json", len(audit_bytes), audit_sha))

        boot_unsigned_sha = None
        boot_unsigned_bytes = None
        if args.boot_unsigned:
            up = Path(args.boot_unsigned)
            if not up.is_absolute():
                up = ROOT / up
            if not up.is_file():
                raise ReleaseRefused(f"missing --boot-unsigned: {up}")
            boot_unsigned_bytes = up.stat().st_size
            boot_unsigned_sha = sha256(up)

        registry_rows = _registry_rows_for_release(version)
        verified_info: dict[int, dict] = {}
        for flag_kind, file_arg in (("boot", args.boot), ("rootfs", args.rootfs),
                                    ("bundle", args.bundle), ("sysupgrade", args.sysupgrade),
                                    ("device-image", args.device_image)):
            if not file_arg:
                continue
            fp = Path(file_arg)
            if not fp.is_absolute():
                fp = ROOT / fp
            if not fp.is_file():
                raise ReleaseRefused(f"missing {flag_kind} image: {fp}")
            expected_kind = None if flag_kind == "device-image" else flag_kind
            matches = [(index, row) for index, row in enumerate(registry_rows)
                       if row_basename(row) == fp.name
                       and (expected_kind is None or row.get("kind") == expected_kind)]
            if len(matches) != 1:
                raise ReleaseRefused(
                    f"{flag_kind} image {fp.name!r} is not uniquely registered in VERSIONS.tsv "
                    f"for version {version} (kind, basename)")
            index, row = matches[0]
            actual_sha = sha256(fp)
            actual_bytes = fp.stat().st_size
            if actual_sha != row.get("sha256"):
                raise ReleaseRefused(f"{fp.name}: sha256 does not match VERSIONS.tsv")
            registered_bytes = registry_row_bytes(row)
            if registered_bytes is not None and actual_bytes != registered_bytes:
                raise ReleaseRefused(
                    f"{fp.name}: observed bytes {actual_bytes} != VERSIONS.tsv bytes {registered_bytes}")
            status = _redistributable(row, actual_sha, actual_bytes)
            if status != "yes":
                raise ReleaseRefused(
                    f"{fp.name}: redistributable is unknown/unverified; record a controlled value "
                    f"in VERSIONS.tsv before releasing")
            _validate_audit_rootfs(audit_doc, row, actual_sha, actual_bytes)
            previous = verified_info.get(index)
            if previous is not None and (previous["sha256"] != actual_sha
                                         or previous["bytes"] != actual_bytes):
                raise ReleaseRefused(f"{fp.name}: conflicting verification for one registry row")
            verified_info[index] = {"sha256": actual_sha, "bytes": actual_bytes}

        deploy_manifest_rows = []
        for index, row in enumerate(registry_rows):
            base = row_basename(row)
            if index in verified_info:
                info = verified_info[index]
                row_dict = {
                    "version": version,
                    "kind": row.get("kind"),
                    "target": row.get("target"),
                    "path": base,
                    "bytes": info["bytes"],
                    "sha256": row.get("sha256"),
                    "source": row.get("source"),
                    "redistributable": "yes",
                    "verified": True,
                    "observed_bytes": info["bytes"],
                    "verification": {
                        "method": VERIFICATION_METHOD,
                        "result": "match",
                        "registry": VERIFICATION_REGISTRY,
                        "command": VERIFICATION_COMMAND,
                        "sha256": info["sha256"],
                        "observed_bytes": info["bytes"],
                    },
                }
            else:
                known_bytes = registry_row_bytes(row)
                status = _redistributable(row, row.get("sha256", ""), known_bytes)
                if status != "yes" or known_bytes is None:
                    # Unknown redistribution or unknown size is never put into
                    # a strict manifest; an unverified row is only listed when
                    # its controlled metadata is already complete.
                    continue
                row_dict = {
                    "version": version,
                    "kind": row.get("kind"),
                    "target": row.get("target"),
                    "path": base,
                    "bytes": known_bytes,
                    "sha256": row.get("sha256"),
                    "source": row.get("source"),
                    "redistributable": "yes",
                    "verified": False,
                }
            if row.get("notes"):
                row_dict["notes"] = row.get("notes")
            deploy_manifest_rows.append(row_dict)

        if not deploy_manifest_rows:
            raise ReleaseRefused(
                "strict manifests require at least one deploy artifact with complete registry bytes "
                "and controlled redistributable=yes")

        if args.flashable:
            if not deploy_manifest_rows:
                raise ReleaseRefused("--flashable requires a non-empty deploy artifact set")
            if len(verified_info) != len(registry_rows):
                missing = [row_basename(row) for index, row in enumerate(registry_rows)
                           if index not in verified_info]
                raise ReleaseRefused(
                    "--flashable requires every VERSIONS.tsv row to be verified; "
                    "unverified: " + ", ".join(missing or ["<none>"]))
            present_kinds = {row.get("kind") for row in deploy_manifest_rows}
            missing_kinds = [kind for kind in REQUIRED_DEPLOY_KINDS[generation]
                             if kind not in present_kinds]
            if missing_kinds:
                raise ReleaseRefused(
                    f"--flashable is missing required deploy kind(s): {', '.join(missing_kinds)}")
            if any(row.get("verified") is not True for row in deploy_manifest_rows):
                raise ReleaseRefused("--flashable requires every deploy row verified=true")
    except ReleaseRefused as exc:
        print(f"release: {exc}", file=sys.stderr)
        return 2

    flashable = bool(args.flashable)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "sbom.spdx.json").write_bytes(sbom_bytes)
    if audit_bytes is not None and audit_file is not None:
        (out_dir / "v6-image-audit.json").write_bytes(audit_bytes)
    sums = "".join(f"{digest}  {rel}\n" for rel, _, digest in rows)
    (out_dir / "SHA256SUMS").write_text(sums, encoding="utf-8", newline="\n")
    manifest_hash = sha256(out_dir / "SHA256SUMS")
    manifest = {
        "schema": V6_STRICT_SCHEMA if generation == "v6" else STRICT_SCHEMA_FIVE,
        "version": version,
        "tag": tag,
        "commit": commit,
        "created_at": created,
        "kind": args.kind,
        "flashable": flashable,
        "signature": ("ssh-signed tag + manifest" if args.tag and sign else
                      "manifest signed; tag not created" if sign else
                      "unsigned tag" if args.tag else "unsigned; tag not created"),
        "release_key": ({"scheme": "ssh-ed25519", "principal": rel_principal,
                         "namespace": rel_namespace, "fingerprint": fingerprint}
                        if sign else None),
        "manifest_sha256": manifest_hash,
        "locks": lock_digests(),
        "sbom_sha256": sbom_sha,
        "floor": version,
        "artifacts": [{"path": rel, "bytes": size, "sha256": digest} for rel, size, digest in rows],
        "deploy_artifacts": deploy_manifest_rows,
        "notes": args.notes or "Repository release; firmware images and raw evidence remain outside git.",
    }
    if audit_sha is not None:
        manifest["image_audit_sha256"] = audit_sha
    if generation == "v6":
        manifest["v6_identity"] = v6_identity(audit_file)
    if boot_unsigned_sha is not None:
        manifest["boot_unsigned_sha256"] = boot_unsigned_sha
        manifest["boot_unsigned_bytes"] = boot_unsigned_bytes
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                                           encoding="utf-8", newline="\n")
    print(f"release: wrote {out_dir.relative_to(ROOT)} manifest sha256 {manifest_hash}")
    if sign:
        try:
            signature = sign_manifest(out_dir / "manifest.json", signing_key, allowed_signers,
                                      principal=rel_principal, namespace=rel_namespace)
        except RuntimeError as exc:
            print(f"release: manifest signature failed: {exc}", file=sys.stderr)
            return 2
        print(f"release: signed {signature.name} with {fingerprint}")
    if args.tag:
        sign_tag(tag, args.kind, manifest_hash, str(signing_key))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
