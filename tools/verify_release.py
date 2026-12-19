#!/usr/bin/env python3
"""Verify a downloaded V5 release: the manifest signature and the artifact hashes.

The signed root is manifest.json; manifest.json.sig is an SSH signature made
with the release key (ADR-0058). This tool checks the signature, then hashes
every deploy artifact against the manifest. It uses ssh-keygen and Python's
hashlib only - no network, no package, no sha256sum.

Exit codes: 0 verified, 1 signature failure, 2 missing file or bad manifest,
3 artifact hash/size mismatch.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SIGNERS = ROOT / "docs" / "reference" / "release_allowed_signers"
PRINCIPAL = "release@v5"
NAMESPACE = "v5-release"
V6_PRINCIPAL = "release@lg6151m"
V6_NAMESPACE = "lg6151m-release"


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
    rows = manifest.get("deploy_artifacts")
    if not rows:
        rows = manifest.get("artifacts", [])
    return rows if isinstance(rows, list) else []


def verify_artifacts(manifest: dict, base: Path) -> tuple[int, list[str]]:
    """Hash every artifact the manifest names, relative to `base` by basename."""
    problems: list[str] = []
    checked = 0
    for art in artifact_rows(manifest):
        raw = str(art.get("path", ""))
        name = Path(raw).name
        expected = str(art.get("sha256", ""))
        if not name or not expected:
            problems.append(f"{raw or '<unnamed>'}: no path or sha256")
            continue
        path = base / name
        if not path.is_file():
            problems.append(f"{name}: missing")
            continue
        actual = sha256_file(path)
        if actual != expected:
            problems.append(f"{name}: sha256 {actual} != {expected}")
            continue
        size = art.get("bytes")
        if isinstance(size, int) and path.stat().st_size != size:
            problems.append(f"{name}: size {path.stat().st_size} != {size}")
            continue
        checked += 1
    return checked, problems


def default_signers() -> Path:
    """The repository's pinned signer list; never a file beside the download."""
    return DEFAULT_SIGNERS


def verify_rebuild(manifest: dict, base: Path, local_rootfs: Path | None,
                   local_boot_unsigned: Path | None) -> list[str]:
    """Verify published artifacts match locally rebuilt unsigned images (ADR-0059)."""
    problems: list[str] = []
    rows = artifact_rows(manifest)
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

    try:
        manifest_peek = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        manifest_peek = {}
    is_v6 = isinstance(manifest_peek, dict) and manifest_peek.get("schema") == "lg6151m.release.v1"
    principal = args.principal or (V6_PRINCIPAL if is_v6 else PRINCIPAL)
    namespace = args.namespace or (V6_NAMESPACE if is_v6 else NAMESPACE)

    ok, detail = verify_signature(manifest_path, signature_path, signers,
                                  principal, namespace)
    if not ok:
        print(f"verify_release: signature FAILED: {detail}", file=sys.stderr)
        return 1
    print(f"verify_release: signature OK ({principal}, {detail})")

    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"verify_release: manifest is not JSON: {exc}", file=sys.stderr)
        return 2
    checked, problems = verify_artifacts(manifest, base)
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
    print(f"verify_release: manifest {manifest.get('version', '?')} from {manifest.get('commit', '?')}; {checked} artifact(s) OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
