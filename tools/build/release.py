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
from _common import ROOT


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
    ap.add_argument("--sbom", action="store_true", help="write SBOM into the release directory")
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
                    help="mark manifest as flashable full-image release (ADR-0059)")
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
    out_dir.mkdir(parents=True, exist_ok=True)
    artifacts = ["VERSION", "CHANGELOG.md", f"docs/releases/v{version}.md"]
    rows = []
    for rel in artifacts:
        p = ROOT / rel
        if not p.is_file():
            print(f"release: missing artifact {rel}", file=sys.stderr)
            return 2
        blob = git_blob_bytes(rel)
        if blob is not None:
            rows.append((rel, len(blob), hashlib.sha256(blob).hexdigest()))
        else:
            rows.append((rel, p.stat().st_size, sha256(p)))
    if args.sbom:
        sbom = ROOT / "out" / "sbom.spdx.json"
        sbom_cmd = [sys.executable, str(ROOT / "tools/build/sbom.py"),
                    "--out", str(sbom), "--created", created]
        if generation == "v6" and args.audit:
            sbom_cmd += ["--v6-audit", args.audit]
        subprocess.check_call(sbom_cmd, cwd=str(ROOT))
        target = out_dir / "sbom.spdx.json"
        target.write_bytes(sbom.read_bytes())
        rows.append((f"releases/{version}/sbom.spdx.json", target.stat().st_size, sha256(target)))
    deploy_rows = []
    with (ROOT / "VERSIONS.tsv").open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh, delimiter="\t"):
            if row.get("version") == version:
                deploy_rows.append(row)
    if args.device_image:
        image = Path(args.device_image)
        if not image.is_absolute():
            image = ROOT / image
        match = [r for r in deploy_rows if r.get("path") == args.device_image]
        if len(match) != 1:
            print("release: device image is not uniquely registered in VERSIONS.tsv", file=sys.stderr)
            return 2
        reg = match[0]
        # VERSIONS.tsv has no bytes column by charter; compare hash and report size.
        if sha256(image) != reg["sha256"]:
            print("release: device image sha256 does not match VERSIONS.tsv", file=sys.stderr)
            return 2
        # Keep every deploy artifact registered for this version, and mark the one
        # whose bytes were checked against the file on this host.  Dropping the
        # others hid the boot image from a release whose fix was kernel-side.
        deploy_rows = [
            {**row, **({"verified": True, "observed_bytes": image.stat().st_size}
                       if row.get("path") == args.device_image
                       else {"verified": False})}
            for row in deploy_rows
        ]
    sbom_path = out_dir / "sbom.spdx.json"
    sbom_sha = sha256(sbom_path) if sbom_path.is_file() else ""
    deploy_manifest_rows = [
        {**row,
         "path": Path(row.get("path", "")).name,
         "bytes": row.get("observed_bytes") or row.get("bytes") or None,
         "redistributable": row.get("redistributable", "unknown")}
        for row in deploy_rows
    ]
    existing_paths = {r["path"] for r in deploy_manifest_rows}
    for kind_flag, file_arg in (("boot", args.boot), ("rootfs", args.rootfs),
                                ("bundle", args.bundle), ("sysupgrade", args.sysupgrade)):
        if not file_arg:
            continue
        fp = Path(file_arg)
        if not fp.is_absolute():
            fp = ROOT / fp
        if not fp.is_file():
            print(f"release: missing {kind_flag} image: {fp}", file=sys.stderr)
            return 2
        if fp.name not in existing_paths:
            deploy_manifest_rows.append({
                "version": version,
                "kind": kind_flag,
                "path": fp.name,
                "bytes": fp.stat().st_size,
                "sha256": sha256(fp),
                "redistributable": "yes",
                "verified": True,
            })
            existing_paths.add(fp.name)
    boot_unsigned_sha = None
    boot_unsigned_bytes = None
    if args.boot_unsigned:
        up = Path(args.boot_unsigned)
        if not up.is_absolute():
            up = ROOT / up
        if not up.is_file():
            print(f"release: missing --boot-unsigned: {up}", file=sys.stderr)
            return 2
        boot_unsigned_sha = sha256(up)
        boot_unsigned_bytes = up.stat().st_size
    audit_sha = None
    audit_file: Path | None = None
    if args.audit:
        ap_path = Path(args.audit)
        if not ap_path.is_absolute():
            ap_path = ROOT / ap_path
        if not ap_path.is_file():
            print(f"release: missing --audit: {ap_path}", file=sys.stderr)
            return 2
        audit_file = ap_path
        target_audit = out_dir / "v6-image-audit.json"
        target_audit.write_bytes(ap_path.read_bytes())
        audit_sha = sha256(target_audit)
        rows.append((f"releases/{version}/v6-image-audit.json", target_audit.stat().st_size, audit_sha))
    flashable = bool(args.flashable or args.boot or args.rootfs or args.bundle or args.sysupgrade)
    sums = "".join(f"{digest}  {rel}\n" for rel, _, digest in rows)
    (out_dir / "SHA256SUMS").write_text(sums, encoding="utf-8", newline="\n")
    manifest_hash = sha256(out_dir / "SHA256SUMS")
    manifest = {
        "schema": "lg6151m.release.v1" if generation == "v6" else "v5.release.v2",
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
