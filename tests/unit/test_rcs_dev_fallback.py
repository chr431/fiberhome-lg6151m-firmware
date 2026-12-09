"""rcS /dev robustness: the boot must survive a kernel without devtmpfs.

Measured 2026-11-13: LK handed over a kernel that does not register devtmpfs,
/dev stayed empty, /dev/mmcblk0p46 never appeared, /data was never mounted and
the box came up with no PTY, no urandom and no SSH - it looked like a broken
image. mdev reads /sys and repopulates /dev from the kernel's own device tree,
so the same wrong-kernel boot still reaches SSH and says so in the boot log.

rcS mounts /proc, /sys and /dev, so it is not run whole on a workstation. What
runs here is the script's own guard around `mdev` under `sh`, with `mdev` a stub
that records instead of repopulating /dev, and the log line that reports /dev's
state; the order of the early mounts is read from the statements, not searched
in the text, so a re-indented or re-spelled rcS reads the same.
"""
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _sh_structure import (block, guarded_by_absent_device, statements,  # noqa: E402
                           with_head, with_words)

REPO = Path(__file__).resolve().parents[2]
RCS = REPO / "rootfs" / "etc" / "init.d" / "rcS"
SH = shutil.which("sh")


@unittest.skipIf(SH is None, "no POSIX sh available")
class RcsDevFallbackTest(unittest.TestCase):
    def setUp(self):
        self.text = RCS.read_text(encoding="utf-8")
        self.steps = statements(self.text)
        self.base = Path(tempfile.mkdtemp(prefix="v5-rcs-test-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.bin = self.base / "bin"
        self.bin.mkdir()
        self.events = self.base / "events"

    def stub(self, name: str, body: str = "") -> None:
        """A command of the venue, found before the host's own."""
        path = self.bin / name
        path.write_text("#!/bin/sh\n" + body, encoding="utf-8", newline="\n")
        path.chmod(0o755)

    def run_fragment(self, body: str, path: str) -> subprocess.CompletedProcess:
        return subprocess.run([SH, "-c", body], capture_output=True, text=True,
                              env={"PATH": path, "EVENTS": str(self.events)}, timeout=60)

    def test_shell_syntax(self):
        result = subprocess.run([SH, "-n", str(RCS)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_sysfs_and_devtmpfs_are_mounted_before_mdev(self):
        """mdev reads /sys and fills an empty /dev: both must be there first."""
        mdev = with_words(self.steps, "mdev", "-s")
        for filesystem in ("sysfs", "devtmpfs"):
            with self.subTest(filesystem=filesystem):
                attempt = with_words(self.steps, "mount", filesystem)
                self.assertLess(attempt.line, mdev.line,
                                "%s is mounted after /dev is repopulated" % filesystem)

    def test_mdev_only_runs_when_the_kernel_registered_no_dev(self):
        """Never repopulate a real devtmpfs: mdev would shadow the kernel's nodes."""
        mdev = with_words(self.steps, "mdev", "-s")
        self.assertTrue(guarded_by_absent_device(mdev, "/dev/null"),
                        "mdev would run against a /dev the kernel already filled")

    def test_a_working_dev_is_left_alone(self):
        """Run the guard: on a host whose /dev/null exists, the fallback does nothing."""
        self.stub("mdev", 'printf "mdev %s\\n" "$*" >> "$EVENTS"\n')
        mdev = with_words(self.steps, "mdev", "-s")
        result = self.run_fragment(block(self.text, mdev.parents[-1]), str(self.bin))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.events.exists(), "mdev repopulated a working /dev")

    def test_the_boot_log_records_the_dev_state(self):
        """The log line is run: it asks /dev, and this host's /dev answers."""
        line = with_head(self.steps, "log", "dev=")
        body = "V5_LOG=%s\n%s\n%s\n" % (
            shlex.quote(str(self.events)),
            block(self.text, with_head(self.steps, "log()")),
            line.text)
        result = self.run_fragment(body, "%s:/usr/bin:/bin" % self.bin)
        self.assertEqual(result.returncode, 0, result.stderr)
        logged = self.events.read_text(encoding="utf-8")
        self.assertIn("dev=ok", logged,
                      "the boot log does not say whether /dev was populated")


if __name__ == "__main__":
    unittest.main()
