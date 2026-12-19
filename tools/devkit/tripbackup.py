#!/usr/bin/env python3
"""tripbackup.py - the round trip's mandatory backup, and the settings restore.

[ADR-0051](../../docs/adr/0051-stock-v5-round-trip.md) section 6 requires that a
tool which moves the box between V5 and the vendor firmware holds a verified
copy of every byte it is about to destroy, and refuses when the two ends
disagree. This module is that copy: it reads a running V5 or V6 box over
key-only SSH, writes a directory `verify` can re-judge without a device, and
puts a settings archive back when asked.

V6 renamed two capabilities the capture needs: it has no `od` applet (but has
`hexdump`), and its status commands are `lg6151m-upgrade`/`lg6151m-slot` where
V5 has `v5update`/`v5slot`. The capture probes for each and records which one
answered in `state.txt`; a box with neither status pair is refused before an
empty state file can be written.

Three subcommands, one contract:

  capture           read p25/p26/p38/p39/p7/p8/p9/p10, the ten bootctrl bytes,
                    the box's state, an identity digest and both settings sets
                    into a new directory. For every item the box hashes it
                    first and the PC hashes it again; a difference renames the
                    file to .MISMATCH and fails the capture. `manifest.tsv` and
                    `SHA256SUMS` are written only when every item agreed, so a
                    directory whose capture failed cannot be mistaken for one
                    that passed. The box is only read: cat, sha256sum, tar, dd.
  verify            re-hash every line of SHA256SUMS and every manifest row, on
                    the PC, with no device. This is what a caller runs before a
                    write, and what an operator runs months later.
  restore-settings  stage settings-v5.tgz or settings-stock.tgz into
                    /data/v5/restore, verify it there, extract it under /data,
                    list what it carried and remove the staged copy. Refused
                    without --yes, and refused for a different box: a settings
                    backup carries the box's host keys and its local addresses,
                    so it does not move between units.

Why the capture fails closed twice. The box's own digest is taken before the
bytes move and the PC digests the file it received, so a short read, a lost
connection in the middle of a 128 MiB partition, or a silently truncated file
is a .MISMATCH and an exit 4 rather than a backup that verifies against
itself. The settings streams are `gzip -n` on both ends and are hashed twice
the same way, which works only because gzip writes no timestamp.

The transport is the system ssh binary with the device key and no other way in
(sshopts.py owns the host-key policy; push.py owns the same argv shape). Bytes
move through the subprocess's own file handles, never a text pipe, so a 128 MiB
partition is not decoded on the way. dropbear has no SFTP, so `cat` and
`cat >` carry the stream - see docs/access.md sections 2 and 4.

usage:
  python3 tools/devkit/tripbackup.py capture --out DIR [--host HOST] [--key KEY]
  python3 tools/devkit/tripbackup.py verify --dir DIR
  python3 tools/devkit/tripbackup.py restore-settings --dir DIR --target v5|stock --host HOST --yes
  python3 tools/devkit/tripbackup.py --selftest

exit codes: 0 ok; 2 usage, a refusal before the box was touched, or no manifest;
3 the box could not be reached or a command failed; 4 a verification disagreed;
5 a safety refusal (the backup belongs to another box).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shlex
import subprocess
import sys
import tempfile
from collections import OrderedDict
from pathlib import Path

try:
    import sshopts
except ImportError:  # imported as part of a package (host tests, the orchestrators)
    from . import sshopts

# The write set ADR-0050 and ADR-0051 name: both V5 slots and the four
# MediaTek mcf partitions the vendor script rewrites on its way back.
PARTITIONS = OrderedDict([
    ("p25", "/dev/mmcblk0p25"),   # boot A
    ("p26", "/dev/mmcblk0p26"),   # rootfs A
    ("p38", "/dev/mmcblk0p38"),   # boot B
    ("p39", "/dev/mmcblk0p39"),   # rootfs B
    ("p7", "/dev/mmcblk0p7"),     # mcf1_a
    ("p8", "/dev/mmcblk0p8"),     # mcf2_a
    ("p9", "/dev/mmcblk0p9"),     # mcf1_b
    ("p10", "/dev/mmcblk0p10"),   # mcf2_b
])

# V5's user settings, relative to /data: five directories and one file, any of
# which may be absent on a fresh box.
SETTINGS_LEGACY_PATHS = ("v5/etc", "v5/secrets", "v5/plugins", "v5/cfg", "v5/dropbear", "v5/storage.pin")
# The vendor firmware keeps its UCI text files here instead.
SETTINGS_STOCK_PATHS = ("config",)

MANIFEST_NAME = "manifest.tsv"
SUMS_NAME = "SHA256SUMS"
MANIFEST_HEADER = ("name", "kind", "bytes", "sha256", "source")
MANIFEST_KINDS = ("partition", "state", "settings")

BOOTCTRL_BYTES = 10
# V6's BusyBox has no od applet; both V5 and V6 carry hexdump, and its -e form
# prints the same bytes od -An -tx1 prints. The readers are tried in order, and
# the one that answered is recorded in state.txt.
BOOTCTRL_CMD = ("dd if=/dev/mmcblk0p1 bs=1 skip=2060 count=10 | "
                "hexdump -v -e '1/1 \" %02x\"'")
BOOTCTRL_FALLBACK_CMD = "dd if=/dev/mmcblk0p1 bs=1 skip=2060 count=10 | od -An -tx1"
BOOTCTRL_READERS = (
    (BOOTCTRL_CMD, "hexdump -v -e '1/1 \" %02x\"'"),
    (BOOTCTRL_FALLBACK_CMD, "od -An -tx1"),
)
DIGEST_CMD = "v5sha256 %s 2>/dev/null || sha256sum %s"
# V5 and V6 name the same two status commands differently. The probe reports
# which executables exist, so the capture can say which pair answered.
STATE_PREFIX = "date -u +%FT%TZ; uname -a; cat /proc/cmdline; "
STATE_LEGACY_CMD = STATE_PREFIX + "v5update status; v5slot status --hashes"
STATE_V6_CMD = STATE_PREFIX + "lg6151m-upgrade status; lg6151m-slot status --hashes"
STATE_LEGACY_LABEL = "v5update/v5slot"
STATE_V6_LABEL = "lg6151m-upgrade/lg6151m-slot"
STATE_PROBE_CMD = ("for c in v5update v5slot lg6151m-upgrade lg6151m-slot; do "
                   "command -v $c >/dev/null 2>&1 && echo $c; done")
STATE_CMD = STATE_LEGACY_CMD
# A digest of a hardware identity, never the identity: the CID is not readable
# on every kernel, and eth0's address is a stable stand-in that is already in
# every packet. Only its sha256 is written. V5 writes /etc/v5-release; V6 writes
# /etc/lg6151m-release. The path and digest are recorded, and `release=none`
# says neither file exists rather than inventing one.
IDENTITY_CMD = ("if [ -r /sys/block/mmcblk0/device/cid ]; then "
                "sha256sum /sys/block/mmcblk0/device/cid; "
                "else sha256sum /sys/class/net/eth0/address; fi; "
                "if [ -r /etc/v5-release ]; then echo release=/etc/v5-release; "
                "printf 'release_sha256=%s\\n' \"$(sha256sum /etc/v5-release | cut -c1-64)\"; "
                "elif [ -r /etc/lg6151m-release ]; then echo release=/etc/lg6151m-release; "
                "printf 'release_sha256=%s\\n' \"$(sha256sum /etc/lg6151m-release | cut -c1-64)\"; "
                "else echo release=none; fi")

STAGE_DIR = "/data/v5/restore"
DEFAULT_USER = "root"
DIGEST_RE = re.compile(r"^[0-9a-f]{64}$")


class CommandError(RuntimeError):
    """The ssh binary or the remote command exited non-zero."""

    def __init__(self, argv, returncode: int, stderr: str):
        self.argv = list(argv)
        self.returncode = int(returncode)
        self.stderr = stderr or ""
        remote = self.argv[-1] if self.argv else ""
        message = "%s exited %d" % (self.argv[0] if self.argv else "command", self.returncode)
        if remote:
            message += ": %s" % remote
        if self.stderr.strip():
            message += "\n  " + self.stderr.strip()[:400]
        super().__init__(message)


class ProbeError(RuntimeError):
    """The box answered, but not with what this contract needs."""


# --- the pure helpers the orchestrators import ------------------------------

def ssh_program() -> list[str]:
    """The ssh argv prefix: the system binary, or what TRIPBACKUP_SSH names.

    The override exists for the host test, whose fake ssh is a Python script
    with no executable bit on Windows, so it is named as a command line
    (quoted interpreter then script) and split here. A single path, which is
    what a developer sets by hand, is taken whole.
    """
    raw = (os.environ.get("TRIPBACKUP_SSH") or "ssh").strip()
    if os.path.isfile(raw):
        return [raw]
    words = [word.strip("\"'") for word in shlex.split(raw, posix=False)]
    return [word for word in words if word] or ["ssh"]


def ssh_argv(host: str, key, remote_cmd: str) -> list[str]:
    """The argv that runs one command on the box as root, key-only.

    sshopts.options() is the repository's host-key policy (trust on first use
    against `_local/known_hosts`); the four extra options and -i close the
    other ways `ssh` could authenticate. There is no password path, no agent
    and no second key: a refused key ends the attempt.
    """
    return (ssh_program() + list(sshopts.options()) + [
        "-o", "IdentitiesOnly=yes",
        "-o", "PasswordAuthentication=no",
        "-o", "KbdInteractiveAuthentication=no",
        "-i", str(key),
        "%s@%s" % (DEFAULT_USER, host),
        remote_cmd,
    ])


def run_text(argv) -> str:
    """Run one command and return its stdout as text; raise on failure."""
    proc = subprocess.run(argv, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    text = proc.stdout.decode("utf-8", "replace")
    if proc.returncode != 0:
        raise CommandError(argv, proc.returncode, proc.stderr.decode("utf-8", "replace"))
    return text


def stream_to_file(argv, out_path) -> int:
    """Stream a command's stdout straight into a binary file; return its size.

    The file handle is the subprocess's stdout, so no byte is decoded. A
    non-zero exit - a dropped connection, a read error on the device - is
    raised and the partial file removed: a failed ssh must never leave an
    empty or truncated image behind that a later `verify` could be run on.
    """
    path = Path(out_path)
    try:
        with path.open("wb") as sink:
            proc = subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=sink,
                                  stderr=subprocess.PIPE)
    except OSError as exc:
        _discard(path)
        raise ProbeError("cannot run %s: %s" % (argv[0] if argv else "command", exc))
    if proc.returncode != 0:
        _discard(path)
        raise CommandError(argv, proc.returncode, proc.stderr.decode("utf-8", "replace"))
    return path.stat().st_size


def stream_upload(argv, in_path) -> int:
    """Send a local file on a command's stdin; return the bytes sent."""
    path = Path(in_path)
    with path.open("rb") as source:
        proc = subprocess.run(argv, stdin=source, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE)
    if proc.returncode != 0:
        raise CommandError(argv, proc.returncode, proc.stderr.decode("utf-8", "replace"))
    return path.stat().st_size


def sha256_file(path) -> str:
    """The digest of a file's bytes, read in 1 MiB blocks."""
    digest = hashlib.sha256()
    with Path(path).open("rb") as source:
        for block in iter(lambda: source.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def padded_digest(path, size: int, algo: str = "sha256") -> str:
    """Digest of the file's bytes followed by zeros up to `size` bytes.

    A squashfs extent file is shorter than the partition it is written to; the
    zero-filled tail is what makes its digest comparable with the whole
    partition's without materialising 128 MiB on disk. The zeros are streamed
    in 1 MiB blocks.
    """
    size = int(size)
    digest = hashlib.new(algo)
    seen = 0
    with Path(path).open("rb") as source:
        for block in iter(lambda: source.read(1 << 20), b""):
            seen += len(block)
            if seen > size:
                raise ValueError("%s is longer than the %d-byte extent" % (path, size))
            digest.update(block)
    zero = b"\0" * (1 << 20)
    remaining = size - seen
    while remaining > 0:
        step = min(remaining, len(zero))
        digest.update(zero[:step])
        remaining -= step
    return digest.hexdigest()


def parse_manifest(text: str) -> list[dict]:
    """Rows of manifest.tsv as dicts, or ValueError on anything malformed."""
    rows: list[dict] = []
    header_seen = False
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        fields = line.split("\t")
        if not header_seen:
            if tuple(fields) != MANIFEST_HEADER:
                raise ValueError("manifest line %d is not the header %s"
                                 % (number, "\\t".join(MANIFEST_HEADER)))
            header_seen = True
            continue
        if len(fields) != len(MANIFEST_HEADER):
            raise ValueError("manifest line %d has %d fields, not %d"
                             % (number, len(fields), len(MANIFEST_HEADER)))
        name, kind, nbytes, digest, source = fields
        if kind not in MANIFEST_KINDS:
            raise ValueError("manifest line %d has unknown kind %r" % (number, kind))
        if not name or "/" in name or name in (".", ".."):
            raise ValueError("manifest line %d has an unusable name %r" % (number, name))
        if not DIGEST_RE.match(digest):
            raise ValueError("manifest line %d has no sha256" % number)
        try:
            count = int(nbytes)
        except ValueError:
            raise ValueError("manifest line %d has no byte count" % number)
        rows.append({"name": name, "kind": kind, "bytes": count,
                     "sha256": digest, "source": source})
    if not header_seen:
        raise ValueError("manifest has no header")
    return rows


def write_manifest(dir_path, rows) -> Path:
    """Write manifest.tsv in `dir_path`; one tab-separated row per file."""
    lines = ["\t".join(MANIFEST_HEADER)]
    for row in rows:
        values = [str(row[key]) for key in MANIFEST_HEADER]
        for value in values:
            if any(ch in value for ch in "\t\r\n"):
                raise ValueError("manifest field %r cannot carry a tab or newline" % value)
        lines.append("\t".join(values))
    target = Path(dir_path) / MANIFEST_NAME
    with target.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write("\n".join(lines) + "\n")
    return target


# --- capture ---------------------------------------------------------------

def _discard(path: Path) -> None:
    try:
        path.unlink()
    except OSError:
        pass


def _digest_word(text: str) -> str:
    """The one sha256 in a command's output, or "" (sha256sum prints hex+path)."""
    for word in text.split():
        if DIGEST_RE.match(word):
            return word
    return ""


def _hex_bytes(text: str) -> bytes:
    """The byte values of an od/hexdump hex dump, in the order they were printed."""
    return bytes(int(word, 16) for word in text.split()
                 if re.fullmatch(r"[0-9a-fA-F]{2}", word))


def format_bootctrl(data: bytes) -> str:
    """The bootctrl bytes in the shape `od -An -tx1` writes: a leading space, one line."""
    return " " + " ".join("%02x" % value for value in data) + "\n"


def read_bootctrl(host: str, key) -> tuple[str, str]:
    """Read the ten bootctrl bytes with the first reader the box can run.

    V5's BusyBox has od; V6's has no od applet but does have hexdump. Both
    forms are parsed to bytes and re-printed in od's shape, so bootctrl.txt is
    the same file on either box. Returns the text and the reader that answered.
    """
    tried = []
    for command, label in BOOTCTRL_READERS:
        try:
            text = run_text(ssh_argv(host, key, command))
        except CommandError as exc:
            tried.append("%s: %s" % (label, exc))
            continue
        data = _hex_bytes(text)
        if len(data) == BOOTCTRL_BYTES:
            return format_bootctrl(data), label
        tried.append("%s returned %d byte(s), not %d"
                     % (label, len(data), BOOTCTRL_BYTES))
    raise ProbeError("the box answered neither bootctrl reader (%s)" % "; ".join(tried))


def state_commands(host: str, key) -> tuple[str, str]:
    """The V5 status pair, or the V6 pair when V5's commands are absent."""
    tools = set(run_text(ssh_argv(host, key, STATE_PROBE_CMD)).split())
    if {"v5update", "v5slot"} <= tools:
        return STATE_LEGACY_CMD, STATE_LEGACY_LABEL
    if {"lg6151m-upgrade", "lg6151m-slot"} <= tools:
        return STATE_V6_CMD, STATE_V6_LABEL
    raise ProbeError("the box has neither v5update/v5slot nor "
                     "lg6151m-upgrade/lg6151m-slot; state was not captured")


def identity_record(text: str) -> str:
    """The identity digest first, then the release file it was read with, if any."""
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    digest = _digest_word(lines[0]) if lines else ""
    if not digest:
        raise ProbeError("the box printed no identity digest")
    record = [digest]
    for line in lines[1:]:
        if line.startswith("release=") or line.startswith("release_sha256="):
            record.append(line)
    return "\n".join(record)


def identity_digest(text: str) -> str:
    """The identity digest from an identity.txt, old (one line) or new (plus release)."""
    for line in text.splitlines():
        word = line.strip()
        if DIGEST_RE.match(word):
            return word
    return ""


def _selected(names_spec: str) -> list[str]:
    if not names_spec.strip():
        return list(PARTITIONS)
    wanted = [name.strip() for name in names_spec.split(",") if name.strip()]
    unknown = [name for name in wanted if name not in PARTITIONS]
    if unknown:
        raise ValueError("unknown partition(s): %s (known: %s)"
                         % (", ".join(unknown), ", ".join(PARTITIONS)))
    return [name for name in PARTITIONS if name in wanted]


def _prepare_out(out_dir) -> Path | None:
    """A new or empty directory, or None: a backup is never overwritten."""
    root = Path(out_dir)
    if root.exists() and not root.is_dir():
        print("capture: %s exists and is not a directory" % root, file=sys.stderr)
        return None
    if root.is_dir() and any(root.iterdir()):
        print("capture: %s is not empty; a backup is never written over another"
              % root, file=sys.stderr)
        return None
    root.mkdir(parents=True, exist_ok=True)
    return root


def _write_text_file(path: Path, text: str) -> int:
    if not text.endswith("\n"):
        text += "\n"
    with path.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return path.stat().st_size


def _probe_cmd(paths) -> str:
    """Print the subset of `paths` that exists under /data, one per line."""
    return ("cd /data || exit 3; for p in %s; do [ -e \"$p\" ] && printf '%%s\\n' \"$p\"; done; exit 0"
            % " ".join(paths))


def _tar_cmd(present, suffix: str = "") -> str:
    """The one pipeline both ends of a settings capture run: gzip -n, no timestamp."""
    return "cd /data && tar cf - %s | gzip -n%s" % (" ".join(present), suffix)


def _capture_settings(host: str, key, root: Path, paths, filename: str,
                      rows: list, failures: list) -> None:
    """Capture one settings set, hashed at both ends, or note that it is absent."""
    present = [line.strip() for line in
               run_text(ssh_argv(host, key, _probe_cmd(paths))).splitlines()
               if line.strip()]
    if not present:
        print("capture: %s: none of %s exists under /data; skipped"
              % (filename, " ".join(paths)))
        return
    target = root / filename
    written = stream_to_file(ssh_argv(host, key, _tar_cmd(present)), target)
    local = sha256_file(target)
    remote = _digest_word(run_text(ssh_argv(host, key, _tar_cmd(present, " | sha256sum"))))
    if remote != local:
        bad = target.with_name(target.name + ".MISMATCH")
        target.replace(bad)
        failures.append(filename)
        print("capture: %s MISMATCH (box %s, PC %s) -> %s"
              % (filename, remote or "no digest", local, bad.name))
        return
    rows.append({"name": filename, "kind": "settings", "bytes": written,
                 "sha256": local, "source": "tar|gzip -n:data/%s" % " ".join(present)})
    print("capture: %-18s %10d B  %s  ok" % (filename, written, local))


def _write_sums(root: Path) -> Path:
    lines = []
    for path in sorted(root.iterdir(), key=lambda item: item.name):
        if path.is_file() and path.name != SUMS_NAME:
            lines.append("%s  %s" % (sha256_file(path), path.name))
    target = root / SUMS_NAME
    with target.open("w", encoding="utf-8", newline="\n") as handle:
        handle.write("\n".join(lines) + "\n")
    return target


def capture(host: str, key, names, out_dir) -> int:
    """Read the named partitions and state into a new directory. Read-only."""
    root = _prepare_out(out_dir)
    if root is None:
        return 2
    rows: list[dict] = []
    failures: list[str] = []
    print("capture: %s@%s -> %s (%d partition(s): %s)"
          % (DEFAULT_USER, host, root, len(names), ",".join(names)))

    for name in names:
        device = PARTITIONS[name]
        # v5sha256 (AF_ALG, 116 MB/s) where the box has it: busybox sha256sum reads a
        # 128 MiB partition in 64 s, and eight of them made the capture 3.5 minutes
        remote = _digest_word(run_text(ssh_argv(host, key, DIGEST_CMD % (device, device))))
        if not remote:
            raise ProbeError("the box printed no sha256 for %s" % device)
        target = root / (name + ".img")
        written = stream_to_file(ssh_argv(host, key, "cat %s" % device), target)
        local = sha256_file(target)
        if local != remote:
            bad = target.with_name(target.name + ".MISMATCH")
            target.replace(bad)
            failures.append(name)
            print("capture: %s MISMATCH (box %s, PC %s) -> %s"
                  % (name, remote, local, bad.name))
            continue
        rows.append({"name": name, "kind": "partition", "bytes": written,
                     "sha256": local, "source": device})
        print("capture: %-18s %10d B  %s  ok" % (name, written, local))

    bootctrl_text, bootctrl_reader = read_bootctrl(host, key)
    written = _write_text_file(root / "bootctrl.txt", bootctrl_text)
    digest = sha256_file(root / "bootctrl.txt")
    rows.append({"name": "bootctrl.txt", "kind": "state", "bytes": written,
                 "sha256": digest,
                 "source": "/dev/mmcblk0p1[2060..2069] via %s" % bootctrl_reader})
    print("capture: %-18s %10d B  %s  ok" % ("bootctrl.txt", written, digest))

    state_command, state_label = state_commands(host, key)
    state_text = run_text(ssh_argv(host, key, state_command))
    state_text = ("capture_bootctrl=%s\ncapture_state=%s\n"
                  % (bootctrl_reader, state_label)) + state_text
    written = _write_text_file(root / "state.txt", state_text)
    digest = sha256_file(root / "state.txt")
    rows.append({"name": "state.txt", "kind": "state", "bytes": written,
                 "sha256": digest,
                 "source": "ssh: date/uname/cmdline/%s" % state_label})
    print("capture: %-18s %10d B  %s  ok" % ("state.txt", written, digest))

    identity_text = identity_record(run_text(ssh_argv(host, key, IDENTITY_CMD)))
    written = _write_text_file(root / "identity.txt", identity_text)
    digest = sha256_file(root / "identity.txt")
    rows.append({"name": "identity.txt", "kind": "state", "bytes": written,
                 "sha256": digest,
                 "source": "ssh: sha256 of cid or eth0 address, release file when present"})
    print("capture: %-18s %10d B  %s  ok" % ("identity.txt", written, digest))

    _capture_settings(host, key, root, SETTINGS_LEGACY_PATHS, "settings-v5.tgz", rows, failures)
    _capture_settings(host, key, root, SETTINGS_STOCK_PATHS, "settings-stock.tgz", rows, failures)

    if failures:
        print("capture: %d item(s) did not verify; %s is NOT written"
              % (len(failures), MANIFEST_NAME), file=sys.stderr)
        return 4
    write_manifest(root, rows)
    _write_sums(root)
    print("capture: %d rows verified; %s and %s written"
          % (len(rows), MANIFEST_NAME, SUMS_NAME))
    return 0


# --- verify ----------------------------------------------------------------

def _safe_member(root: Path, name: str) -> Path | None:
    """A file directly inside the backup directory, or None."""
    if not name or "/" in name or name in (".", ".."):
        return None
    path = root / name
    return path if path.is_file() else None


def _row_file(root: Path, row: dict) -> Path | None:
    """The file a manifest row describes: `<name>.img` for a partition."""
    name = row["name"] + ".img" if row["kind"] == "partition" else row["name"]
    return _safe_member(root, name)


def verify(dir_path) -> int:
    """Re-hash a backup directory on this host; no device is touched."""
    root = Path(dir_path)
    manifest = root / MANIFEST_NAME
    if not manifest.is_file():
        print("verify: no %s in %s; this is not a tripbackup capture"
              % (MANIFEST_NAME, root), file=sys.stderr)
        return 2
    sums = root / SUMS_NAME
    if not sums.is_file():
        print("verify: no %s in %s; the capture did not complete" % (SUMS_NAME, root),
              file=sys.stderr)
        return 4
    bad = 0
    for number, line in enumerate(sums.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip():
            continue
        words = line.split()
        if len(words) < 2 or not DIGEST_RE.match(words[0]):
            print("verify: %s line %d is malformed" % (SUMS_NAME, number), file=sys.stderr)
            bad += 1
            continue
        name = line.split(None, 1)[1].strip()
        path = _safe_member(root, name)
        if path is None:
            print("verify: %s: missing file %s" % (SUMS_NAME, name), file=sys.stderr)
            bad += 1
            continue
        if sha256_file(path) != words[0]:
            print("verify: %s: sha256 differs" % name, file=sys.stderr)
            bad += 1
    try:
        rows = parse_manifest(manifest.read_text(encoding="utf-8"))
    except ValueError as exc:
        print("verify: %s" % exc, file=sys.stderr)
        return 4
    for row in rows:
        path = _row_file(root, row)
        if path is None:
            print("verify: manifest: missing file for %s" % row["name"], file=sys.stderr)
            bad += 1
            continue
        if path.stat().st_size != row["bytes"]:
            print("verify: %s: %d bytes, manifest says %d"
                  % (path.name, path.stat().st_size, row["bytes"]), file=sys.stderr)
            bad += 1
        if sha256_file(path) != row["sha256"]:
            print("verify: %s: sha256 differs from the manifest" % path.name,
                  file=sys.stderr)
            bad += 1
    if bad:
        print("verify: %d disagreement(s); do not write from %s" % (bad, root),
              file=sys.stderr)
        return 4
    print("verify: %d manifest rows and every %s line agree" % (len(rows), SUMS_NAME))
    return 0


# --- restore-settings ------------------------------------------------------

def box_identity(host: str, key) -> str:
    """The box's current identity digest, computed as capture computes it."""
    return identity_record(run_text(ssh_argv(host, key, IDENTITY_CMD))).splitlines()[0]


def restore_settings(dir_path, target: str, host: str, key, yes: bool) -> int:
    """Put one settings archive back under /data, on the box it came from."""
    if not yes:
        print("restore-settings: refusing a device write without --yes",
              file=sys.stderr)
        return 2
    root = Path(dir_path)
    if not (root / MANIFEST_NAME).is_file():
        print("restore-settings: no %s in %s" % (MANIFEST_NAME, root), file=sys.stderr)
        return 2
    identity = root / "identity.txt"
    if not identity.is_file():
        print("restore-settings: no identity.txt in %s; capture wrote one"
              % root, file=sys.stderr)
        return 2
    filename = "settings-v5.tgz" if target == "v5" else "settings-stock.tgz"
    archive = root / filename
    if not archive.is_file():
        print("restore-settings: %s is not in %s" % (filename, root), file=sys.stderr)
        return 2
    want = sha256_file(archive)
    # identity.txt starts with the digest and may carry release metadata after
    # it; a capture written before that only has the digest.
    saved = identity_digest(identity.read_text(encoding="utf-8"))
    got = box_identity(host, key)
    if not saved or got != saved:
        print("restore-settings: this box's identity digest differs from the backup's.\n"
              "  A settings backup carries host keys and unit addresses and does not\n"
              "  move between boxes; nothing was changed.",
              file=sys.stderr)
        return 5

    staged = "%s/%s" % (STAGE_DIR, filename)
    print("restore-settings: %s -> %s:%s (sha256 %s)" % (archive, host, staged, want))
    try:
        run_text(ssh_argv(host, key, "mkdir -p %s" % STAGE_DIR))
        stream_upload(ssh_argv(host, key, "cat > %s" % staged), archive)
        on_box = _digest_word(run_text(ssh_argv(host, key, "sha256sum %s" % staged)))
        if on_box != want:
            print("restore-settings: the archive on the box hashes %s, not %s"
                  % (on_box or "nothing", want), file=sys.stderr)
            return 4
        run_text(ssh_argv(host, key, "tar xzf %s -C /data" % staged))
        listing = run_text(ssh_argv(host, key,
                                    "tar tzf %s | cut -d / -f 1 | sort -u" % staged))
        print("restore-settings: extracted under /data: %s"
              % " ".join(listing.split()))
    finally:
        try:
            run_text(ssh_argv(host, key, "rm -f %s" % staged))
        except (CommandError, OSError) as exc:
            print("restore-settings: could not remove %s: %s" % (staged, exc),
                  file=sys.stderr)
    print("restore-settings: OK (%s restored, staged copy removed)" % filename)
    return 0


# --- selftest --------------------------------------------------------------

def selftest() -> int:
    """Check the pure helpers with no ssh and no device."""
    checks = 0

    def ok(name: str, condition: bool) -> None:
        nonlocal checks
        if not condition:
            raise AssertionError(name)
        checks += 1

    ok("PARTITIONS order", list(PARTITIONS) ==
       ["p25", "p26", "p38", "p39", "p7", "p8", "p9", "p10"])
    ok("PARTITIONS paths", all(PARTITIONS[name] == "/dev/mmcblk0" + name
                               for name in PARTITIONS))
    ok("settings paths", SETTINGS_LEGACY_PATHS ==
       ("v5/etc", "v5/secrets", "v5/plugins", "v5/cfg", "v5/dropbear", "v5/storage.pin"))

    bootctrl = _hex_bytes("00000000  0f 00 01 00 00 0e 00 01  00 00  |..........|\n0000000a\n")
    ok("bootctrl bytes from a hex dump", bootctrl == bytes.fromhex("0f000100000e00010000"))
    ok("bootctrl is od-shaped", format_bootctrl(bootctrl) == " 0f 00 01 00 00 0e 00 01 00 00\n")

    argv = ssh_argv("192.0.2.10", "/tmp/agent-key", "sha256sum /dev/mmcblk0p25")
    ok("ssh argv ends with the command", argv[-1] == "sha256sum /dev/mmcblk0p25")
    ok("ssh argv names root@host", argv[-2] == "root@192.0.2.10")
    ok("ssh argv carries the key", argv[argv.index("-i") + 1] == "/tmp/agent-key")
    for option in ("IdentitiesOnly=yes", "PasswordAuthentication=no",
                   "KbdInteractiveAuthentication=no", "BatchMode=yes"):
        ok("ssh argv has %s" % option, option in argv)

    saved = os.environ.get("TRIPBACKUP_SSH")
    try:
        os.environ["TRIPBACKUP_SSH"] = '"/usr/bin/python3" "/tmp/fake ssh.py"'
        ok("TRIPBACKUP_SSH is a command line",
           ssh_program() == ["/usr/bin/python3", "/tmp/fake ssh.py"])
        os.environ["TRIPBACKUP_SSH"] = "ssh"
        ok("the default program", ssh_program() == ["ssh"])
    finally:
        if saved is None:
            os.environ.pop("TRIPBACKUP_SSH", None)
        else:
            os.environ["TRIPBACKUP_SSH"] = saved

    with tempfile.TemporaryDirectory() as td:
        base = Path(td)
        sample = base / "sample.bin"
        sample.write_bytes(b"abc")
        ok("sha256_file", sha256_file(sample) == hashlib.sha256(b"abc").hexdigest())

        # A 1024-byte extent in a 4096-byte partition: the padding is the point.
        extent = base / "extent.bin"
        extent.write_bytes(bytes(range(256)) * 4)
        materialised = base / "whole.bin"
        materialised.write_bytes(extent.read_bytes() + b"\0" * 3072)
        ok("padded_digest", padded_digest(extent, 4096) == sha256_file(materialised))
        try:
            padded_digest(extent, 512)
        except ValueError:
            checks += 1
        else:
            raise AssertionError("padded_digest accepted a file longer than its extent")

        rows = [{"name": "p25", "kind": "partition", "bytes": 4,
                 "sha256": "a" * 64, "source": "/dev/mmcblk0p25"},
                {"name": "state.txt", "kind": "state", "bytes": 7,
                 "sha256": "b" * 64, "source": "ssh"}]
        written = write_manifest(base, rows)
        ok("manifest round trip",
           parse_manifest(written.read_text(encoding="utf-8")) == rows)
        try:
            write_manifest(base, [dict(rows[0], source="a\tb")])
        except ValueError:
            checks += 1
        else:
            raise AssertionError("write_manifest accepted a tab inside a field")
        try:
            parse_manifest("name\tkind\tbytes\tsha256\n")
        except ValueError:
            checks += 1
        else:
            raise AssertionError("parse_manifest accepted a header with four columns")

        streamed = base / "streamed.bin"
        size = stream_to_file([sys.executable, "-c",
                               "import sys;sys.stdout.buffer.write(b'\\x00\\x01\\xff')"],
                              streamed)
        ok("stream_to_file is binary safe",
           size == 3 and streamed.read_bytes() == b"\x00\x01\xff")

    print("tripbackup selftest: ok (%d checks)" % checks)
    return 0


# --- command line ----------------------------------------------------------

def main(argv=None) -> int:
    try:  # a GBK console must never kill a live session (2026-11-09)
        sys.stdout.reconfigure(errors="replace")
        sys.stderr.reconfigure(errors="replace")
    except Exception:
        pass

    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--selftest", action="store_true",
                    help="check the pure helpers; no ssh")
    sub = ap.add_subparsers(dest="cmd")

    cap = sub.add_parser("capture", help="read a running V5 box into a new backup directory")
    cap.add_argument("--out", required=True, type=Path,
                     help="new or empty directory; a backup is never overwritten")
    cap.add_argument("--host", default=sshopts.HOST,
                     help="device address (default %s; usb0 is 169.254.9.1)" % sshopts.HOST)
    cap.add_argument("--key", default=str(sshopts.KEY),
                     help="private key (default %s, the agent key)" % sshopts.KEY)
    cap.add_argument("--parts", default="",
                     help="comma list of partitions (default all: %s)" % ",".join(PARTITIONS))

    ver = sub.add_parser("verify", help="re-hash a backup directory; no device")
    ver.add_argument("--dir", required=True, type=Path)

    res = sub.add_parser("restore-settings", help="put a settings archive back under /data")
    res.add_argument("--dir", required=True, type=Path, help="a verified capture directory")
    res.add_argument("--target", required=True, choices=("v5", "stock"),
                     help="which archive: settings-v5.tgz or settings-stock.tgz")
    res.add_argument("--host", required=True, help="device address")
    res.add_argument("--key", default=str(sshopts.KEY),
                     help="private key (default %s, the agent key)" % sshopts.KEY)
    res.add_argument("--yes", action="store_true", help="confirm the device write")

    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    if not args.cmd:
        ap.print_help()
        return 2

    try:
        if args.cmd == "capture":
            key = _require_key(args.key)
            if key is None:
                return 2
            try:
                names = _selected(args.parts)
            except ValueError as exc:
                print("capture: %s" % exc, file=sys.stderr)
                return 2
            return capture(args.host, key, names, args.out)
        if args.cmd == "verify":
            return verify(args.dir)
        key = _require_key(args.key)
        if key is None:
            return 2
        return restore_settings(args.dir, args.target, args.host, key, args.yes)
    except (CommandError, ProbeError, OSError, ValueError) as exc:
        print("tripbackup: %s" % exc, file=sys.stderr)
        return 3


def _require_key(value) -> Path | None:
    path = Path(value).expanduser()
    if not path.is_file():
        print("tripbackup: no key at %s (pass --key PATH; the agent key is %s)"
              % (path, sshopts.KEY), file=sys.stderr)
        return None
    return path


if __name__ == "__main__":
    raise SystemExit(main())
