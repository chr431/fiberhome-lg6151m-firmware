"""The kernel pstore filesystem is mounted before its records are read.

Measured 2026-11-25 after a deliberate RTNL-hold panic: the panic record was
in the ramoops zone (135,664 B, naming the mutex holder), the kernel had
recovered it, and /sys/fs/pstore was an empty directory because BusyBox init
never mounts the pstore filesystem. One mount made dmesg-ramoops-0 appear.
The image must mount it before the copy loop, or every "pstore is empty"
reading is false and R1.5 loses its evidence.

S05v5logd mounts a filesystem, so its mount is not run against the host's:
what runs here are the script's own lines - the mount attempt, the rotation
that keeps the previous ring - handed to `sh` with the commands they name
replaced by stubs in a mkdtemp venue. The order that a host cannot run (the
copy loop's glob into /sys/fs/pstore) is held by the order of the statements,
read from the script's words rather than searched in its text. The script run
whole - the archive and the panic budget - is tests/unit/test_pstore_archive.py.
"""
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _sh_structure import block, statements, with_head, with_words  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc/rc.d" / "S05v5logd"
SH = shutil.which("sh")
EPOCH = 1_700_000_000


@unittest.skipIf(SH is None, "no POSIX sh available")
class PstoreMountTest(unittest.TestCase):
    def setUp(self):
        self.text = SCRIPT.read_text(encoding="utf-8")
        self.steps = statements(self.text)
        self.base = Path(tempfile.mkdtemp(prefix="v5-pstore-test-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.bin = self.base / "bin"
        self.bin.mkdir()
        self.events = self.base / "events"

    def stub(self, name: str, body: str) -> None:
        """A command of the venue, found before the host's own."""
        path = self.bin / name
        path.write_text("#!/bin/sh\n" + body, encoding="utf-8", newline="\n")
        path.chmod(0o755)

    def recorded(self) -> list[str]:
        if not self.events.exists():
            return []
        return self.events.read_text(encoding="utf-8").splitlines()

    def run_fragment(self, body: str, path: str, **env: str) -> subprocess.CompletedProcess:
        base = {"PATH": path, "EVENTS": str(self.events)}
        base.update(env)
        return subprocess.run([SH, "-c", body], capture_output=True, text=True,
                              env=base, timeout=60)

    def test_shell_syntax(self):
        result = subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_mount_comes_before_the_records_are_read(self):
        mount = with_words(self.steps, "mount", "pstore")
        copy = with_head(self.steps, "cp")
        self.assertLess(mount.line, copy.line,
                        "the records are read before the filesystem is mounted")

    def test_the_mount_is_asked_for_once_and_never_costs_the_step(self):
        mount = with_words(self.steps, "mount", "pstore")
        self.stub("grep", 'exit "${GREP_RC:-0}"\n')
        self.stub("mount", 'printf "%s\\n" "$*" >> "$EVENTS"\nexit "${MOUNT_RC:-0}"\n')
        # The statement's paths are the script's defaults.
        body = "PSTORE=/sys/fs/pstore\nMOUNTS=/proc/mounts\n%s\n" % mount.text
        # The filesystem is already in /proc/mounts: asking again is a bug.
        mounted = self.run_fragment(body, str(self.bin), GREP_RC="0")
        self.assertEqual(mounted.returncode, 0, mounted.stderr)
        self.assertEqual(self.recorded(), [],
                         "a filesystem /proc/mounts already lists was mounted again")
        # Not mounted, and the mount itself fails: the step still succeeds.
        missing = self.run_fragment(body, str(self.bin), GREP_RC="1", MOUNT_RC="1")
        self.assertEqual(missing.returncode, 0,
                         "a pstore mount that cannot be made cost the step")
        self.assertEqual(self.recorded(), ["-n -t pstore pstore /sys/fs/pstore"])

    def test_the_previous_ring_is_kept_before_it_is_overwritten(self):
        klog = self.base / "dmesg.log"
        klog.write_text("the previous ring\n", encoding="utf-8", newline="\n")
        self.stub("dmesg", 'printf "the new ring\\n"\n')
        body = "klog=%s\n%s\n%s\n" % (
            shlex.quote(str(klog)),
            block(self.text, with_head(self.steps, "if", "klog")),
            with_head(self.steps, "dmesg").text)
        result = self.run_fragment(body, "%s:/usr/bin:/bin" % self.bin)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(klog.read_text(encoding="utf-8"), "the new ring\n")
        self.assertEqual((self.base / "dmesg.log.1").read_text(encoding="utf-8"),
                         "the previous ring\n")


if __name__ == "__main__":
    unittest.main()
