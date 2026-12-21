"""Host tests for tools/devkit/fsd_replay.py.

The parsing half of the tool is pure: a trace, a fixture, a comparison. Those
are exercised here. The replay itself needs a Linux pty and a built daemon, so it
is not in this file - what it would catch (a framing or code mismatch) is exactly
what compare() decides, and compare() is tested.

The committed fixture is a recorded vendor trace, sanitised: paths and element
lengths and first words, with payload replaced by a pattern. These tests read it,
so a fixture that stops parsing fails here rather than silently replaying less.
"""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.needs('pty')


import os
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from tools.devkit import fsd_replay as R

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests" / "data" / "fsd-trace-dev5.tsv"
EXPLAINED = ROOT / "tests" / "data" / "fsd-trace-dev5.explained"


def frame(op, items, words=(0, 0, 0, 0)):
    return R.build_frame(op, items, words)


class FrameTests(unittest.TestCase):
    def test_a_frame_round_trips(self):
        raw = frame(0x1001, [b"X:", b"\\nv"])
        words, payload = R.parse_frame(raw)
        op, items = R.decode_packets(payload)
        self.assertEqual(op, 0x1001)
        self.assertEqual(items[0], b"X:")
        self.assertEqual(words[1], len(raw))

    def test_the_modem_pads_every_element_to_four(self):
        raw = frame(0x1004, [b"abc"])
        _, payload = R.parse_frame(raw)
        self.assertEqual(len(payload), 8 + 4 + 4)

    def test_a_short_frame_is_refused(self):
        with self.assertRaises(R.TraceError):
            R.parse_frame(b"1234")

    def test_a_packet_that_runs_past_the_payload_is_refused(self):
        payload = struct.pack("<II", 0x1001, 1) + struct.pack("<I", 99) + b"ab"
        with self.assertRaises(R.TraceError):
            R.decode_packets(payload)


class ElementTests(unittest.TestCase):
    def test_tokens_round_trip(self):
        cases = [
            "Z:\\NVRAM".encode("utf-16-le") + b"\x00\x00",
            struct.pack("<i", -19),
            b"abcdef",
            bytes(range(40)),
        ]
        for item in cases:
            rendered = R.render_element(0x1001, 0, item)
            self.assertEqual(R.parse_element(rendered), item, rendered)

    def test_a_terminated_string_is_marked(self):
        item = "Z:\\NVRAM".encode("utf-16-le") + b"\x00\x00"
        self.assertTrue(R.render_element(0x1001, 0, item).startswith("z1:"))

    def test_a_four_byte_string_is_a_word(self):
        # "J" plus its terminator is four bytes and must not be mistaken for text
        self.assertEqual(R.render_element(0x1004, 2, b"J\x00\x00\x00"), "u:74")

    def test_a_path_with_a_space_is_not_a_string(self):
        rendered = R.render_element(0x1001, 0, "a b".encode("utf-16-le") + b"\x00\x00")
        self.assertFalse(rendered.startswith("z"), rendered)

    def test_a_large_payload_is_a_pattern(self):
        self.assertEqual(R.render_element(0x1004, 1, b"x" * 200), "P:200")
        self.assertEqual(len(R.parse_element("P:200")), 200)


class TraceTests(unittest.TestCase):
    def write(self, text):
        fh = tempfile.NamedTemporaryFile("w", suffix=".log", delete=False,
                                        encoding="latin-1")
        fh.write(text)
        fh.close()
        self.addCleanup(os.unlink, fh.name)
        return fh.name

    def line(self, kind, raw, fd=4):
        return "%s fd=%d n=%d: %s t=1.0\n" % (
            kind, fd, len(raw), " ".join("%02x" % b for b in raw))

    def test_a_request_and_its_answer_pair_up(self):
        path = self.write(
            self.line("OPEN", b"")
            + self.line("RX", frame(0x1001, ["Z:\\a".encode("utf-16-le") + b"\x00\x00"]))
            + self.line("TX", frame(0xFFFF1001, [struct.pack("<i", 1)]))
        )
        exchanges, skipped, duplicates = R.read_trace(path)
        self.assertEqual(len(exchanges), 1)
        self.assertEqual(skipped, 0)
        self.assertEqual(duplicates, 0)
        rows, dropped = R.exchanges_to_rows(exchanges)
        self.assertEqual(rows[0]["op"], 0x1001)
        self.assertEqual(dropped, 0)

    def test_another_port_is_not_the_file_service(self):
        path = self.write(
            self.line("RX", frame(0x1001, [b"x" * 8]), fd=3)
            + self.line("RX", frame(0x1016, [struct.pack("<i", 0)]))
            + self.line("TX", frame(0xFFFF1016, [struct.pack("<i", 1)]))
        )
        exchanges, _, _ = R.read_trace(path)
        self.assertEqual(len(exchanges), 1)

    def test_a_cut_off_record_is_refused_or_counted(self):
        path = self.write(
            "RX fd=4 n=32: 00 00 00 00 20 00 00\n"
            + self.line("RX", frame(0x1016, [struct.pack("<i", 0)]))
            + self.line("TX", frame(0xFFFF1016, [struct.pack("<i", 1)]))
        )
        with self.assertRaises(R.TraceError):
            R.read_trace(path)
        exchanges, skipped, _ = R.read_trace(path, allow_truncated=True)
        self.assertEqual((len(exchanges), skipped), (1, 1))

    def test_an_answer_to_another_op_is_dropped_not_compared(self):
        path = self.write(
            self.line("RX", frame(0x1002, [struct.pack("<i", 1), struct.pack("<i", 0),
                                           struct.pack("<i", 2)]))
            + self.line("TX", frame(0xFFFF1002, [struct.pack("<i", 7)]))
            + self.line("TX", frame(0xFFFF1004, [struct.pack("<i", 0), struct.pack("<i", 885)]))
        )
        exchanges, _, _ = R.read_trace(path)
        rows, dropped = R.exchanges_to_rows(exchanges)
        self.assertEqual(dropped, 1)
        self.assertEqual(rows[0]["expect"], "0xffff1002:1:4:7")

    def test_a_trace_logged_twice_is_replayed_once(self):
        # measured on the dev7 capture: the wrapper wrote every record twice,
        # in the same order and with the same sequence numbers, and replaying
        # both passes invented twelve mismatches
        one = (
            self.line("RX", frame(0x1001, ["Z:\\a".encode("utf-16-le") + bytes(2)]))
            + self.line("TX", frame(0xFFFF1001, [struct.pack("<i", 1)]))
        )
        path = self.write(one + one)
        exchanges, _, duplicates = R.read_trace(path)
        self.assertEqual(len(exchanges), 1)
        self.assertEqual(duplicates, 2)

    def test_keeping_the_duplicates_replays_both_passes(self):
        one = (
            self.line("RX", frame(0x1001, ["Z:\\a".encode("utf-16-le") + bytes(2)]))
            + self.line("TX", frame(0xFFFF1001, [struct.pack("<i", 1)]))
        )
        path = self.write(one + one)
        exchanges, _, duplicates = R.read_trace(path, keep_duplicates=True)
        self.assertEqual(len(exchanges), 2)
        self.assertEqual(duplicates, 0)

    def test_a_trace_that_is_not_an_exact_repeat_keeps_every_record(self):
        path = self.write(
            self.line("RX", frame(0x1001, ["Z:\\a".encode("utf-16-le") + bytes(2)]))
            + self.line("TX", frame(0xFFFF1001, [struct.pack("<i", 1)]))
            + self.line("RX", frame(0x1005, [struct.pack("<i", 1)]))
            + self.line("TX", frame(0xFFFF1005, [struct.pack("<i", 0)]))
        )
        exchanges, _, duplicates = R.read_trace(path)
        self.assertEqual(len(exchanges), 2)
        self.assertEqual(duplicates, 0)


class CompareTests(unittest.TestCase):
    def test_a_handle_is_not_compared(self):
        # the vendor reuses slot numbers and this daemon issues each once per
        # boot, so two handles for the same file are not a difference
        ok, why = R.compare("0xffff1001:1:4:2", "0xffff1001:1:4:9")
        self.assertTrue(ok, why)

    def test_a_compared_handle_is_an_answer(self):
        """`--compare-handles` puts the numbering rule on trial.

        The pair excused above is a difference once the daemon is asked to
        number the vendor's way, which is what makes the live test a
        measurement rather than a decoration.
        """
        old = R.COMPARE_HANDLES
        try:
            R.COMPARE_HANDLES = True
            ok, why = R.compare("0xffff1001:1:4:2", "0xffff1001:1:4:9")
            self.assertFalse(ok)
            self.assertIn("9", why)
            # a composite write's handle is the second element of its reply, and
            # it is a compared position the same way
            self.assertFalse(R.compare("0xffff1024:3:8,4,4:53,2,44",
                                       "0xffff1024:3:8,4,4:53,3,44")[0])
            self.assertTrue(R.compare("0xffff1001:1:4:2",
                                      "0xffff1001:1:4:2")[0])
        finally:
            R.COMPARE_HANDLES = old

    def test_the_echoed_timestamp_is_compared(self):
        # The composite read's second element is not an opid_map: it is the
        # modem's own cached timestamp for the file, which both daemons echo
        # back (measured over all six 0x1022 exchanges of the 2026-11-13
        # capture). Excusing it hid a real answer difference until 2026-11-15.
        ok, why = R.compare("0xffff1022:4:8,4,4,4:-,100,4,-",
                            "0xffff1022:4:8,4,4,4:-,999,4,-")
        self.assertFalse(ok)
        self.assertIn("element 1", why)
        ok, why = R.compare("0xffff1022:4:8,4,4,4:-,100,4,-",
                            "0xffff1022:4:8,4,4,4:-,100,4,-")
        self.assertTrue(ok, why)

    def test_a_size_or_a_code_is_compared(self):
        ok, why = R.compare("0xffff1009:2:4,4:0,144", "0xffff1009:2:4,4:0,143")
        self.assertFalse(ok)
        self.assertIn("element 1", why)
        self.assertFalse(R.compare("0xffff1001:1:4:-9", "0xffff1001:1:4:-19")[0])

    def test_a_different_element_length_is_a_shape_mismatch(self):
        ok, why = R.compare("0xffff1022:4:8,4,4,144:-,1,144,-",
                            "0xffff1022:4:8,4,4,0:-,1,0,-")
        self.assertFalse(ok)
        self.assertIn("element lengths", why)

    def test_a_different_frame_count_is_a_mismatch(self):
        ok, why = R.compare("0xffff1004:2:4,4:0,3", "0xffff1004:2:4,4:0,3;0xffff1004:1:4:0")
        self.assertFalse(ok)
        self.assertIn("frame count", why)

    def test_a_different_op_is_a_mismatch(self):
        ok, why = R.compare("0xffff1005:1:4:0", "0xffff1004:1:4:0")
        self.assertFalse(ok)
        self.assertIn("0xffff1005", why)


class FixtureTests(unittest.TestCase):
    def rows(self, text):
        fh = tempfile.NamedTemporaryFile("w", suffix=".tsv", delete=False,
                                        encoding="utf-8", newline="\n")
        fh.write(text)
        fh.close()
        self.addCleanup(os.unlink, fh.name)
        return R.read_fixture(fh.name)

    def test_the_fixture_file_round_trips(self):
        rows = self.rows(
            "# a comment\nop\trequest\texpect\n"
            "0x1001\tz1:Z:\\NVRAM\t0xffff1001:1:4:1\n"
            "0x1009\tu:1\t0xffff1009:2:4,4:0,144\n"
        )
        with tempfile.NamedTemporaryFile("w", suffix=".tsv", delete=False) as fh:
            name = fh.name
        self.addCleanup(os.unlink, name)
        R.write_fixture(rows, name, "inline")
        again = R.read_fixture(name)
        self.assertEqual([r["items"] for r in again], [r["items"] for r in rows])

    def test_a_size_comes_from_the_first_answer(self):
        rows = self.rows(
            "op\trequest\texpect\n"
            "0x1001\tz1:Z:\\REC\t0xffff1001:1:4:1\n"
            "0x1009\tu:1\t0xffff1009:2:4,4:0,144\n"
            "0x1009\tu:1\t0xffff1009:2:4,4:0,200\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            R.build_fixture_tree(rows, tmp)
            path = R.resolved_under(tmp, "Z:\\REC")
            self.assertEqual(os.path.getsize(path), 144)

    def test_a_composite_read_sizes_its_record(self):
        block = bytearray(40)
        struct.pack_into("<I", block, 20, 0)      # offset
        struct.pack_into("<I", block, 24, 0)      # whence
        struct.pack_into("<I", block, 32, 64)     # length
        item = R.render_element(0x1022, 1, bytes(block))
        rows = self.rows(
            "op\trequest\texpect\n"
            "0x1022\tz1:Z:\\NVRAM\\NVD_IMEI\\NV01_000 " + item
            + "\t0xffff1022:4:8,4,4,64:-,100,64,-\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            R.build_fixture_tree(rows, tmp)
            path = R.resolved_under(tmp, "Z:\\NVRAM\\NVD_IMEI\\NV01_000")
            self.assertEqual(os.path.getsize(path), 64)

    def test_a_read_that_answered_nothing_does_not_size_a_file(self):
        block = bytearray(40)
        struct.pack_into("<I", block, 32, 64)
        item = R.render_element(0x1022, 1, bytes(block))
        rows = self.rows(
            "op\trequest\texpect\n"
            "0x1022\tz1:Z:\\gone " + item + "\t0xffff1022:4:8,4,4,0:-,100,0,-\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            R.build_fixture_tree(rows, tmp)
            self.assertFalse(os.path.exists(R.resolved_under(tmp, "Z:\\gone")))

    def test_an_open_ending_in_a_separator_is_a_directory(self):
        rows = self.rows(
            "op\trequest\texpect\n"
            "0x1001\tz1:Z:\\NVRAM\\NVD_DATA\\\t0xffff1001:1:4:2\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            R.build_fixture_tree(rows, tmp)
            self.assertTrue(os.path.isdir(
                R.resolved_under(tmp, "Z:\\NVRAM\\NVD_DATA\\")))


class ExplainedTests(unittest.TestCase):
    def test_an_explanation_needs_a_row_and_a_reason(self):
        with tempfile.NamedTemporaryFile("w", suffix=".explained", delete=False,
                                        encoding="utf-8") as fh:
            fh.write("# a comment\n7\tthe capture lost it\n")
            name = fh.name
        self.addCleanup(os.unlink, name)
        self.assertEqual(R.read_explained(name), {7: "the capture lost it"})
        with tempfile.NamedTemporaryFile("w", suffix=".explained", delete=False,
                                        encoding="utf-8") as fh:
            fh.write("7\n")
            bad = fh.name
        self.addCleanup(os.unlink, bad)
        with self.assertRaises(R.TraceError):
            R.read_explained(bad)

    def test_the_committed_explanations_point_at_real_rows(self):
        rows = R.read_fixture(FIXTURE)
        explained = R.read_explained(EXPLAINED)
        self.assertTrue(explained)
        for row in explained:
            self.assertLess(row, len(rows))
            self.assertTrue(explained[row].strip())


class CommittedFixtureTests(unittest.TestCase):
    def test_the_fixture_is_what_it_says_it_is(self):
        rows = R.read_fixture(FIXTURE)
        self.assertGreaterEqual(len(rows), 30)
        ops = {r["op"] for r in rows}
        # the trace covers every op this daemon serves on the boot path
        for op in (0x1001, 0x1002, 0x1004, 0x1005, 0x1009, 0x1022):
            self.assertIn(hex(op), {hex(o) for o in ops})
        for r in rows:
            self.assertTrue(r["expect"].startswith("0xffff"), r["request"])

    def test_every_row_renders_and_parses(self):
        rows = R.read_fixture(FIXTURE)
        for r in rows:
            groups = R.parse_groups(r["expect"])
            self.assertTrue(groups)
            for op, count, lens, words in groups:
                self.assertEqual(op & 0xFFFF, r["op"])
                self.assertEqual(count, len(lens))
                self.assertEqual(count, len(words))

    def test_no_fixture_row_carries_a_payload(self):
        # the point of the sanitisation: shapes and words, never NVRAM content
        text = FIXTURE.read_text(encoding="utf-8")
        for token in re.findall(r"[^\t\n ]+", text):
            if token.startswith("P:") or token.startswith("h:"):
                continue
            self.assertLess(len(token), 120, token)


# --- the RPC port ---------------------------------------------------------
#
# The responder answers once per request, with two small elements. Its traces
# carry the modem image's own reads beside the port traffic, and one capture
# logs the whole conversation twice - both are shapes this tool has to survive.


RPC_FIXTURE = ROOT / "tests" / "data" / "rpc-trace-dev7.tsv"


def rpc_reply(seq, version=0xFF, status=0, op=0x4014):
    """The answer shape the vendor sends: {status}, {0, seq, 0, 0, ver, 0, 0, 0}.

    The sequence byte is the second one and the version word the fifth: that is
    where the measured answers carry them (drdi.c sets data[1] and data[4]).
    """
    return frame(op | 0xFFFF0000,
                 [struct.pack("<I", status),
                  struct.pack("<BBBBBBBB", 0, seq, 0, 0, version, 0, 0, 0)])


def rpc_request(seq, op=0x4014):
    return frame(op, [bytes(188)], (0, 0, 0x8000 | seq, 0))


def write_trace(path, records):
    lines = []
    for kind, fd, raw in records:
        lines.append("%s fd=%d n=%d: %s t=1.000"
                     % (kind, fd, len(raw), " ".join("%02x" % b for b in raw)))
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")
    return path


class RpcTraceTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="rpc-trace-")

    def trace(self, records):
        return write_trace(os.path.join(self.tmp, "t.log"), records)

    def test_a_request_and_its_answer_become_one_row(self):
        path = self.trace([("OPEN", 3, b"/dev/ccci_rpc"),
                           ("RX", 3, rpc_request(1)),
                           ("TX", 3, rpc_reply(1, 3))])
        exchanges, skipped, duplicates = R.read_rpc_trace(path)
        self.assertEqual((len(exchanges), skipped, duplicates), (1, 0, 0))
        rows = R.rpc_rows(exchanges)
        self.assertEqual(rows[0]["op"], 0x4014)
        self.assertEqual(rows[0]["expect"],
                         "0xffff4014:2:4,8:00000000,0001000003000000")

    def test_the_image_reads_beside_the_port_are_ignored(self):
        path = self.trace([("OPEN", 4, b"/dev/block/md1img"),
                           ("READ", 4, b"buf=0x7f00 len=512"),
                           ("SEEK", 4, b"off=1870000"),
                           ("RX", 3, rpc_request(2)),
                           ("TX", 3, rpc_reply(2))])
        exchanges, _, _ = R.read_rpc_trace(path)
        self.assertEqual(len(exchanges), 1)

    def test_a_write_on_the_port_is_refused(self):
        # a WRITE record on the port fd is a frame this tool cannot decode, so
        # it must not be quietly skipped
        path = self.trace([("RX", 3, rpc_request(1)),
                           ("TX", 3, rpc_reply(1)),
                           ("WRITE", 3, b"x")])
        with self.assertRaises(R.TraceError):
            R.read_rpc_trace(path)

    def test_an_answer_to_another_op_is_refused(self):
        path = self.trace([("RX", 3, rpc_request(1)),
                           ("TX", 3, rpc_reply(1, op=0x4010))])
        exchanges, _, _ = R.read_rpc_trace(path)
        with self.assertRaises(R.TraceError):
            R.rpc_rows(exchanges)

    def test_a_doubled_capture_is_kept_once(self):
        # the measured shape: the port traffic twice, the image reads once, so
        # the record-level pass cannot see the repeat and the exchange-level one
        # must
        first = [("RX", 3, rpc_request(1)), ("TX", 3, rpc_reply(1)),
                 ("RX", 3, rpc_request(2)), ("TX", 3, rpc_reply(2))]
        path = self.trace([("OPEN", 3, b"/dev/ccci_rpc"), ("OPEN", 4, b"img"),
                           ("READ", 4, b"buf")] + first + first)
        exchanges, _, duplicates = R.read_rpc_trace(path)
        self.assertEqual(len(exchanges), 2)
        self.assertEqual(duplicates, 2)

    def test_keep_duplicates_replays_the_second_pass(self):
        first = [("RX", 3, rpc_request(1)), ("TX", 3, rpc_reply(1))]
        path = self.trace(first + first)
        exchanges, _, duplicates = R.read_rpc_trace(path, keep_duplicates=True)
        self.assertEqual((len(exchanges), duplicates), (2, 0))


class RpcFixtureTests(unittest.TestCase):
    def test_a_fixture_round_trips(self):
        rows = [{"op": 0x4014, "request": rpc_request(3),
                 "expect": "0xffff4014:2:4,8:00000000,03000000ff000000"}]
        path = os.path.join(tempfile.mkdtemp(prefix="rpc-fix-"), "f.tsv")
        R.write_rpc_fixture(rows, path, "a trace", duplicates=7)
        back = R.read_rpc_fixture(path)
        self.assertEqual(back, rows)
        text = Path(path).read_text(encoding="utf-8")
        self.assertIn("7 exchange(s) the capture logged twice, kept once", text)

    def test_the_committed_fixture_parses(self):
        rows = R.read_rpc_fixture(RPC_FIXTURE)
        self.assertEqual(len(rows), 45)
        self.assertEqual({r["op"] for r in rows}, {0x4014})
        for r in rows:
            self.assertEqual(len(r["request"]), 216)
            op, count, lens, items = R.parse_rpc_reply(r["expect"])
            self.assertEqual(op, 0xFFFF4014)
            self.assertEqual((count, lens, [len(i) for i in items]),
                             (2, "4,8", [4, 8]))

    def test_the_fixture_holds_one_init_and_forty_four_copies(self):
        rows = R.read_rpc_fixture(RPC_FIXTURE)
        second = [R.parse_rpc_reply(r["expect"])[3][1] for r in rows]
        # the sequence byte counts the conversation, 1 to 45
        self.assertEqual([w[1] for w in second], list(range(1, 46)))
        # and the version word tells the three measured answers apart: init says
        # 3, a copy says the flag it was asked with (0xff, and 0x00 for the last
        # one), and every status is 0
        self.assertEqual(second[0][4], 3)
        self.assertEqual({w[4] for w in second[1:-1]}, {0xFF})
        self.assertEqual(second[-1][4], 0x00)
        self.assertEqual([w[0] for w in second], [0] * 45)

    def test_the_fixture_image_carries_the_header_and_nothing_else(self):
        path = os.path.join(tempfile.mkdtemp(prefix="rpc-img-"), "md1img")
        R.make_rpc_image(path, 0x4000)
        with open(path, "rb") as fh:
            self.assertEqual(fh.seek(R.DRDI_IMAGE_OFF), R.DRDI_IMAGE_OFF)
            head = fh.read(24)
            fh.seek(R.DRDI_IMAGE_OFF + R.DRDI_IMAGE_HDR + 0x1000)
            self.assertEqual(fh.read(0x400), bytes(0x400))
        magic, size = struct.unpack_from("<II", head, 0)
        self.assertEqual(magic, 0x58881688)
        self.assertEqual(size, 0x4000)
        self.assertTrue(head[8:].startswith(b"md1drdi"))
        self.assertEqual(os.path.getsize(path),
                         R.DRDI_IMAGE_OFF + R.DRDI_IMAGE_HDR + 0x4000)


class RpcCompareTests(unittest.TestCase):
    def answer(self, seq=1, version=0xFF):
        return R.render_rpc_reply(rpc_reply(seq, version))

    def test_identical_answers_match(self):
        ok, why = R.compare_rpc(self.answer(1), self.answer(1))
        self.assertTrue(ok, why)

    def test_a_wrong_version_word_is_a_mismatch(self):
        # the word the modem acts on: 3 for init, the flag for a copy
        ok, why = R.compare_rpc(self.answer(1, 3), self.answer(1, 0xFF))
        self.assertFalse(ok)
        self.assertIn("element 1", why)

    def test_a_wrong_sequence_byte_is_a_mismatch(self):
        ok, why = R.compare_rpc(self.answer(1), self.answer(2))
        self.assertFalse(ok)
        self.assertIn("element 1", why)

    def test_a_wrong_length_is_a_mismatch(self):
        ok, why = R.compare_rpc(self.answer(1),
                                "0xffff4014:2:4,4:00000000,01000000")
        self.assertFalse(ok)
        self.assertIn("lengths", why)

    def test_a_wrong_count_is_a_mismatch(self):
        ok, why = R.compare_rpc(self.answer(1), "0xffff4014:1:4:00000000")
        self.assertFalse(ok)
        self.assertIn("elements", why)

    def test_a_wrong_op_is_a_mismatch(self):
        ok, why = R.compare_rpc(self.answer(1), "0xffff4010:2:4,8:00000000,0100000003000000")
        self.assertFalse(ok)
        self.assertIn("op", why)


class SlowAnswerTests(unittest.TestCase):
    """A slow answer is still an answer: the first read has its own budget.

    The replay used to judge every read with the tail budget (50 ms by default,
    chosen by a measurement on an idle workstation), so a responder scheduled
    out on a shared runner read as *no answer* - and compare() rendered that as
    "frame count 1 vs 0". That is the exact shape of both recorded CI flakes
    (audit 12 and 14), and neither was a statement about the protocol.

    These tests build both sides: a one-exchange fixture, and a responder that
    answers it late (or not at all). The venue proves the harness, which is what
    a flake is; the recorded boots still prove the daemon.
    """

    FAKE = r'''
import os, struct, sys, time
args = sys.argv[1:]
fd = os.open(args[args.index("--node") + 1], os.O_RDWR)
os.read(fd, 4096)  # the request first: the delay must land inside the wait
time.sleep(float(os.environ.get("LG_FAKE_DELAY", "0.14")))
payload = struct.pack("<II", 0xffff1005, 1) + struct.pack("<I", 4) + b"\x00" * 4
os.write(fd, struct.pack("<4I", 0, 16 + len(payload), 0, 0) + payload)
while True:
    try:
        if not os.read(fd, 4096):
            break
    except OSError:
        break
'''

    SILENT = r'''
import os, sys, time
args = sys.argv[1:]
os.open(args[args.index("--node") + 1], os.O_RDWR)
time.sleep(1.0)
'''

    def venue(self, body, extra):
        tmp = Path(tempfile.mkdtemp(prefix="fsd-slow-"))
        self.addCleanup(lambda: __import__("shutil").rmtree(tmp, ignore_errors=True))
        raw = R.build_frame(0xFFFF1005, [struct.pack("<i", 0)])
        words, payload = R.parse_frame(raw)
        expect = R.render_replies([(words, payload)])
        fixture = tmp / "one.tsv"
        fixture.write_text("0x1005\tu:1\t%s\n" % expect, encoding="utf-8")
        fake = tmp / "responder.py"
        fake.write_text(body, encoding="utf-8")
        binary = "%s %s" % (shlex.quote(sys.executable), shlex.quote(str(fake)))
        proc = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "devkit" / "fsd_replay.py"),
             "--fixture", str(fixture), "--replay", "--binary", binary,
             "--roots", str(tmp / "roots")] + list(extra),
            capture_output=True, text=True, timeout=120)
        return proc.returncode, proc.stdout + proc.stderr

    def test_a_late_answer_matches_instead_of_reading_as_zero_frames(self):
        if not hasattr(os, "openpty"):
            self.skipTest("the replay needs a pty")
        code, out = self.venue(self.FAKE, [])
        self.assertEqual(code, 0, out[-1500:])
        self.assertIn("1 matched, 0 explained, 0 unexplained", out)
        self.assertNotIn("no answer inside", out)

    def test_a_silent_responder_is_a_named_timeout_not_a_frame_count(self):
        """The other half: nothing answering is still red, and says why."""
        if not hasattr(os, "openpty"):
            self.skipTest("the replay needs a pty")
        code, out = self.venue(self.SILENT, ["--first-frame-ms", "120"])
        self.assertEqual(code, 1, out[-1500:])
        self.assertIn("no answer inside 120", out)
        self.assertNotIn("frame count", out)
