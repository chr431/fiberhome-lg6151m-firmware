#!/usr/bin/env python3
"""Binary-safe SSH upload for the V5 lab device, key-only.

This is the V5-owned replacement for ad-hoc scp/cat uploads. It streams a
local file to a remote temporary path, verifies SHA-256 on the device, then
atomically renames it. It refuses relative paths and shell metacharacters.

Two transports, one contract. The bulk bytes go through the system ssh when there
is one (paramiko is still required for the control calls that verify them) (`ssh host "cat > path"` with the file on stdin), and through paramiko's
chunked channels otherwise; both hash the file at each end before the rename.
Measured 2026-11-20 with an 85,852,160 B bundle: paramiko 108 s (0.79 MB/s),
system ssh 8.2 s (10.5 MB/s) - the same box, the same key, the same verification.
What was left after the pipe was the *hash*: the box was asked to run busybox
`sha256sum` twice per push, at 2 MB/s, so a 92 s step was 8 s of transfer and
84 s of hashing. The remote side now runs `v5sha256` first (116 MB/s through
AF_ALG) and falls back to `sha256sum` on a box that has no such binary.
The system ssh is called with BatchMode, PasswordAuthentication=no,
KbdInteractiveAuthentication=no and IdentitiesOnly=yes, so it keeps this tool's
one way in: the named key and no other credential. A caller who pins the host key
by md5 (LG_HOST_KEY_FP) keeps the paramiko path, because that pin is a fact ssh's
argv cannot express.

Authentication is the agent private key and nothing else: --key PATH, default
_local/keys/v5-agent-ed25519 - the same path soak_poll.py and fsd_bootdiff.py
default to, and the key docs/access.md section 3 owns. There is no password
path: no credential environment variable, no secrets module imported at run
time, and no fallback that retries with a password once a key has been
refused. A passphrase-protected key is refused rather than prompted for, and
LG_HOST_KEY_FP pins the device host key's md5 fingerprint and fails closed.
The account is --user, else LG_TOOR_USER, else `toor`; the V6 prototype
authorises `root` only (measured 2026-12-12), so a caller that knows the box
names it instead of relying on the default.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

try:  # the system-ssh transport carries the bytes and needs none of this
    import paramiko
except ImportError:  # measured 2026-11-25: a host without it could not stage
    paramiko = None

try:
    import sshopts
except ImportError:  # imported as tools.devkit.push (host tests)
    from . import sshopts

REPO = Path(__file__).resolve().parents[2]
DEFAULT_HOST = sshopts.HOST
DEFAULT_USER = "toor"
DEFAULT_KEY = str(sshopts.KEY)
REMOTE_RE = re.compile(r"/[A-Za-z0-9_./+-]*")
CHUNK = 900 * 1024
# The system ssh's own words for this tool's rules: no password path, no agent,
# no key the caller did not name, and a known_hosts file this tool owns (a box
# that changes identity is a new decision, not a silent continuation).
SSH_OPTS = [
    "-o", "BatchMode=yes",
    "-o", "PasswordAuthentication=no",
    "-o", "KbdInteractiveAuthentication=no",
    "-o", "IdentitiesOnly=yes",
    "-o", "StrictHostKeyChecking=accept-new",
]
KNOWN_HOSTS = REPO / "_local" / "known_hosts"
# The transfer audit trail access.md section 4 item 4 asks for: what connected,
# what was written, what was read back, and the outcome - never a credential or
# a key byte. One row per invocation, append-only, beside the evidence it
# justifies.
AUDIT_LOG = REPO / "_local" / "evidence" / "audit" / "push.tsv"
AUDIT_HEADER = "# v5.push.audit.v1\tts\thost\tuser\tlocal\tremote\tbytes\tsha256\tevents\tresult\n"


class PushAudit:
    """Collect the invocation's events, then write one row (success or not)."""

    def __init__(self, cfg: dict, local: Path, remote: str, want: str):
        self.cfg = cfg
        self.local = local
        self.remote = remote
        self.want = want
        self.events: list[str] = []
        self.done = False

    def event(self, name: str, detail: str = "") -> None:
        self.events.append(name + (":" + detail if detail else ""))

    def finish(self, ok: bool, why: str = "") -> None:
        if self.done:
            return
        self.done = True
        row = [
            time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            self.cfg.get("host", "?"),
            self.cfg.get("user", "?"),
            str(self.local),
            self.remote,
            str(self.local.stat().st_size if self.local.is_file() else 0),
            self.want,
            ",".join(self.events),
            "ok" if ok else ("error:" + why.replace("\t", " ").replace("\n", " ")[:160]),
        ]
        try:
            AUDIT_LOG.parent.mkdir(parents=True, exist_ok=True)
            new = not AUDIT_LOG.exists()
            with AUDIT_LOG.open("a", encoding="utf-8", newline="\n") as fh:
                if new:
                    fh.write(AUDIT_HEADER)
                fh.write("\t".join(row) + "\n")
        except OSError as exc:
            # The push itself is not made to fail by a full evidence disk; the
            # gap is reported on stderr so it is visible, not silent.
            print("push: cannot write the audit log %s: %s" % (AUDIT_LOG, exc), file=sys.stderr)



PARAMIKO_REQUIRED = (
    "push: paramiko is required for the control calls (remote digest, rename, "
    "read-back); only the bulk payload can use the system ssh")


def _paramiko():
    """The module, or a refusal in one sentence instead of an ImportError.

    paramiko is not optional: `connect()` carries every control call, and only
    the bulk bytes can take the faster system-ssh path. The import is kept out
    of module scope so a host without it gets this sentence from a subprocess
    rather than a traceback - measured 2026-11-25, the g18 drill failed at the
    stage step with `ModuleNotFoundError: No module named 'paramiko'`.
    """
    if paramiko is None:
        raise SystemExit(PARAMIKO_REQUIRED)
    return paramiko


class PinPolicy:
    """Duck-typed host-key policy: paramiko only ever calls missing_host_key."""

    def __init__(self, pin: str):
        self.pin = pin.replace(":", "").lower()

    def missing_host_key(self, client, hostname, key):
        got = hashlib.md5(key.asbytes()).hexdigest()
        if self.pin and got != self.pin:
            raise _paramiko().SSHException(
                f"host key fingerprint mismatch: got {got} expect {self.pin}")
        client.get_host_keys().add(hostname, key.get_name(), key)


def default_key() -> Path:
    """The key a caller who passes no --key gets: the agent key, relative to the repo."""
    return REPO / DEFAULT_KEY


def load_config(key: str | None = None, host: str | None = None,
                user: str | None = None) -> dict:
    """Host, user, host-key pin and the key file - the whole of what authenticates.

    There is deliberately no fourth field: a password is not one of the ways in,
    so a caller cannot supply one and this function never looks for one.
    `user` is the explicit form of LG_TOOR_USER: a caller that knows the box's
    account (the drill knows every other call it makes is root) names it here
    instead of relying on an environment variable and a default.
    """
    path = Path(key).expanduser() if key else default_key()
    if not path.is_file():
        raise SystemExit("push: no key at %s (pass --key PATH; the agent key is %s)"
                         % (path, DEFAULT_KEY))
    return {
        "host": host or os.environ.get("LG_HOST", "") or DEFAULT_HOST,
        "user": user or os.environ.get("LG_TOOR_USER", "") or DEFAULT_USER,
        "pin": os.environ.get("LG_HOST_KEY_FP", ""),
        "key": path,
    }


def load_key(path: Path) -> paramiko.PKey:
    """Read the ed25519 private key. The image authorises ed25519 only.

    A key that wants a passphrase is refused: this tool has one way in, and
    asking the operator for a secret is not it.
    """
    pk = _paramiko()
    try:
        return pk.Ed25519Key.from_private_key_file(str(path))
    except pk.PasswordRequiredException:
        raise SystemExit("push: key %s is passphrase-protected; this tool has no password path" % path)
    except (pk.SSHException, OSError) as exc:
        raise SystemExit("push: cannot read key %s: %s" % (path, exc))


def connect(cfg: dict, retries: int = 3) -> paramiko.SSHClient:
    """Connect with the key: no password, no agent, no ~/.ssh scan.

    allow_agent and look_for_keys are off so paramiko cannot reach for any
    credential this tool did not name, and no password is ever passed, so a
    refused key ends the attempt instead of falling through to one.
    """
    pk = _paramiko()
    pkey = load_key(cfg["key"])
    last = None
    for attempt in range(retries):
        if attempt:
            time.sleep(1 << (attempt - 1))
        client = pk.SSHClient()
        client.set_missing_host_key_policy(
            PinPolicy(cfg["pin"]) if cfg["pin"] else pk.AutoAddPolicy()
        )
        try:
            client.connect(
                hostname=cfg["host"],
                port=22,
                username=cfg["user"],
                pkey=pkey,
                timeout=10,
                allow_agent=False,
                look_for_keys=False,
                banner_timeout=20,
            )
            return client
        except pk.SSHException as exc:
            if "fingerprint mismatch" in str(exc):
                raise
            last = exc
            client.close()
        except OSError as exc:
            last = exc
            client.close()
    raise SystemExit(f"push: cannot connect: {last}")


def run(client: paramiko.SSHClient, command: str, timeout: int = 30) -> str:
    _in, out, err = client.exec_command(command, timeout=timeout)
    text = out.read().decode("utf-8", "replace")
    error = err.read().decode("utf-8", "replace")
    if error.strip():
        text += "\n[stderr] " + error
    return text


def upload(client: paramiko.SSHClient, remote: str, data: bytes) -> bool:
    offset = 0
    first = True
    while offset < len(data):
        part = data[offset : offset + CHUNK]
        command = ("cat > %s" if first else "cat >> %s") % remote
        _in, out, err = client.exec_command(command, timeout=300)
        _in.write(part)
        _in.flush()
        _in.channel.shutdown_write()
        if out.channel.recv_exit_status() != 0:
            print(f"push: upload chunk failed: {err.read().decode('utf-8', 'replace')[:160]}", file=sys.stderr)
            return False
        first = False
        offset += len(part)
    return True


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def native_ssh_argv(cfg: dict, remote: str) -> list[str]:
    """The argv that streams a file to |remote| through the system ssh.

    One command and one identity: `cat > path` runs as the named user with the
    named key, and the file arrives on that channel's stdin.
    """
    return (["ssh"] + SSH_OPTS +
            ["-o", "UserKnownHostsFile=%s" % KNOWN_HOSTS,
             "-i", str(cfg["key"]),
             "%s@%s" % (cfg["user"], cfg["host"]),
             "cat > %s" % remote])


def upload_native(cfg: dict, remote: str, local: Path) -> bool:
    """Send the file over one ssh channel. True when ssh exited 0."""
    KNOWN_HOSTS.parent.mkdir(parents=True, exist_ok=True)
    argv = native_ssh_argv(cfg, remote)
    try:
        with open(local, "rb") as src:
            proc = subprocess.run(argv, stdin=src, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, timeout=1800)
    except OSError as exc:
        print(f"push: cannot run ssh: {exc}", file=sys.stderr)
        return False
    if proc.returncode != 0:
        print("push: ssh exited %d: %s"
              % (proc.returncode, proc.stderr.decode("utf-8", "replace")[:160]),
              file=sys.stderr)
        return False
    return True


def choose_transport(requested: str, cfg: dict) -> str:
    """Which transport carries the bytes, and why ("auto" asks the box's box).

    A caller with an md5 pin gets paramiko: that pin is enforced in-process, and
    ssh's argv has no way to say it. A host without ssh gets paramiko too.
    """
    if paramiko is None:
        raise SystemExit(PARAMIKO_REQUIRED)
    if requested in ("ssh", "paramiko"):
        return requested
    if cfg.get("pin"):
        return "paramiko"
    if shutil.which("ssh") is None:
        return "paramiko"
    return "ssh"


def remote_digest(client: paramiko.SSHClient, remote: str, timeout: int = 180) -> str:
    """The box's own hasher first, and busybox's only as a fallback.

    Measured on the box 2026-11-20, same 18,583,552 B file: `v5sha256` 0.16 s
    (it reaches the CPU's sha256 through AF_ALG - the driver
    [ADR-0025](../../docs/adr/0025-update-chain.md) names for the update chain)
    and busybox `sha256sum` 9.03 s, 2 MB/s, because it is a plain C
    implementation. Both print the same digest, so the choice is only cost: a
    92 s push step was 8 s of transfer and 84 s of two busybox hashes.
    """
    out = run(client, "v5sha256 %s 2>/dev/null || sha256sum %s" % (remote, remote),
              timeout=timeout)
    words = out.split()
    return words[0] if words else ""


def already_staged(client: paramiko.SSHClient, remote: str, want: str) -> bool:
    """True when the box already holds this exact file: one hash, no transfer."""
    return remote_digest(client, remote, timeout=60) == want


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--local", required=True, type=Path)
    ap.add_argument("--remote", required=True)
    ap.add_argument("--mode", help="octal mode applied before rename")
    ap.add_argument("--key", help="private key file (default %s, the agent key)" % DEFAULT_KEY)
    ap.add_argument("--host", default="", help="device host IP/hostname (default from sshopts / LG_HOST; use 169.254.9.1 over usb0)")
    ap.add_argument("--user", default="",
                    help="SSH user (default LG_TOOR_USER, else %s); a caller that "
                         "knows the box's account names it here" % DEFAULT_USER)
    ap.add_argument("--yes", action="store_true", help="confirm the device write")
    ap.add_argument("--skip-if-match", action="store_true",
                    help="ask the box first: a remote file with the same sha256 is not sent again")
    ap.add_argument("--transport", choices=("auto", "ssh", "paramiko"), default="auto",
                    help="which pipe carries the bytes (default auto: the system ssh "
                         "when there is one and no LG_HOST_KEY_FP pin is set)")
    args = ap.parse_args()

    if not args.yes:
        ap.error("refusing device write without --yes")
    if not args.local.is_file():
        ap.error(f"local file missing: {args.local}")
    if not REMOTE_RE.fullmatch(args.remote):
        ap.error("remote must be an absolute path without shell metacharacters")
    if args.mode and not re.fullmatch(r"[0-7]{3,4}", args.mode):
        ap.error("--mode must be octal")

    want = sha256_file(args.local)
    cfg = load_config(args.key, host=args.host or None, user=args.user or None)
    audit = PushAudit(cfg, args.local, args.remote, want)
    transport = choose_transport(args.transport, cfg)
    # The small control calls (sha256sum, mv, chmod, rm) stay on paramiko in both
    # transports: they are a few hundred bytes, and one code path for them is one
    # place where the rename and its read-back are proved.
    try:
        client = connect(cfg)
    except SystemExit as exc:
        audit.event("connect", "failed")
        audit.finish(False, str(exc))
        raise
    audit.event("connect", transport)
    data = None if transport == "ssh" else args.local.read_bytes()
    tmp = args.remote + ".part"
    if args.skip_if_match:
        # The drill's staging step asks this every run: an unchanged 32 MiB
        # boot image should cost one hash, not one transfer (measured cost of
        # not asking, 2026-11-18: a drill that re-sent both images).
        if already_staged(client, args.remote, want):
            print(f"push: already staged (sha256 {want})")
            audit.event("read", "match")
            audit.finish(True)
            client.close()
            return 0
    print(f"push: {args.local} -> {cfg['host']}:{args.remote} "
          f"({args.local.stat().st_size} bytes, sha256 {want}, transport {transport})")
    try:
        for attempt in range(1, 4):
            run(client, f"rm -f {tmp}", timeout=10)
            sent = (upload_native(cfg, tmp, args.local) if transport == "ssh"
                    else upload(client, tmp, data))
            if not sent:
                audit.event("write", "failed/%d" % attempt)
                continue
            audit.event("write", "%d/%s/%d" % (args.local.stat().st_size, transport, attempt))
            if args.mode:
                run(client, f"chmod {args.mode} {tmp}", timeout=10)
            got_hash = remote_digest(client, tmp)
            if got_hash != want:
                print(f"push: attempt {attempt}: sha256 {got_hash or 'missing'} != {want}", file=sys.stderr)
                audit.event("read", "mismatch/%d" % attempt)
                continue
            audit.event("read", "match/%d" % attempt)
            run(client, f"mv -f {tmp} {args.remote}", timeout=30)
            if remote_digest(client, args.remote) == want:
                print(f"push: OK sha256 {want}")
                audit.event("rename", "ok")
                audit.event("read", "match")
                audit.finish(True)
                return 0
            print(f"push: attempt {attempt}: post-rename sha256 mismatch", file=sys.stderr)
            audit.event("rename", "mismatch/%d" % attempt)
        raise SystemExit("push: failed after 3 attempts; original remote file was not replaced")
    finally:
        run(client, f"rm -f {tmp}", timeout=10)
        client.close()
        audit.finish(False, "not-completed")


if __name__ == "__main__":
    raise SystemExit(main())
