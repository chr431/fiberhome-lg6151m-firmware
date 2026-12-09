"""rcS's hang on request, run from the script's own statements.

The boot-stage watchdog (ADR-0050) is the net for a boot that hangs before
the supervisor starts, and the audit of 2026-12-02 asked for it to be drilled
on the box: a hang injected into a boot, the reset, the peer boot. A read-only
rootfs offers nowhere to inject one, so rcS has exactly one: a file under
/data/v5/run naming a number of boots that should block. It costs nothing
when the file is absent, and what it may cost when it is present is bounded
here - the block is sliced out of the script by anchor and run under `sh`
in a venue with the bootctrl partition as a file, the command line as a
file, and `sleep` and `sync` as stubs. Nothing is retyped.
"""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _sh_structure import block, statements, with_head  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc/init.d/rcS"
SH = shutil.which("sh")
REACHED = "reached-the-service-loop"
# bootctrl in /dev/mmcblk0p1 (ADR-0050): A at 2060..2062, B at 2065..2067.
P1_A_TRY, P1_B_TRY = 2061, 2066

RECORDING = 'printf "%s %s\\n" "${0##*/}" "$*" >> "$EVENTS"\nexit 0\n'


def top_level_block(script: str, *tokens: str) -> tuple[int, str]:
    """The top-level `if` whose header names every token: its line and text."""
    for step in statements(script):
        if step.head == "if" and not step.parents and all(t in step.words for t in tokens):
            return step.line, block(script, step)
    raise AssertionError("no top-level if with %s" % (tokens,))


@unittest.skipIf(SH is None, "no POSIX sh available")
class BootHangTests(unittest.TestCase):
    def setUp(self):
        self.script = SCRIPT.read_text(encoding="utf-8")
        self.line, self.text = top_level_block(self.script, '"$HANG"', "-f")
        self.base = Path(tempfile.mkdtemp(prefix="v5-boothang-"))
        self.addCleanup(shutil.rmtree, self.base, True)
        self.hang = self.base / "boot-hang"
        self.cmdline = self.base / "cmdline"
        self.p1 = self.base / "mmcblk0p1"
        self.log = self.base / "log"
        self.events = self.base / "events"
        self.bin = self.base / "bin"
        self.bin.mkdir()
        for name in ("sleep", "sync"):
            stub = self.bin / name
            stub.write_text("#!/bin/sh\n" + RECORDING, encoding="utf-8", newline="\n")
            stub.chmod(0o755)

    def boot(self, marker: str | None, slot: str | None, peer_try: int | None) -> subprocess.CompletedProcess:
        """One boot on `slot` (None: a command line without bootslot=), the
        peer's TRY as Preloader keeps it (None: no partition to read)."""
        if marker is None:
            self.hang.unlink(missing_ok=True)
        else:
            self.hang.write_text(marker, encoding="utf-8", newline="\n")
        self.cmdline.write_text(
            "console=ttyS0 root=/dev/mmcblk0p26" + ("" if slot is None else " bootslot=%s" % slot) + "\n",
            encoding="utf-8", newline="\n")
        if peer_try is None:
            self.p1.unlink(missing_ok=True)
        else:
            raw = bytearray(4096)
            raw[P1_A_TRY if slot == "b" else P1_B_TRY] = peer_try
            self.p1.write_bytes(bytes(raw))
        self.log.write_text("", encoding="utf-8")
        self.events.write_text("", encoding="utf-8")
        prelude = "HANG=%s\nlog() { printf '%%s\\n' \"$*\" >> %s; }\n" % (self.hang, self.log)
        env = {"PATH": "%s:/usr/bin:/bin" % self.bin, "EVENTS": str(self.events),
               "V5_CMDLINE": str(self.cmdline), "V5_P1": str(self.p1)}
        return subprocess.run([SH, "-c", prelude + self.text + "\necho " + REACHED],
                              capture_output=True, text=True, env=env, timeout=30)

    def asked(self) -> list[str]:
        """What the stubs were called for: the flush, then the block."""
        return [" ".join(line.split())
                for line in self.events.read_text(encoding="utf-8").splitlines()]

    def logged(self) -> str:
        return self.log.read_text(encoding="utf-8")

    # --- the shape -----------------------------------------------------------

    def test_shell_syntax(self):
        result = subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_block_sits_after_the_dog_is_armed_and_before_the_services(self):
        steps = statements(self.script)
        armed = with_head(steps, "/usr/sbin/v5wdog", "--boot-stage").line
        services = with_head(steps, "for", "/etc/rc.d/S*").line
        self.assertLess(armed, self.line, "a hang requested before the dog is armed is not reset")
        self.assertLess(self.line, services, "the services started before the request was read")

    # --- no request ----------------------------------------------------------

    def test_no_file_costs_nothing(self):
        done = self.boot(None, "a", 0)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(REACHED, done.stdout.strip())
        self.assertEqual(self.asked(), [])
        self.assertEqual(self.logged(), "")

    def test_a_file_that_is_not_a_number_of_boots_is_dropped(self):
        for marker in ("soon\n", "0\n", "\n", "-2\n"):
            done = self.boot(marker, "a", 0)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(REACHED, done.stdout.strip())
            self.assertFalse(self.hang.exists(), "a malformed request was kept: %r" % marker)
        self.assertEqual(self.asked(), [])
        self.assertIn("holds no number of boots", self.logged())

    # --- the request ---------------------------------------------------------

    def test_a_requested_boot_blocks_and_spends_one(self):
        done = self.boot("3\n", "a", 0)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.asked(), ["sync", "sleep 300"],
                         "the spent count is on the disk before the boot blocks")
        self.assertEqual(self.hang.read_text(encoding="utf-8"), "2\n")
        self.assertIn("hanging on request, 2 more after this one", self.logged())
        self.assertEqual(REACHED, done.stdout.strip(), "a sleep that ends lets the boot go on")

    def test_the_last_requested_boot_removes_the_file(self):
        self.boot("1\n", "b", 3)
        self.assertFalse(self.hang.exists())
        self.assertEqual(self.asked(), ["sync", "sleep 300"])

    def test_three_is_the_most_one_request_can_ask(self):
        """Preloader counts a slot's TRY before it judges it: 1, 2 and 3 boot,
        the fourth attempt is the peer's. Measured on the box, 2026-12-02,
        with a request of four - the fourth boot was already the peer's."""
        self.boot("99\n", "a", 0)
        self.assertEqual(self.hang.read_text(encoding="utf-8"), "2\n",
                         "three boots is what a slot has, not four")

    def test_the_peer_try_decides_from_the_slot(self):
        """On B the peer is A: its TRY is the one read."""
        self.boot("2\n", "b", 3)
        self.assertEqual(self.asked(), ["sync", "sleep 300"])

    # --- the bound -----------------------------------------------------------

    def test_a_fallback_boot_drops_the_request(self):
        """The peer at its TRY limit is the boot Preloader fell back from:
        this one must come up, whatever the file says."""
        done = self.boot("4\n", "a", 4)
        self.assertEqual(REACHED, done.stdout.strip())
        self.assertEqual(self.asked(), [])
        self.assertFalse(self.hang.exists(), "the request waited for the next return to the slot")
        self.assertIn("dropped", self.logged())

    def test_a_slot_that_cannot_be_named_does_not_hang(self):
        done = self.boot("4\n", None, 0)
        self.assertEqual(REACHED, done.stdout.strip())
        self.assertEqual(self.asked(), [])
        self.assertFalse(self.hang.exists())

    def test_a_bootctrl_that_cannot_be_read_does_not_hang(self):
        done = self.boot("4\n", "a", None)
        self.assertEqual(REACHED, done.stdout.strip())
        self.assertEqual(self.asked(), [])
        self.assertFalse(self.hang.exists())




if __name__ == "__main__":
    unittest.main()
