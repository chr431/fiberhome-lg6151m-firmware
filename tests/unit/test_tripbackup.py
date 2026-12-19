"""Host tests for tools/devkit/tripbackup.py - the round trip's backup, and its two refusals.

ADR-0051 makes the backup mandatory before any write, so this module has to be
right about three things that a device cannot cheaply prove: that a normal
capture reproduces every byte and writes a manifest a later `verify` accepts;
that one wrong digest fails the whole capture closed, with the bad file named
and no manifest claiming success; and that a settings restore refuses a box
whose identity digest differs from the backup's before it changes anything.

The venue is a directory from mkdtemp and a fake ssh. The fake is a Python
script named through TRIPBACKUP_SSH as a command line (`"<python>" "<script>"`),
which is the only form Windows can execute without an executable bit; it logs
every call's argv, answers by pattern from a JSON state file beside it, and a
flag in that file makes one partition's digest wrong. No system path is read
and nothing is written under the repository - the tool's own output goes to
the temporary directory too.

What each test catches, per R8:

* test_capture_writes_verified_backup - the bytes or the manifest stop
  matching the source; `verify` would accept a corrupt backup.
* test_capture_fails_closed_on_digest_mismatch - a truncating read or a
  renamed file is reported as success (the empty-file failure mode).
* test_verify_detects_a_flipped_byte - `verify` stops judging a file by its
  bytes, so a corrupted archive passes the gate that exists to stop it.
* test_restore_refuses_a_different_box - a settings set carrying another
  unit's host keys is extracted onto this box.
* test_restore_requires_yes - the device write loses its explicit consent.
* test_padded_digest_matches_materialised_zeros - a squashfs extent is
  compared against the wrong tail, so a correct partition reads as wrong.
"""
from __future__ import annotations

import base64
import contextlib
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEVKIT = ROOT / "tools" / "devkit"
if str(DEVKIT) not in sys.path:
    sys.path.insert(0, str(DEVKIT))

import tripbackup  # noqa: E402

TOOL = DEVKIT / "tripbackup.py"
HOST = "192.0.2.10"
# The four a round trip restores. The mcf twins go through the same code path
# and would only add process starts to the loop.
SLOT_PARTITIONS = ("p25", "p26", "p38", "p39")

FAKE_SSH = r'''#!/usr/bin/env python3
"""A stand-in for ssh: log the call, then answer by pattern from a JSON state."""
import base64
import hashlib
import json
import os
import sys


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as source:
        for block in iter(lambda: source.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def main():
    argv = sys.argv[1:]
    with open(os.environ["FAKE_SSH_LOG"], "a", encoding="utf-8", newline="\n") as log:
        log.write(json.dumps(argv) + "\n")
    with open(os.environ["FAKE_SSH_STATE"], encoding="utf-8") as source:
        state = json.load(source)
    cmd = argv[-1]
    remote = state["remote_dir"]

    if cmd.startswith("v5sha256 /dev/mmcblk0p") or cmd.startswith("sha256sum /dev/mmcblk0p"):
        # the fast hasher when the box has it, busybox otherwise: either way one digest per partition
        name = cmd.split()[-1].rsplit("mmcblk0", 1)[1]
        if name in state.get("wrong", []):
            print("0" * 64 + "  /dev/mmcblk0" + name)
            return 0
        print(sha256_file(state["parts"][name]) + "  /dev/mmcblk0" + name)
        return 0

    if cmd.startswith("cat /dev/mmcblk0p"):
        name = cmd.split()[-1].rsplit("mmcblk0", 1)[1]
        with open(state["parts"][name], "rb") as part:
            sys.stdout.buffer.write(part.read())
        sys.stdout.buffer.flush()
        return 0

    if cmd.startswith("for c in v5update v5slot "):
        sys.stdout.write("".join(name + "\n" for name in state.get("tools", [])))
        return 0

    if cmd.startswith("dd if=/dev/mmcblk0p1"):
        if "hexdump" in cmd:
            if not state.get("has_hexdump", True):
                sys.stderr.write("hexdump: not found\n")
                return 127
            sys.stdout.write(state["bootctrl_hexdump"])
        else:
            if not state.get("has_od", True):
                sys.stderr.write("od: not found\n")
                return 127
            sys.stdout.write(state["bootctrl_od"])
        return 0

    if cmd.startswith("date -u "):
        if "lg6151m-upgrade status" in cmd:
            sys.stdout.write(state["state_v6"])
        else:
            sys.stdout.write(state["state_v5"])
        return 0

    if cmd.startswith("if [ -r /sys/block/mmcblk0/device/cid ]"):
        sys.stdout.write(state.get(
            "identity_text", state["identity"] + "  /sys/block/mmcblk0/device/cid\n"))
        return 0

    if cmd.startswith("cd /data"):
        if "for p in " in cmd:
            requested = cmd.split("for p in ", 1)[1].split(";", 1)[0].split()
            present = [path for path in requested if path in state["present"]]
            sys.stdout.write("".join(path + "\n" for path in present))
            return 0
        if "tar cf - " in cmd:
            paths = cmd.split("tar cf - ", 1)[1].split("|", 1)[0].split()
            key = "settings_stock_b64" if paths == ["config"] else "settings_v5_b64"
            data = base64.b64decode(state[key])
            if cmd.endswith("| gzip -n | sha256sum"):
                print(hashlib.sha256(data).hexdigest() + "  -")
                return 0
            if cmd.endswith("| gzip -n"):
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
                return 0

    if cmd == "mkdir -p /data/v5/restore":
        return 0

    if cmd.startswith("cat > /data/v5/restore/"):
        name = cmd.rsplit("/", 1)[1]
        data = sys.stdin.buffer.read()
        with open(os.path.join(remote, name), "wb") as sink:
            sink.write(data)
        return 0

    if cmd.startswith("sha256sum /data/v5/restore/"):
        name = cmd.split()[-1].rsplit("/", 1)[1]
        print(sha256_file(os.path.join(remote, name)) + "  " + cmd.split()[-1])
        return 0

    if cmd.startswith("tar xzf /data/v5/restore/"):
        with open(os.path.join(remote, "extracted.stamp"), "w",
                  encoding="utf-8", newline="\n") as stamp:
            stamp.write(cmd + "\n")
        return 0

    if cmd.startswith("tar tzf /data/v5/restore/"):
        sys.stdout.write("".join(entry + "\n" for entry in state["archive_entries"]))
        return 0

    if cmd.startswith("rm -f /data/v5/restore/"):
        name = cmd.split()[-1].rsplit("/", 1)[1]
        path = os.path.join(remote, name)
        if os.path.exists(path):
            os.unlink(path)
        return 0

    sys.stderr.write("fake ssh: no answer for %r\n" % cmd)
    return 12


if __name__ == "__main__":
    raise SystemExit(main())
'''


class TripBackupTests(unittest.TestCase):
    def setUp(self):
        self.base = Path(tempfile.mkdtemp(prefix="tripbackup-"))
        self.addCleanup(shutil.rmtree, str(self.base), True)
        self.venue = self.base / "venue"
        self.venue.mkdir()
        self.remote = self.venue / "remote"
        self.remote.mkdir()
        parts_dir = self.venue / "parts"
        parts_dir.mkdir()
        self.parts = {}
        for index, name in enumerate(SLOT_PARTITIONS):
            data = hashlib.sha256(("part-" + name).encode()).digest() * (24 + index)
            path = parts_dir / (name + ".bin")
            path.write_bytes(data)
            self.parts[name] = str(path)
        self.settings_v5 = base64.b64encode(b"\x1f\x8b\x08\x00fake-v5-settings-stream").decode()
        self.settings_stock = base64.b64encode(b"\x1f\x8b\x08\x00fake-stock-settings").decode()
        self.identity = hashlib.sha256(b"unit-identity").hexdigest()
        self.calls = self.venue / "calls.log"
        self.state_path = self.venue / "state.json"
        self.fake = self.venue / "fake_ssh.py"
        self.fake.write_text(FAKE_SSH, encoding="utf-8", newline="\n")
        self.key = self.venue / "agent.ed25519"
        self.key.write_text("a placeholder the fake ssh never reads\n", encoding="utf-8")
        self.write_state()
        self.saved_env = {name: os.environ.get(name) for name in
                          ("TRIPBACKUP_SSH", "FAKE_SSH_LOG", "FAKE_SSH_STATE")}
        self.addCleanup(self.restore_env)
        # -S -E: the fake needs nothing from site; its start-up is the cost.
        os.environ["TRIPBACKUP_SSH"] = '"%s" -S -E "%s"' % (sys.executable, self.fake)
        os.environ["FAKE_SSH_LOG"] = str(self.calls)
        os.environ["FAKE_SSH_STATE"] = str(self.state_path)

    def restore_env(self):
        for name, value in self.saved_env.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value

    def write_state(self, **overrides):
        state = {
            "parts": dict(self.parts),
            "wrong": [],
            "present": ["v5/etc", "v5/cfg", "config"],
            "tools": ["v5update", "v5slot"],
            "bootctrl": " 0e 00 01 00 00 0f 00 00 00 00\n",
            "bootctrl_hexdump": " 0e 00 01 00 00 0f 00 00 00 00\n",
            "bootctrl_od": " 0e 00 01 00 00 0f 00 00 00 00\n",
            "state": "2026-12-03T00:00:00Z\nLinux v5 6.18.44\nroot=/dev/mmcblk0p26\n",
            "state_v5": "2026-12-03T00:00:00Z\nLinux v5 6.18.44\nroot=/dev/mmcblk0p26\n",
            "state_v6": ("2026-12-12T00:00:00Z\nLinux lg6151m 6.18.44 aarch64\n"
                         "root=/dev/mmcblk0p26\nrunning=6.0.0-alpha.3\n"),
            "identity": self.identity,
            "settings_v5_b64": self.settings_v5,
            "settings_stock_b64": self.settings_stock,
            "archive_entries": ["v5", "config"],
            "remote_dir": str(self.remote),
        }
        state.update(overrides)
        self.state_path.write_text(json.dumps(state), encoding="utf-8", newline="\n")

    def run_tool(self, *args):
        proc = subprocess.run([sys.executable, str(TOOL)] + [str(arg) for arg in args],
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, env=dict(os.environ))
        return (proc.returncode, proc.stdout.decode("utf-8", "replace"),
                proc.stderr.decode("utf-8", "replace"))

    def call(self, func, *args):
        """Run one tool function here, with its output captured: same return
        code as the command line, without another interpreter start."""
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = func(*args)
        return code, out.getvalue(), err.getvalue()

    def capture(self, out_dir, parts=None):
        return self.call(tripbackup.capture, HOST, self.key,
                         list(parts or self.parts), out_dir)

    def restore(self, out_dir, yes=False):
        return self.call(tripbackup.restore_settings, out_dir, "v5", HOST,
                         self.key, yes)

    def restore_cli(self, out_dir, *extra):
        return self.run_tool("restore-settings", "--dir", out_dir, "--target", "v5",
                             "--host", HOST, "--key", self.key, *extra)

    def logged_commands(self):
        if not self.calls.exists():
            return []
        return [json.loads(line)[-1] for line in
                self.calls.read_text(encoding="utf-8").splitlines() if line.strip()]

    # --- the normal path ----------------------------------------------------

    def test_capture_writes_verified_backup(self):
        out = self.base / "backup"
        code, _stdout, stderr = self.capture(out)
        self.assertEqual(code, 0, stderr)

        for name, source in self.parts.items():
            self.assertEqual((out / (name + ".img")).read_bytes(),
                             Path(source).read_bytes(), name)
        self.assertEqual(base64.b64decode(self.settings_v5),
                         (out / "settings-v5.tgz").read_bytes())
        self.assertEqual(base64.b64decode(self.settings_stock),
                         (out / "settings-stock.tgz").read_bytes())

        rows = tripbackup.parse_manifest(
            (out / "manifest.tsv").read_text(encoding="utf-8"))
        captured = [row["name"] for row in rows]
        for name in self.parts:
            self.assertIn(name, captured)
        for name in ("bootctrl.txt", "state.txt", "identity.txt",
                     "settings-v5.tgz", "settings-stock.tgz"):
            self.assertIn(name, captured)
        self.assertEqual(sum(1 for row in rows if row["kind"] == "partition"),
                         len(self.parts))
        # The identity is stored as a digest and never as the value it hashes.
        self.assertEqual((out / "identity.txt").read_text(encoding="utf-8").strip(),
                         self.identity)
        self.assertTrue((out / "SHA256SUMS").is_file())

        code, _stdout, stderr = self.call(tripbackup.verify, out)
        self.assertEqual(code, 0, stderr)

    def capture_without_partitions(self, out):
        return self.call(tripbackup.capture, HOST, self.key, [], out)

    def state_row(self, out):
        rows = tripbackup.parse_manifest(
            (out / "manifest.tsv").read_text(encoding="utf-8"))
        return next(row for row in rows if row["name"] == "state.txt")

    # --- a box that is not V5 ------------------------------------------------

    def test_bootctrl_prefers_hexdump_and_normalises_the_bytes(self):
        # V6's BusyBox has no od; hexdump prints the same ten bytes in another shape.
        self.write_state(has_od=False,
                         bootctrl_hexdump=" 0f 00 01 00 00 0e 00 01 00 00\n",
                         bootctrl_od=" ff ff ff ff ff ff ff ff ff ff\n")
        out = self.base / "hexdump"
        code, _stdout, stderr = self.capture_without_partitions(out)
        self.assertEqual(code, 0, stderr)
        self.assertEqual((out / "bootctrl.txt").read_text(encoding="utf-8"),
                         " 0f 00 01 00 00 0e 00 01 00 00\n")
        state = (out / "state.txt").read_text(encoding="utf-8")
        self.assertIn("capture_bootctrl=", state)
        self.assertIn("hexdump", state)

    def test_bootctrl_falls_back_to_od_when_hexdump_is_absent(self):
        self.write_state(has_hexdump=False,
                         bootctrl_hexdump=" 00 00 00 00 00 00 00 00 00 00\n",
                         bootctrl_od=" 0f 00 01 00 00 0e 00 01 00 00\n")
        out = self.base / "od"
        code, _stdout, stderr = self.capture_without_partitions(out)
        self.assertEqual(code, 0, stderr)
        self.assertEqual((out / "bootctrl.txt").read_text(encoding="utf-8"),
                         " 0f 00 01 00 00 0e 00 01 00 00\n")
        state = (out / "state.txt").read_text(encoding="utf-8")
        self.assertIn("capture_bootctrl=", state)
        self.assertIn("od -An -tx1", state)

    def test_state_records_the_legacy_command_pair(self):
        self.write_state(tools=["v5update", "v5slot"],
                         state_v5="2026-12-03T00:00:00Z\nLinux v5\npending=none\n")
        out = self.base / "state-v5"
        code, _stdout, stderr = self.capture_without_partitions(out)
        self.assertEqual(code, 0, stderr)
        state = (out / "state.txt").read_text(encoding="utf-8")
        self.assertIn("capture_state=v5update/v5slot", state)
        self.assertIn("pending=none", state)
        self.assertIn("v5update/v5slot", self.state_row(out)["source"])

    def test_state_falls_back_to_the_v6_command_pair(self):
        self.write_state(tools=["lg6151m-upgrade", "lg6151m-slot"],
                         state_v6=("2026-12-12T00:00:00Z\nLinux lg6151m\n"
                                   "running=6.0.0-alpha.3\n"))
        out = self.base / "state-v6"
        code, _stdout, stderr = self.capture_without_partitions(out)
        self.assertEqual(code, 0, stderr)
        state = (out / "state.txt").read_text(encoding="utf-8")
        self.assertIn("capture_state=lg6151m-upgrade/lg6151m-slot", state)
        self.assertIn("running=6.0.0-alpha.3", state)
        self.assertIn("lg6151m-upgrade/lg6151m-slot", self.state_row(out)["source"])

    def test_state_refuses_when_neither_command_pair_exists(self):
        self.write_state(tools=[])
        out = self.base / "state-none"
        with self.assertRaises(tripbackup.ProbeError):
            self.capture_without_partitions(out)
        self.assertFalse((out / "state.txt").exists())
        self.assertFalse((out / "manifest.tsv").exists())

    def test_identity_records_whichever_release_file_exists(self):
        for release in ("/etc/v5-release", "/etc/lg6151m-release"):
            with self.subTest(release=release):
                digest = hashlib.sha256(release.encode()).hexdigest()
                self.write_state(identity=digest, identity_text=(
                    digest + "  /sys/block/mmcblk0/device/cid\n"
                    "release=" + release + "\n"
                    "release_sha256=" + "b" * 64 + "\n"))
                out = self.base / ("identity-" + release.rsplit("/", 1)[1])
                code, _stdout, stderr = self.capture_without_partitions(out)
                self.assertEqual(code, 0, stderr)
                lines = (out / "identity.txt").read_text(encoding="utf-8").splitlines()
                self.assertEqual(lines[0], digest)
                self.assertIn("release=" + release, lines)
                self.assertIn("release_sha256=" + "b" * 64, lines)

    def test_identity_records_that_no_release_file_exists(self):
        self.write_state(identity_text=(
            self.identity + "  /sys/block/mmcblk0/device/cid\nrelease=none\n"))
        out = self.base / "identity-none"
        code, _stdout, stderr = self.capture_without_partitions(out)
        self.assertEqual(code, 0, stderr)
        lines = (out / "identity.txt").read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines[0], self.identity)
        self.assertIn("release=none", lines)

    def test_restore_accepts_identity_with_release_metadata(self):
        self.write_state(identity_text=(
            self.identity + "  /sys/block/mmcblk0/device/cid\n"
            "release=/etc/lg6151m-release\nrelease_sha256=" + "b" * 64 + "\n"))
        out = self.base / "restore-identity"
        code, _stdout, stderr = self.capture_without_partitions(out)
        self.assertEqual(code, 0, stderr)
        code, _stdout, stderr = self.restore(out, yes=True)
        self.assertEqual(code, 0, stderr)

    # --- the refusals -------------------------------------------------------

    def test_capture_fails_closed_on_digest_mismatch(self):
        self.write_state(wrong=["p26"])
        out = self.base / "bad"
        code, _stdout, stderr = self.capture(out, ("p25", "p26"))
        self.assertEqual(code, 4, stderr)
        self.assertTrue((out / "p26.img.MISMATCH").is_file())
        self.assertFalse((out / "p26.img").exists())
        # The loop finished: the partitions before the bad one are on disk.
        self.assertTrue((out / "p25.img").is_file())
        # No manifest and no sums: a failed capture cannot read as a success.
        self.assertFalse((out / "manifest.tsv").exists())
        self.assertFalse((out / "SHA256SUMS").exists())

    def test_verify_detects_a_flipped_byte(self):
        out = self.base / "backup"
        self.assertEqual(self.capture(out)[0], 0)
        target = out / "p26.img"
        flipped = bytearray(target.read_bytes())
        flipped[0] ^= 0xFF
        target.write_bytes(bytes(flipped))
        code, _stdout, stderr = self.call(tripbackup.verify, out)
        self.assertEqual(code, 4, stderr)

    def test_restore_refuses_a_different_box(self):
        out = self.base / "backup"
        self.assertEqual(self.capture(out)[0], 0)
        self.calls.unlink()
        self.write_state(identity="f" * 64)
        code, _stdout, stderr = self.restore(out, yes=True)
        self.assertEqual(code, 5, stderr)
        commands = self.logged_commands()
        # It did reach the box to read its identity, and changed nothing there.
        self.assertTrue(any(cmd.startswith("if [ -r /sys") for cmd in commands))
        self.assertFalse(any(cmd.startswith("tar x") for cmd in commands))
        self.assertFalse(any(cmd.startswith("cat >") for cmd in commands))
        self.assertFalse(any(cmd.startswith("mkdir") for cmd in commands))
        self.assertFalse((self.remote / "settings-v5.tgz").exists())

    def test_restore_requires_yes(self):
        out = self.base / "backup"
        self.assertEqual(self.capture(out)[0], 0)
        self.calls.unlink()
        code, _stdout, stderr = self.restore(out)
        self.assertEqual(code, 2, stderr)
        self.assertFalse(self.logged_commands())
        # ... and the command line says the same.
        code, _stdout, stderr = self.restore_cli(out)
        self.assertEqual(code, 2, stderr)
        self.assertFalse(self.logged_commands())

    # --- the pure helper ----------------------------------------------------

    def test_padded_digest_matches_materialised_zeros(self):
        data = bytes(range(256)) * 8
        extent = self.base / "extent.bin"
        extent.write_bytes(data)
        whole = self.base / "whole.bin"
        whole.write_bytes(data + b"\0" * (8192 - len(data)))
        self.assertEqual(tripbackup.padded_digest(extent, 8192),
                         tripbackup.sha256_file(whole))
        self.assertEqual(tripbackup.padded_digest(extent, len(data)),
                         hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    unittest.main()
