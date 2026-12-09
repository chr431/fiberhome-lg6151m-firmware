#!/usr/bin/env python3
"""Host-only tests for lk_console's BREAK / SysRq reset path and its raw-shell /dev.

The path exists because a wedge with no shell has no other software exit: the
board's console is the only channel left, and a BREAK is the one thing that
reaches the kernel when nothing in user space is reading the port (2026-11-14).
The environment half exists because the raw shell is judged by what it can do
afterwards: `prepare()` has to leave a /dev that carries a background job on a
kernel with no devtmpfs, and has to say so when it cannot (2026-12-04).
"""
from __future__ import annotations

import sys
import unittest
import unittest.mock
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import lk_console  # noqa: E402


class FakeSerial:
    """Records what the driver actually did, in order."""

    def __init__(self):
        self.calls = []

    def send_break(self, duration):
        self.calls.append(("break", duration))

    def write(self, data):
        self.calls.append(("write", bytes(data)))
        return len(data)

    def flush(self):
        self.calls.append(("flush", None))

    def read(self, _n):
        return b""

    def close(self):
        pass


class FakeLog:
    def __init__(self):
        self.data = []

    def write(self, data):
        self.data.append(bytes(data))

    def flush(self):
        pass

    def close(self):
        pass


def make_console():
    con = object.__new__(lk_console.Console)  # no port, no pyserial
    con.s = FakeSerial()
    con.log = FakeLog()
    con.buf = bytearray()
    return con


class CheckSysrqKey(unittest.TestCase):
    def test_accepts_one_printable_byte(self):
        self.assertEqual(lk_console.check_sysrq_key(b"b"), b"b")
        self.assertEqual(lk_console.check_sysrq_key(b"h"), b"h")

    def test_refuses_empty_and_long(self):
        for bad in (b"", b"bb", "b", b"\x00", b"\xff"):
            with self.assertRaises(ValueError):
                lk_console.check_sysrq_key(bad)

    def test_reboot_key_is_b(self):
        self.assertEqual(lk_console.SYSRQ_REBOOT, b"b")


class ResetSequence(unittest.TestCase):
    def test_send_break_holds_the_line_for_the_requested_time(self):
        con = make_console()
        con.send_break(250)
        self.assertEqual(con.s.calls[0], ("break", 0.25))

    def test_send_break_refuses_a_zero_length(self):
        con = make_console()
        with self.assertRaises(ValueError):
            con.send_break(0)

    def test_sysrq_sends_the_break_before_the_key(self):
        con = make_console()
        con.sysrq(b"b", gap=0)
        kinds = [c[0] for c in con.s.calls]
        self.assertEqual(kinds[0], "break")
        wrote = [c[1] for c in con.s.calls if c[0] == "write"]
        self.assertEqual(wrote, [b"b"])

    def test_sysrq_refuses_a_multi_byte_key_on_the_wire(self):
        con = make_console()
        with self.assertRaises(ValueError):
            con.sysrq(b"bb", gap=0)
        self.assertEqual(con.s.calls, [])

    def test_reset_is_sysrq_reboot(self):
        con = make_console()
        con.reset(settle=0)
        kinds = [c[0] for c in con.s.calls]
        self.assertIn("break", kinds)
        self.assertEqual([c[1] for c in con.s.calls if c[0] == "write"], [b"b"])

    def test_the_break_and_the_key_are_in_the_console_log(self):
        con = make_console()
        con.sysrq(b"b", gap=0)
        text = b"".join(con.log.data)
        self.assertIn(b"BREAK", text)
        self.assertIn(b"SYSRQ b", text)


class Resume(unittest.TestCase):
    """A raw shell is recognised by what its answer to Enter ends with.

    The busybox line editor asks the terminal where the cursor is right after
    it prints a prompt (ESC [ 6 n), so a live shell answers a resume probe with
    "~ # ESC[6n". Measured 2026-11-29 (lk-write-20261129-225404.raw): every
    --resume was refused on that answer while the shell was answering all along.
    """

    def answer(self, text: bytes) -> bool:
        con = make_console()
        pending = [text]

        def read(_n):
            chunk, pending[0] = pending[0], b""
            return chunk

        con.s.read = read
        con.s.reset_input_buffer = lambda: None
        return con.resume(wait=0.05)

    def test_a_prompt_ends_the_answer(self):
        self.assertTrue(self.answer(b"\r\n/ # "))
        self.assertTrue(self.answer(b"leftover\r\n~ # "))

    def test_the_cursor_query_behind_the_prompt_is_still_a_prompt(self):
        self.assertTrue(self.answer(b"\r\n~ # \x1b[6n"))

    def test_output_after_the_prompt_is_not_a_live_shell(self):
        self.assertFalse(self.answer(b"\r\n~ # busybox: ugly\n"))
        self.assertFalse(self.answer(b"Run /bin/sh as init process\n"))
        self.assertFalse(self.answer(b""))


class RawShellSerial(FakeSerial):
    """A raw shell on a given kernel, answering each command line as the box did.

    The answer is the echoed line and then the marker the command asks for.
    `devtmpfs=True` is our kernel: /dev takes devtmpfs, which fills it by
    itself. `devtmpfs=False` is the vendor kernel: /dev is a directory of the
    read-only rootfs until a tmpfs is mounted on it, and every mknod fails
    before that (NUL_1, ZER_1, MDEV_255 in the four sessions of 2026-12-04).
    `tmpfs=False` too leaves nothing that can carry /dev.
    """

    def __init__(self, devtmpfs: bool, tmpfs: bool = True):
        super().__init__()
        self.has_devtmpfs, self.has_tmpfs = devtmpfs, tmpfs
        self.commands: list[str] = []
        self.typed = bytearray()
        self.answer = b""
        self.dev_mounted = False
        self.nodes: set[str] = set()

    def reset_input_buffer(self):
        pass

    def write(self, data):
        super().write(data)
        self.typed.extend(data)
        if self.typed.endswith(b"\n"):
            line = self.typed[:-1].decode()
            self.commands.append(line)
            self.answer = line.encode() + b"\r\n" + self.reply(line) + b"\r\n"
            self.typed = bytearray()

    def read(self, _n):
        out, self.answer = self.answer, b""
        return out

    def reply(self, line: str) -> bytes:
        if "grep -q ' /dev ' /proc/mounts" in line:
            return b"DEVM_0" if self.dev_mounted else b"DEVM_1"
        if "mount -t devtmpfs" in line:
            if not self.has_devtmpfs:
                return b"MDEV_255"
            self.dev_mounted = True
            self.nodes = {"null", "zero", "console", "ttyS0"}
            return b"MDEV_0"
        if "mount -t tmpfs tmpfs /dev" in line:
            if not self.has_tmpfs:
                return b"TDEV_255"
            self.dev_mounted, self.nodes = True, set()
            return b"TDEV_0"
        if line.startswith("mknod /dev/"):
            if not self.dev_mounted:
                return b"MNOD_1"
            self.nodes.update(part.split("/dev/")[1].split(" ")[0]
                              for part in line.split("; ") if part.startswith("mknod /dev/"))
            return b"MNOD_0"
        if "echo BG_DONE ) &" in line:
            # busybox gives a background job /dev/null for its stdin, and kills
            # the job when it cannot
            after = b"BG_DONE" if "null" in self.nodes else b"sh: can't open /dev/null"
            return b"BGED_4312\r\n" + after
        return b"SYSFS_0" if "sysfs" in line else b""


class Prepare(unittest.TestCase):
    """What `prepare()` leaves behind, judged by what the shell can do next."""

    def console(self, **kernel):
        con = make_console()
        con.s = RawShellSerial(**kernel)
        con.s.reset_input_buffer = lambda: None
        clock = [0.0]

        def now():  # the drains end after a few reads, not after their seconds
            clock[0] += 0.5
            return clock[0]

        for patched in (unittest.mock.patch.object(lk_console.time, "time", now),
                        unittest.mock.patch.object(lk_console.time, "sleep", lambda _s: None)):
            patched.start()
            self.addCleanup(patched.stop)
        return con

    def test_a_kernel_without_devtmpfs_gets_a_dev_that_carries_a_background_job(self):
        """The vendor kernel: /dev is read-only until a tmpfs goes on it, so the
        tmpfs comes first and the nodes after it, and a job then runs. Before
        2026-12-04 the mknods ran on the read-only rootfs, the devtmpfs mount
        failed, and `prepare()` said nothing."""
        con = self.console(devtmpfs=False)
        self.assertTrue(con.prepare())
        commands = con.s.commands
        tmpfs = commands.index("mount -t tmpfs tmpfs /dev; echo TDEV_$?")
        first_node = next(i for i, c in enumerate(commands) if c.startswith("mknod /dev/"))
        self.assertLess(tmpfs, first_node)
        for node in ("null", "zero", "console", "ttyS0"):
            self.assertIn(node, con.s.nodes)

    def test_a_kernel_with_devtmpfs_keeps_it(self):
        con = self.console(devtmpfs=True)
        self.assertTrue(con.prepare())
        self.assertNotIn("mount -t tmpfs tmpfs /dev; echo TDEV_$?", con.s.commands)
        self.assertIn("mount -t devtmpfs devtmpfs /dev; echo MDEV_$?", con.s.commands)

    def test_a_dev_nothing_can_mount_is_reported(self):
        """Two mounts that both fail leave no /dev/null: `prepare()` tries the
        job, sees it die, and says so, instead of handing on a shell whose
        every background job dies without a word."""
        con = self.console(devtmpfs=False, tmpfs=False)
        self.assertFalse(con.prepare())
        self.assertTrue([c for c in con.s.commands if "echo BG_DONE ) &" in c], con.s.commands)

    def test_a_second_prepare_does_not_stack_another_filesystem_on_dev(self):
        con = self.console(devtmpfs=False)
        self.assertTrue(con.prepare())
        con.s.commands.clear()
        self.assertTrue(con.prepare())
        again = con.s.commands
        self.assertFalse([c for c in again if c.startswith("mount -t ") and c.rstrip().endswith("/dev; echo MDEV_$?")], again)
        self.assertFalse([c for c in again if c.startswith("mount -t tmpfs tmpfs /dev")], again)
        self.assertFalse([c for c in again if c.startswith("mknod /dev/")], again)

    def test_the_job_proof_is_not_fooled_by_the_echo_of_its_own_command(self):
        """The echoed command line carries both marker names; only the job's
        own lines count."""
        con = self.console(devtmpfs=False)
        self.assertFalse(con.background_job_runs())   # nothing mounted yet: the job is killed
        con.prepare()
        con.s.commands.clear()
        self.assertTrue(con.background_job_runs())


if __name__ == "__main__":
    unittest.main()
