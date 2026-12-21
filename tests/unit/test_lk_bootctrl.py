import pytest

pytestmark = pytest.mark.docs

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "devkit"))

import lk_bootctrl as lk  # noqa: E402
import lk_console  # noqa: E402


class LKBootctrlTransportTests(unittest.TestCase):
    def test_the_transport_is_lk_console_not_a_copy(self):
        # Audit W7b: the copy lacked lk_console's SHELL_PROBE poke loop and
        # its per-token kcmdline verification. One implementation, not two.
        self.assertTrue(issubclass(lk.Link, lk_console.Console))
        self.assertIs(lk.Link.enter_raw_shell, lk_console.Console.enter_raw_shell)
        self.assertIs(lk.Link.trap, lk_console.Console.trap)
        self.assertIs(lk.Link.raw, lk_console.Console.raw)
        self.assertIs(lk.Link.drain, lk_console.Console.drain)


class LKBootctrlTests(unittest.TestCase):
    def test_slot_bytes(self):
        self.assertEqual(lk.bootctrl_bytes("a").hex(), "0f000100000e00010000")
        self.assertEqual(lk.bootctrl_bytes("b").hex(), "00000100000e00010000")

    def test_octal_escape(self):
        self.assertEqual(lk.octal_escape(b"\x0f\x00\x01"), "\\017\\000\\001")

    def test_parse_hexdump_double_space(self):
        text = "00000000  0f 00 01 00 00 0e 00 01  00 00  |..........|"
        self.assertEqual(lk.parse_hexdump(text), lk.bootctrl_bytes("a"))

    def test_parse_hexdump_glued_to_dd_copied_line(self):
        # busybox dd ends its summary with "copied, " and no newline, so the
        # first hexdump row lands mid-line (measured 2026-11-16, slot-B
        # return). The relaxed pattern must still read it, and must not read
        # an md5 line instead.
        crlf = "\r\n"
        text = crlf.join([
            "10+0 records in",
            "10+0 records out",
            "10 bytes (10B) copied, 00000000  00 00 01 00 00 0f 00 01  00 00"
            "                    |..........|",
            "0000000a",
            "0.002369 seconds, 4.1KB/s",
            "0135767f1da6f3a96cf2c5e342d43d37",
            "",
        ])
        self.assertEqual(lk.parse_hexdump(text), bytes.fromhex("00000100000f00010000"))

    def test_write_command_targets_p1(self):
        cmd = lk.write_command("/dev/mmcblk0p1", lk.bootctrl_bytes("a"))
        self.assertIn("of=/dev/mmcblk0p1", cmd)
        self.assertIn("seek=2060", cmd)
        self.assertIn("count=10", cmd)

    def test_raw_device_write_rejected(self):
        with self.assertRaises(ValueError):
            lk.assert_safe_command("dd of=/dev/mmcblk0 bs=1 seek=2061 count=1")

    def test_p39_write_rejected(self):
        with self.assertRaises(ValueError):
            lk.assert_safe_command("dd of=/dev/mmcblk0p39 bs=1 count=1")

    def test_verify(self):
        self.assertTrue(lk.verify_bootctrl(lk.bootctrl_bytes("a"), "a"))
        self.assertFalse(lk.verify_bootctrl(lk.bootctrl_bytes("b"), "a"))

    def test_missing_for_slot_refuses_blind_a(self):
        self.assertEqual(lk.missing_for_slot("a", {}), ["p25", "p26"])
        self.assertEqual(lk.missing_for_slot("a", {"p25": object()}), ["p26"])
        self.assertEqual(lk.missing_for_slot("b", {}), [])

    def test_parse_flash_state(self):
        import tempfile
        rows = ("# comment\n"
                "p25\t3851a537cc664253b435f541c9b2f987\t33554432\tboot-g6.img\tnote\n"
                "p26\t304ff9d62c0bc650d404f13b9453a4ac\t13021184\ta23.sq\n"
                "p39\tignoreme\t1\tvendor\n")
        with tempfile.NamedTemporaryFile("w", suffix=".tsv", delete=False) as fh:
            fh.write(rows)
            path = fh.name
        expects = lk.parse_flash_state(path)
        self.assertEqual(set(expects), {"p25", "p26"})
        self.assertEqual(expects["p25"].md5, "3851a537cc664253b435f541c9b2f987")
        self.assertEqual(expects["p25"].bytes, 33554432)
        self.assertEqual(expects["p25"].image, "boot-g6.img")
        self.assertEqual(expects["p26"].bytes, 13021184)

    def _ledger(self, *rows):
        import tempfile
        fd, path = tempfile.mkstemp(suffix=".tsv")
        with open(fd, "w", newline="") as fh:
            fh.write("".join(row + "\n" for row in rows))
        self.addCleanup(Path(path).unlink)
        return path

    def test_the_tracked_ledger_gives_the_gate_both_images(self):
        # The ledger is chronological (ADR-0015): what a partition holds is
        # its newest row, whatever the rows before it carry.
        ledger = Path(self._ledger(
            "p25\t11111111111111111111111111111111\t33554432\tboot-g18.img\told",
            "p25\t22222222222222222222222222222222\t33554432\tboot-g26.img\tnew",
            "p26\t33333333333333333333333333333333\t13570048\trootfs-5.0.0-beta.1.squashfs\tnew",
        ))
        expects = lk.parse_flash_state(str(ledger))
        newest = {}
        for line in ledger.read_text(encoding="utf-8").splitlines():
            cols = [c.strip() for c in line.strip().split("\t")]
            if cols[0] in ("p25", "p26"):
                newest[cols[0]] = cols
        self.assertEqual(set(expects), set(newest))
        for part, cols in newest.items():
            self.assertEqual(expects[part].md5, cols[1])
            self.assertEqual(expects[part].bytes, int(cols[2]))
            self.assertEqual(expects[part].image, cols[3] if len(cols) > 3 else "")

    def test_history_rows_with_another_digest_are_skipped_and_named(self):
        # The rows of 2026-11-19..11-22 carry a sha256-16 prefix, annotated
        # or bare, where the md5 column belongs. Behind an md5 row they are
        # history: not used, and not silently so.
        path = self._ledger(
            "p25\t3851a537cc664253b435f541c9b2f987\t33554432\tboot-g6.img\told",
            "p25\tff7acee0fb252780ab4ecb47a875e7bd\t33554432\tboot-g16.img\tnew",
            "p26\t(sha256-16) 52e73104234289fd\t16211968\ta.dev.1.squashfs\tnote",
            "p26\tf453b0ffda6f311b\t18554880\ta.dev.1.squashfs\tnote",
            "p26\t09c298ec4bfa0573de955f295e394744\t14139392\tb.squashfs\tnewest",
            "p39\tignoreme\t1\tvendor",
        )
        report = []
        expects = lk.parse_flash_state(path, report)
        self.assertEqual(expects["p25"].image, "boot-g16.img")
        self.assertEqual(expects["p26"].md5, "09c298ec4bfa0573de955f295e394744")
        self.assertEqual(expects["p26"].bytes, 14139392)
        self.assertEqual(len(report), 2)
        for row, line in zip(report, (3, 4), strict=True):
            self.assertEqual((row.line, row.partition, row.newest), (line, "p26", False))
        self.assertIn("52e73104234289fd", report[0].digest)
        self.assertIn("f453b0ffda6f311b", report[1].digest)

    def test_the_newest_row_is_never_skipped_over(self):
        # An older md5 row must not stand in for a newest row the tool cannot
        # verify: the partition then has no expectation, the gate refuses a
        # slot-A write, and the reason names the row.
        for digest in ("(sha256-16) 52e73104234289fd", "f453b0ffda6f311b", "NOTAHASH"):
            with self.subTest(digest=digest):
                path = self._ledger(
                    "p25\t3851a537cc664253b435f541c9b2f987\t33554432\tboot-g6.img\told",
                    "p26\t09c298ec4bfa0573de955f295e394744\t14139392\told.squashfs\told",
                    "p26\t%s\t18554880\tnew.squashfs\tnew" % digest,
                )
                report = []
                expects = lk.parse_flash_state(path, report)
                self.assertEqual(set(expects), {"p25"})
                self.assertEqual(lk.missing_for_slot("a", expects), ["p26"])
                self.assertEqual(len(report), 1)
                self.assertEqual((report[0].line, report[0].partition, report[0].newest),
                                 (3, "p26", True))
                self.assertIn(digest[-16:], report[0].digest)

    def test_the_newest_row_needs_a_byte_count(self):
        path = self._ledger(
            "p25\t3851a537cc664253b435f541c9b2f987\tboot-g6.img\tnote",
        )
        report = []
        expects = lk.parse_flash_state(path, report)
        self.assertEqual(expects, {})
        self.assertEqual(lk.missing_for_slot("a", expects), ["p25", "p26"])
        self.assertEqual(len(report), 1)
        self.assertEqual((report[0].line, report[0].partition, report[0].newest),
                         (1, "p25", True))

    def test_a_slot_a_write_is_refused_with_the_reason_before_any_port_opens(self):
        import contextlib
        import io
        import tempfile
        from unittest import mock
        path = self._ledger(
            "p25\t3851a537cc664253b435f541c9b2f987\t33554432\tboot-g6.img\tnote",
            "p26\t09c298ec4bfa0573de955f295e394744\t14139392\told.squashfs\told",
            "p26\t(sha256-16) 52e73104234289fd\t16211968\tnew.squashfs\tnew",
        )
        logs = tempfile.mkdtemp()
        self.addCleanup(lambda: __import__("shutil").rmtree(logs, ignore_errors=True))
        argv = ["lk_bootctrl.py", "--slot", "a", "--yes", "--flash-state", path,
                "--log-dir", logs]
        out = io.StringIO()
        # COM6 is never opened here: were the refusal to fail, the link would
        # be built and this host has no such port.
        with mock.patch.object(sys, "argv", argv), contextlib.redirect_stdout(out):
            code = lk.main()
        text = out.getvalue()
        self.assertEqual(code, 5)
        self.assertIn("REFUSED", text)
        self.assertIn("p26", text)
        self.assertIn("line 3", text)
        self.assertIn("newest", text)

    def test_hash_command_mib_exact(self):
        cmd = lk.hash_command("/mnt/mmcblk0p25", 33554432)
        self.assertIn("bs=1048576", cmd)
        self.assertIn("count=32", cmd)
        self.assertLess(len(cmd), 80)

    def test_hash_command_remainder_matches_bytes_not_blocks(self):
        # 13021184 = 12 MiB + 438272; 49 x 262144 would be 12845056 (the
        # 2026-11-12 arithmetic trap: block counts are not byte counts).
        cmd = lk.hash_command("/mnt/mmcblk0p26", 13021184)
        self.assertIn("count=12", cmd)
        self.assertIn("skip=12582912", cmd)
        self.assertIn("count=438272", cmd)
        self.assertNotIn("262144", cmd)
        self.assertLess(len(cmd), 130)

    def test_node_command_uses_proc_partitions(self):
        cmd = lk.node_command("mmcblk0p25", "/mnt/mmcblk0p25")
        self.assertIn("awk -v n=mmcblk0p25", cmd)
        self.assertIn("/proc/partitions", cmd)
        self.assertIn("mknod /mnt/mmcblk0p25 b $1 $2", cmd)

    def test_bootctrl_from_md5_maps_both_patterns(self):
        import hashlib
        for slot in ("a", "b"):
            digest = hashlib.md5(lk.bootctrl_bytes(slot)).hexdigest()
            self.assertEqual(lk.bootctrl_from_md5(digest), lk.bootctrl_bytes(slot))

    def test_bootctrl_from_md5_refuses_unknown_digest(self):
        with self.assertRaises(ValueError):
            lk.bootctrl_from_md5("0" * 32)

    def test_md5_read_command_reads_exactly_ten_bytes_at_2060(self):
        cmd = lk.md5_read_command("/mnt/mmcblk0p1")
        self.assertIn("dd if=/mnt/mmcblk0p1", cmd)
        self.assertIn("skip=2060", cmd)
        self.assertIn("count=10", cmd)
        self.assertIn("md5sum", cmd)
        self.assertNotIn("hexdump", cmd)

    def test_md5_read_command_never_writes(self):
        # A readback may read any node; what it must never do is open one for
        # writing, which is the only way this helper could change the device.
        cmd = lk.md5_read_command("/dev/mmcblk0")
        self.assertNotIn("of=", cmd)

    def test_block_node_command_proves_the_type(self):
        cmd = lk.block_node_command("/mnt/mmcblk0p1", "mmcblk0p1")
        self.assertEqual(cmd, "[ -b /mnt/mmcblk0p1 ] && echo BLK_mmcblk0p1")

    def test_read_bootctrl_falls_back_to_md5_without_hexdump(self):
        import hashlib

        class FakeLink:
            def __init__(self, responses):
                self.responses = list(responses)
                self.commands = []
                self.s = type("S", (), {"reset_input_buffer": lambda self: None})()
                self.buf = bytearray()

            def command(self, cmd, wait=2.0):
                self.commands.append(cmd)
                return self.responses.pop(0)

        want = lk.bootctrl_bytes("a")
        link = FakeLink([
            "dd: can't open '/mnt/mmcblk0p1': No such file or directory\r\n",
            "%s\r\n" % hashlib.md5(want).hexdigest(),
        ])
        self.assertEqual(lk.read_bootctrl(link, "/mnt/mmcblk0p1"), want)
        self.assertIn("hexdump", link.commands[0])
        self.assertIn("md5sum", link.commands[1])

    def test_read_bootctrl_refuses_unknown_md5_readback(self):
        class FakeLink:
            def __init__(self, responses):
                self.responses = list(responses)
                self.s = type("S", (), {"reset_input_buffer": lambda self: None})()
                self.buf = bytearray()

            def command(self, cmd, wait=2.0):
                return self.responses.pop(0)

        link = FakeLink(["", "deadbeefdeadbeefdeadbeefdeadbeef\r\n"])
        with self.assertRaises(ValueError):
            lk.read_bootctrl(link, "/mnt/mmcblk0p1")


if __name__ == "__main__":
    unittest.main()
