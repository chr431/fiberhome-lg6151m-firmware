#!/usr/bin/env python3
"""The key-custody gate (ADR-0037, audit W12).

Two tiers, because a clean checkout and the operator's workstation can prove
different things:

**Tier 1 - a clean checkout (CI):**
  * `openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub` parses as a usign public key;
  * `rootfs/etc/dropbear/authorized_keys` and `rootfs/root/.ssh/authorized_keys`
    carry zero baked SSH login keys (comments/blank lines only);
  * no tracked file carries private key material (a PEM block with a body,
    or a usign secret key's long base64 line - a scanner's pattern string
    does not match either shape);
  * `docs/reference/key-custody.md` still names the public/release custody
    assets, so the page cannot drift away from the directory it describes.

**Tier 2 - the maintainer workstation (`_local/keys` present):** the local
update public half matches the baked one, each private half pairs with its
public half (usign sign/verify, `ssh-keygen -lf`), and if an encrypted backup
archive is present it is verified to be header-encrypted.

A missing tier 2 is a printed skip, not a failure - CI holds no keys. `--strict`
turns "no local keys" and "no archive" into failures; that is the check to run
before a release, not in `make check` on a fresh clone.

No private key is ever read into a report, printed, or hashed into one: the
tier-2 checks only compare public fingerprints and the archive's own digest.
"""
from __future__ import annotations

import argparse
import base64
import binascii
import hashlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

# These checkers run as scripts, are imported by host tests, and are loaded
# by path from rootfs_release.py; the shim keeps from _common working in
# all three.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import ROOT, TrackedSetRefused
from _common import tracked_files_or_refuse as git_tracked_files

IMAGE = ROOT / "openwrt"
USIGN_PUB = ROOT / "openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub"
CUSTODY_DOC = ROOT / "docs/reference/key-custody.md"

LOCAL_KEYS = ROOT / "_local/keys"
UPDATE_KEY = LOCAL_KEYS / "v5-update/update.key"
UPDATE_PUB = LOCAL_KEYS / "v5-update/update.pub"
AGENT_KEY = LOCAL_KEYS / "v5-agent-ed25519"
AGENT_PUB = LOCAL_KEYS / "v5-agent-ed25519.pub"
DEPLOY_KEY = LOCAL_KEYS / "v5_deploy_ed25519"
DEPLOY_PUB = LOCAL_KEYS / "v5_deploy_ed25519.pub"
ARCHIVE = ROOT / "_local/backup/lg_keys.7z"

# Custody assets the documentation page must keep naming.
REQUIRED_DOC_PATHS = (
    "openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub",
    "docs/reference/release_allowed_signers",
    "_local/keys/v5-update/update.key",
    "_local/keys/release_ed25519",
)

USIGN_PUB_BYTES = 42
ARCHIVE_MAGIC = b"7z\xbc\xaf\x27\x1c"
# Filenames or key bytes would show up in an archive whose header is not
# encrypted (7z requires a password for -mhe, and encrypts the data too).
ARCHIVE_MARKERS = (b"BEGIN OPENSSH", b"untrusted comment", b"ssh-ed25519",
                   b"update.key", b"v5_deploy", b"PRIVATE KEY")
PEM_WITH_BODY = re.compile(
    rb"-----BEGIN [A-Z ]*PRIVATE KEY-----\s*\n(?:[A-Za-z0-9+/=]+\s*\n){2,}")
USIGN_SECRET = re.compile(rb"untrusted comment:[^\n]*\n[A-Za-z0-9+/]{120,}=*")


class CheckError(RuntimeError):
    """A rule failed; the message is the finding."""


def parse_usign_public(text: str) -> bytes:
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    if len(lines) != 2:
        raise CheckError(f"expected 2 lines (comment + base64), found {len(lines)}")
    if not lines[0].startswith("untrusted comment: "):
        raise CheckError("first line is not `untrusted comment: ...`")
    try:
        raw = base64.b64decode(lines[1], validate=True)
    except (binascii.Error, ValueError) as exc:
        raise CheckError(f"second line is not base64: {exc}") from exc
    if len(raw) != USIGN_PUB_BYTES:
        raise CheckError(f"usign public key is {len(raw)} bytes, expected {USIGN_PUB_BYTES}")
    return raw


def _u32(blob: bytes, off: int) -> tuple[int, int]:
    if off + 4 > len(blob):
        raise CheckError("truncated length field")
    return int.from_bytes(blob[off:off + 4], "big"), off + 4


def ssh_ed25519_key(blob: bytes) -> bytes:
    """The 32-byte key from an SSH wire blob, refusing any other type/length."""
    length, off = _u32(blob, 0)
    name = blob[off:off + length]
    if name != b"ssh-ed25519":
        raise CheckError(f"wire type is {name!r}, not ssh-ed25519")
    off += length
    length, off = _u32(blob, off)
    if length != 32:
        raise CheckError(f"ed25519 key is {length} bytes, expected 32")
    if len(blob) != off + 32:
        raise CheckError(f"wire blob is {len(blob)} bytes, expected {off + 32}")
    return blob[off:off + 32]


def parse_authorized_keys(text: str) -> list[tuple[str, bytes, str]]:
    keys = []
    for number, line in enumerate(text.splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) < 2:
            raise CheckError(f"line {number}: not `type base64 [comment]`")
        kind, encoded = parts[0], parts[1]
        try:
            blob = base64.b64decode(encoded, validate=True)
        except (binascii.Error, ValueError) as exc:
            raise CheckError(f"line {number}: base64: {exc}") from exc
        key = ssh_ed25519_key(blob)
        if kind != "ssh-ed25519":
            raise CheckError(f"line {number}: type {kind!r} with an ed25519 blob")
        keys.append((kind, key, parts[2] if len(parts) > 2 else ""))
    if not keys:
        raise CheckError("no key lines")
    return keys


def display(path: Path) -> str:
    """Repo-relative when possible (findings read better); absolute otherwise."""
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def private_material(paths: list[Path]) -> list[str]:
    """Tracked files that carry a private key (streamed, no size skip blind spot)."""
    hits = []
    chunk_size = 1024 * 1024
    overlap = 4096
    for path in paths:
        try:
            with path.open("rb") as fh:
                prev = b""
                while True:
                    chunk = fh.read(chunk_size)
                    if not chunk:
                        break
                    window = prev + chunk
                    if (b"PRIVATE" in window or b"untrusted comment" in window) and (
                        PEM_WITH_BODY.search(window) or USIGN_SECRET.search(window)
                    ):
                        hits.append(display(path))
                        break
                    prev = window[-overlap:]
        except OSError:
            continue
    return hits


def tracked_files() -> list[Path]:
    # The tier-1 scan names the set it judged; an unreadable or empty tracked
    # set is a refusal, not "zero files carry no private material".
    return [ROOT / name for name in git_tracked_files()]


def archive_report(path: Path) -> dict:
    data = path.read_bytes()
    if not data.startswith(ARCHIVE_MAGIC):
        raise CheckError("not a 7z archive")
    for marker in ARCHIVE_MARKERS:
        if marker in data:
            raise CheckError(f"plaintext marker {marker.decode(errors='replace')!r} - "
                             "is the header encrypted (-mhe=on)?")
    return {"path": display(path), "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest()}


def fingerprint(path: Path, ssh_keygen: str) -> str:
    out = subprocess.run([ssh_keygen, "-lf", str(path)], capture_output=True, text=True)
    if out.returncode != 0:
        raise CheckError(f"ssh-keygen cannot read {path.name}: {out.stderr.strip()}")
    return out.stdout.split()[1]


def usign_pair(usign: Path, secret: Path, public: Path) -> bool:
    """Sign and verify one message; False when the usign binary cannot run here."""
    with tempfile.TemporaryDirectory() as tmp:
        msg, sig = Path(tmp) / "msg", Path(tmp) / "msg.sig"
        msg.write_text("keycheck\n", encoding="utf-8")
        try:
            sign = subprocess.run([str(usign), "-S", "-s", str(secret),
                                   "-m", str(msg), "-x", str(sig)],
                                  capture_output=True, text=True)
        except OSError:
            return False
        if sign.returncode != 0:
            raise CheckError(f"usign cannot sign with {secret.name}: {sign.stderr.strip()}")
        verify = subprocess.run([str(usign), "-V", "-p", str(public),
                                 "-m", str(msg), "-x", str(sig)],
                                capture_output=True, text=True)
        if verify.returncode != 0:
            raise CheckError(f"{secret.name} does not pair with {public.name}")
        return True


def doc_missing(text: str) -> list[str]:
    """Assets the custody page must keep naming (ADR-0037 decision 3)."""
    return [path for path in REQUIRED_DOC_PATHS if path not in text]


def assert_no_baked_keys(text: str) -> None:
    """Refuse any non-comment line in tracked authorized_keys files."""
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if stripped and not stripped.startswith("#"):
            raise CheckError(f"line {number}: tracked authorized_keys must not bake SSH login keys")


def bake_report() -> dict:
    """Tier 1: everything a clean checkout can prove."""
    usign_bytes = parse_usign_public(USIGN_PUB.read_text(encoding="utf-8"))
    baked = []
    if IMAGE.is_dir():
        for path in sorted(IMAGE.rglob("authorized_keys")):
            if path.is_file():
                assert_no_baked_keys(path.read_text(encoding="utf-8"))
                baked.append({"file": str(path.relative_to(ROOT)), "keys": 0, "comments": []})
    missing = doc_missing(CUSTODY_DOC.read_text(encoding="utf-8"))
    if missing:
        raise CheckError("key-custody.md no longer names: " + ", ".join(missing))
    hits = private_material(tracked_files())
    if hits:
        raise CheckError("private key material in tracked files: " + ", ".join(hits))
    return {"usign_pub_bytes": len(usign_bytes), "authorized": baked,
            "tracked_scanned": len(tracked_files())}


def local_report(strict: bool, usign_path: Path | None) -> dict:
    """Tier 2: what only the workstation can prove."""
    if not UPDATE_KEY.exists():
        if strict:
            raise CheckError(f"no local keys at {LOCAL_KEYS} (--strict)")
        return {"skipped": f"no {UPDATE_KEY.relative_to(ROOT)}"}
    report: dict = {}
    if UPDATE_PUB.read_bytes() != USIGN_PUB.read_bytes():
        raise CheckError("_local/keys/v5-update/update.pub differs from the baked "
                         "openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub")

    ssh_keygen = shutil.which("ssh-keygen")
    if ssh_keygen:
        for private, public, role in ((AGENT_KEY, AGENT_PUB, "agent"),
                                      (DEPLOY_KEY, DEPLOY_PUB, "deploy")):
            if private.exists() and public.exists():
                if fingerprint(private, ssh_keygen) != fingerprint(public, ssh_keygen):
                    raise CheckError(f"{role}: private and public halves do not pair")
                report[f"{role}_pair"] = True
    else:
        report["ssh_pair"] = "skipped (no ssh-keygen)"

    usign = usign_path or (ROOT / "_local/build/usign/host/usign")
    if usign.exists() and UPDATE_KEY.exists():
        if usign_pair(usign, UPDATE_KEY, UPDATE_PUB):
            report["usign_pair"] = True
        else:
            report["usign_pair"] = "skipped (the usign binary does not run here)"
    else:
        report["usign_pair"] = "skipped (no usign binary)"

    if ARCHIVE.exists():
        report["archive"] = archive_report(ARCHIVE)
    elif strict:
        raise CheckError(f"no backup archive at {ARCHIVE.relative_to(ROOT)} (--strict)")
    else:
        report["archive"] = "absent"
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--strict", action="store_true",
                    help="fail when the local keys or the backup archive are absent")
    ap.add_argument("--usign", type=Path, help="usign binary for the pairing check")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()
    try:
        report = {"tier1": bake_report(), "tier2": local_report(args.strict, args.usign)}
    except (CheckError, TrackedSetRefused) as exc:
        print(f"keycheck: FAIL {exc}")
        return 1
    if args.json:
        import json
        print(json.dumps(report, indent=2))
    else:
        tier1, tier2 = report["tier1"], report["tier2"]
        print(f"keycheck: tier 1 OK - usign pub {tier1['usign_pub_bytes']} B, "
              f"{sum(a['keys'] for a in tier1['authorized'])} baked ed25519 keys, "
              f"{tier1['tracked_scanned']} tracked files carry no private material")
        if "skipped" in tier2:
            print(f"keycheck: tier 2 skipped - {tier2['skipped']}")
        else:
            proven = [k.replace("_baked", " baked").replace("_pair", " pair")
                      for k, v in tier2.items() if v is True]
            soft = [f"{k}: {v.split('(')[0].strip()}" for k, v in tier2.items()
                    if isinstance(v, str) and "skipped" in v]
            archive = tier2.get("archive")
            tail = (f"archive {archive['sha256'][:16]}..." if isinstance(archive, dict)
                    else "archive absent")
            print(f"keycheck: tier 2 OK - {', '.join(proven) or 'nothing to pair'}; "
                  f"{tail}" + (f"; not checked here: {', '.join(soft)}" if soft else ""))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
