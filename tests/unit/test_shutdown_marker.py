"""The inittab shutdown action: a word that the stop was asked for.

The boot after a stop is the only one that can say how the box went down,
and until 2026-12-05 it had nothing to read: init's table unmounted and said
nothing, a panic, a power cut and an operator's reboot all left the same
silence. The action init runs for ::shutdown leaves a marker on /data, then
does what the table used to do itself (umount -a -r). S05v5logd reads the
marker on the next boot (tests/unit/test_pstore_archive.py runs that end,
with the marker the real script wrote).

What must hold, and is tested here - on whatever command the table names,
never on how it is spelled:
  - the table runs one thing for ::shutdown, and it is a file the tree has;
  - run, it writes the marker whole (or not at all) and names the boot that
    asked; then it unmounts, and the unmount's answer is its own;
  - a /data that cannot hold the marker does not stop the unmount behind it;
  - the layered image carries that file: a new one reaches the box only when
    the build names it (rootfs_release.overlay_files).
"""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
INITTAB = REPO / "rootfs" / "etc" / "inittab"
SH = shutil.which("sh")
BOOT_ID = "33333333-3333-4333-8333-333333333333"
# The stubs answer as the caller asks (STUB_RC) and say what they were asked.
RECORDING = 'printf "%s %s\\n" "${0##*/}" "$*" >> "$EVENTS"\nexit "${STUB_RC:-0}"\n'


def actions(table: str, kind: str) -> list[str]:
    """The commands the table runs for one action kind, in order."""
    out = []
    for line in table.splitlines():
        line = line.strip()
        if line.startswith("#") or not line.startswith("::%s:" % kind):
            continue
        out.append(line.split("::%s:" % kind, 1)[1].strip())
    return out


def shutdown_script() -> Path:
    """The file the table's one shutdown action runs, as the image holds it."""
    commands = actions(INITTAB.read_text(encoding="utf-8"), "shutdown")
    if len(commands) != 1:
        raise AssertionError("inittab runs %d actions for ::shutdown: %s" % (len(commands), commands))
    path = commands[0].split()[0]
    if not path.startswith("/"):
        raise AssertionError("::shutdown runs an applet by name, %r: the marker needs a script" % path)
    script = REPO / "rootfs" / path.lstrip("/")
    if not script.is_file():
        raise AssertionError("::shutdown runs %s, which the tree does not carry" % path)
    return script


class ShutdownActionTests(unittest.TestCase):
    def setUp(self):
        self.script = shutdown_script()
        self.base = Path(tempfile.mkdtemp(prefix="v5-shutdown-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.bin = self.base / "bin"
        self.bin.mkdir()
        self.events = self.base / "events"
        self.data_run = self.base / "data/v5/run"
        self.marker = self.data_run / "reboot.requested"
        self.boot_id = self.base / "boot_id"
        self.boot_id.write_text(BOOT_ID + "\n", encoding="utf-8")
        self.uptime = self.base / "uptime"
        self.uptime.write_text("3838.67 100.0\n", encoding="utf-8")
        for name in ("umount", "sync"):
            path = self.bin / name
            path.write_text("#!/bin/sh\n" + RECORDING, encoding="utf-8", newline="\n")
            path.chmod(0o755)

    def run_shutdown(self, rc: int = 0) -> subprocess.CompletedProcess:
        env = {
            "PATH": "%s:/usr/bin:/bin" % self.bin,
            "EVENTS": str(self.events),
            "STUB_RC": str(rc),
            "V5_DATA_RUN": str(self.data_run),
            "V5_REBOOT_REQUESTED": str(self.marker),
            "V5_UMOUNT": str(self.bin / "umount"),
            "V5_BOOT_ID": str(self.boot_id),
            "V5_UPTIME": str(self.uptime),
        }
        return subprocess.run([SH, str(self.script)], capture_output=True, text=True, env=env,
                              timeout=30)

    def recorded(self) -> list[str]:
        if not self.events.exists():
            return []
        return [" ".join(line.split()) for line in
                self.events.read_text(encoding="utf-8").splitlines()]

    def test_the_marker_is_written_whole_and_names_the_boot_that_asked(self):
        result = self.run_shutdown()
        self.assertEqual((result.returncode, result.stderr), (0, ""), result.stderr)
        fields = dict(line.split("=", 1) for line in
                      self.marker.read_text(encoding="utf-8").splitlines())
        self.assertEqual(fields.get("boot_id"), BOOT_ID)
        self.assertEqual(fields.get("uptime_s"), "3838")
        self.assertEqual(sorted(p.name for p in self.data_run.iterdir()), ["reboot.requested"],
                         "a half-written marker was left behind")

    def test_the_unmount_runs_and_its_answer_is_the_scripts(self):
        result = self.run_shutdown(rc=3)
        self.assertEqual(result.returncode, 3, "init is told what the unmount was told")
        self.assertEqual(self.recorded()[-1], "umount -a -r")

    def test_a_data_that_cannot_hold_the_marker_does_not_stop_the_unmount(self):
        """The rootfs is read-only and /data is the only place the marker can
        live: unmounted, read-only or full, the box must still go down."""
        (self.base / "data").write_text("a file where /data should be\n", encoding="utf-8")
        result = self.run_shutdown()
        self.assertEqual((result.returncode, result.stderr), (0, ""), result.stderr)
        self.assertEqual(self.recorded()[-1], "umount -a -r")
        self.assertFalse(self.marker.exists())


if SH is None:
    del ShutdownActionTests  # no venue: nothing to run, and nothing skipped silently


class ShutdownImageTests(unittest.TestCase):
    def test_the_layered_image_carries_the_shutdown_action(self):
        """A tracked file reaches the box only when the build names it
        (rootfs_release.overlay_files): rcS was not, once, and the image kept
        the base's stale copy - and a table pointing at a script the layer
        does not carry would unmount nothing."""
        script = shutdown_script()
        sys.path.insert(0, str(REPO / "tools" / "build"))
        import rootfs_release as rr

        calls = []
        real = rr.copy_file
        rr.copy_file = lambda src, dst, mode=None: calls.append((Path(src), Path(dst), mode))
        tmp = tempfile.TemporaryDirectory()
        try:
            rr.overlay_files(Path(tmp.name) / "image", REPO)
        finally:
            rr.copy_file = real
            tmp.cleanup()
        installed = [mode for src, _, mode in calls if src == script]
        self.assertEqual(installed, [0o755], "the image does not carry %s as an executable"
                         % script.relative_to(REPO))


if __name__ == "__main__":
    unittest.main()
