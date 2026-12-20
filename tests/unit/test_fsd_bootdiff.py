"""Host tests for tools/devkit/fsd_bootdiff.py.

Two things the tool claims, and two things these tests hold it to:

* a record read from either source describes the same frame the same way - the
  op, the count and the element lengths, with a streamed frame marked as one;
* a difference in that description is what makes the tool fail, and a
  difference in *values* is not.

The fixtures here are built in the test, not recorded: a recorded capture would
make the test a check that one file still parses, and the properties this tool
must keep (a count of 0 continues only its own op, a shape inside the common
prefix is judged and one past it is not) are properties of the rules, not of
one capture. The real captures are read by the smoke test at the bottom when
they are present, and skipped when they are not.
"""
from __future__ import annotations

import pytest
pytestmark = [pytest.mark.nightly, pytest.mark.needs('local-fsd-captures')]


import contextlib
import io
import re
import json
import os
import tempfile
import unittest
from pathlib import Path

from tools.devkit import fsd_bootdiff as B

ROOT = Path(__file__).resolve().parents[2]
EVIDENCE = ROOT / "_local" / "evidence" / "2026-11-15-fsd-reply-bytes"
# The four captures round forty-six compared, when this host holds them.
PORTS = ROOT / "_local" / "evidence" / "2026-11-15-fsd-state-diff"


def frame(op, items, header=b"\x00" * 8, count_override=None):
    """A reply frame the way both sources show it: [hdr][op|0xffff][count][..]."""
    out = bytearray(header)
    out += (op | 0xFFFF0000).to_bytes(4, "little")
    out += (len(items) if count_override is None else count_override).to_bytes(4, "little")
    for item in items:
        out += len(item).to_bytes(4, "little")
        out += item + b"\x00" * ((4 - len(item) % 4) % 4)
    return bytes(out)


def daemon_log(tmp, lines):
    path = Path(tmp) / "lg6151m-mdfs.log"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")
    return path


def kprobe_line(name, op, items, count_override=None):
    """One fsw: line, with the first bytes the kprobe window would carry."""
    raw = bytearray(8)
    raw += (op | 0xFFFF0000).to_bytes(4, "little")
    raw += (len(items) if count_override is None else count_override).to_bytes(4, "little")
    for item in items:
        raw += len(item).to_bytes(4, "little")
        raw += item + b"\x00" * ((4 - len(item) % 4) % 4)
    cells = ",".join("0x%x" % b for b in raw[:64])
    return ("   %s-1206    [002] d....     9.791457: fsw: (port_dev_write+0x0/0x4d8) "
            "cnt=0x%x b0={%s}" % (name, len(raw), cells))


class ParseTests(unittest.TestCase):
    def test_a_daemon_reply_becomes_an_exchange(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = daemon_log(tmp, [
                "mdfs.rx t=1ms n=1 slot=0 op=0x1001 name=open len=72 ch=0x0 raw=00",
                "mdfs.tx op=0x1001 len=32 head=" + frame(0x1001, [b"\x01\x00\x00\x00"]).hex(),
                "mdfs.open Z:\\nv_test -> handle=1",
            ])
            rec = B.record_daemon_log(log)
        self.assertEqual(len(rec["entries"]), 1)
        entry = rec["entries"][0]
        self.assertEqual(entry["op"], "0x1001")
        self.assertEqual(entry["count"], 1)
        self.assertEqual(entry["elens"], [4])
        self.assertFalse(entry["continuation"])
        self.assertEqual(rec["context"], ["mdfs.open Z:\\nv_test -> handle=1"])

    def test_a_loose_write_without_a_head_is_kept_without_a_shape(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = daemon_log(tmp, ["mdfs.tx op=0x1004 len=40 (loose write)"])
            rec = B.record_daemon_log(log)
        entry = rec["entries"][0]
        self.assertIsNone(entry["count"])
        self.assertIsNone(entry["elens"])
        self.assertEqual(entry["frame_len"], 40)

    def test_a_stream_frame_continues_only_its_own_op(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = daemon_log(tmp, [
                "mdfs.tx op=0x1003 len=3476 head=" + frame(0x1003, [b"a" * 4]).hex(),
                "mdfs.tx op=0x1003 len=3476 head=" + frame(0x1003, [], count_override=0).hex(),
                "mdfs.tx op=0x1017 len=32 head=" + frame(0x1017, []).hex(),
            ])
            rec = B.record_daemon_log(log)
        flags = [e["continuation"] for e in rec["entries"]]
        self.assertEqual(flags, [False, True, False],
                         "count 0 continues the op before it; 0x1017 with an empty "
                         "list follows a different op and stays an exchange")

    def test_the_vendor_window_is_read_as_the_same_shape(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "trace"
            path.write_text("\n".join([
                kprobe_line("ccci_fsd", 0x1022, [b"\x01" * 8, b"\x02" * 4, b"\x03" * 4]),
                kprobe_line("ccci_fsd", 0x1022, [], count_override=0),
                kprobe_line("ccci_rpcd_com", 0x4014, [b"\x01" * 4]),
            ]) + "\n")
            rec = B.record_vendor_trace(path, "ccci_fsd", 0x1000)
        self.assertEqual([e["op"] for e in rec["entries"]], ["0x1022", "0x1022"])
        self.assertEqual(rec["entries"][0]["count"], 3)
        self.assertEqual(rec["entries"][0]["elens"], [8, 4, 4])
        self.assertTrue(rec["entries"][1]["continuation"])
        self.assertEqual(rec["filter"]["skipped_frames"], 1,
                         "the responder's own frames are filtered and counted")


class DiffTests(unittest.TestCase):
    def _records(self, tmp, left, right):
        a = B.record_daemon_log(daemon_log(Path(tmp) / "a", left))
        b = B.record_daemon_log(daemon_log(Path(tmp) / "b", right))
        pa, pb = Path(tmp) / "a.json", Path(tmp) / "b.json"
        pa.write_text(json.dumps(a))
        pb.write_text(json.dumps(b))
        return pa, pb

    def _run(self, pa, pb, *extra):
        import argparse

        ns = argparse.Namespace(a=str(pa), b=str(pb), first=4, values=False, json=True)
        for name, value in extra:
            setattr(ns, name, value)
        return B.cmd_diff(ns)

    def test_two_identical_boots_agree(self):
        lines = ["mdfs.tx op=0x1001 len=32 head=" + frame(0x1001, [b"\x01\x00\x00\x00"]).hex(),
                 "mdfs.tx op=0x1005 len=32 head=" + frame(0x1005, [b"\x00\x00\x00\x00"]).hex()]
        with tempfile.TemporaryDirectory() as tmp:
            pa, pb = self._records(tmp, lines, lines)
            self.assertEqual(self._run(pa, pb), 0)

    def test_different_values_inside_the_same_shape_do_not_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            pa, pb = self._records(
                tmp,
                ["mdfs.tx op=0x1001 len=32 head=" + frame(0x1001, [b"\x01\x00\x00\x00"]).hex()],
                ["mdfs.tx op=0x1001 len=32 head=" + frame(0x1001, [b"\x02\x00\x00\x00"]).hex()])
            self.assertEqual(self._run(pa, pb), 0,
                             "a handle number is not a defect signal")

    def test_a_different_shape_inside_the_prefix_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            pa, pb = self._records(
                tmp,
                ["mdfs.tx op=0x1009 len=40 head=" + frame(0x1009, [b"\x04" * 4, b"\x08" * 4]).hex()],
                ["mdfs.tx op=0x1009 len=32 head=" + frame(0x1009, [b"\x04" * 4]).hex()])
            self.assertEqual(self._run(pa, pb), 1)

    def test_an_extra_frame_is_a_divergence(self):
        with tempfile.TemporaryDirectory() as tmp:
            one = ["mdfs.tx op=0x1004 len=40 head=" + frame(0x1004, [b"\x04" * 4, b"\x01" * 4]).hex()]
            two = ["mdfs.tx op=0x1004 len=40 head=" + frame(0x1004, [b"\x04" * 4, b"\x01" * 4]).hex(),
                   "mdfs.tx op=0x1004 len=40 head=" + frame(0x1004, [b"\x04" * 4, b"\x02" * 4]).hex()]
            pa, pb = self._records(tmp, one, two)
            self.assertEqual(self._run(pa, pb), 1)


def request_frame(op, els, count=None):
    """A request frame in the wire's own layout.

    [8 pad][length][msg word][0][op word][count][(len, bytes padded 4)...] - the
    op word sits at offset 16 and the count at 20, which is what the parser
    reads; the length word is the only thing that bounds the fields.
    """
    body = b""
    for item in els:
        body += len(item).to_bytes(4, "little")
        body += item + b"\x00" * ((4 - len(item) % 4) % 4)
    out = bytearray(24)
    out[4:8] = (24 + len(body)).to_bytes(4, "little")
    out[16:18] = op.to_bytes(2, "little")
    out[20:24] = (len(els) if count is None else count).to_bytes(4, "little")
    return bytes(out) + body


def loose_request(payload, op=0x1004):
    """A loose write: the count word is payload, not a count."""
    out = bytearray(24)
    out[4:8] = (24 + len(payload)).to_bytes(4, "little")
    out[16:18] = op.to_bytes(2, "little")
    out[20:24] = b"\x00\x00\x00\x40"
    return bytes(out) + payload


def request_line(name, raw, window=64):
    """One fsr2: line, with the first bytes the kprobe window would carry."""
    cells = ",".join("0x%x" % b for b in raw[:window])
    return ("   %s-1213    [002] d....     9.860220: fsr2: (vfs_read+0x98/0x2e0 "
            " <- port_dev_read) size=0x%x data={%s}" % (name, len(raw), cells))


def request_line_two(name, raw, window=64):
    """The widened arm: two 64-byte windows, d0 then d1, joined in order.

    The request a cell boot stops on is 112 bytes, and its flag, offset, length
    and stamp sit past byte 64 - a capture with the single window cannot compare
    them, so the probe can be armed with two and the parser has to join them.
    """
    first = ",".join("0x%x" % b for b in raw[:window])
    second = ",".join("0x%x" % b for b in raw[window:2 * window])
    return ("   %s-1213    [002] d....     9.860220: fsr2: (vfs_read+0x98/0x2e0 "
            " <- port_dev_read) size=0x%x d0={%s} d1={%s}"
            % (name, len(raw), first, second))


def port_line(name, ts, op, items=()):
    """One fsw: line with a stamp the test chooses - the ports view reads it.

    kprobe_line above fixes its stamp, which is right for a record (a record
    normalises the stamps away) and wrong here: what the ports view is asked
    for is exactly the spacing of the stamps.
    """
    raw = bytearray(8)
    raw += (op | 0xFFFF0000).to_bytes(4, "little")
    raw += len(items).to_bytes(4, "little")
    for item in items:
        raw += len(item).to_bytes(4, "little")
        raw += item + b"\x00" * ((4 - len(item) % 4) % 4)
    cells = ",".join("0x%x" % b for b in raw[:64])
    return ("   %s-1206    [002] d....  %10.6f: fsw: (port_dev_write+0x0/0x4d8) "
            "cnt=0x%x b0={%s}" % (name, ts, len(raw), cells))


def _unstamped(line: str) -> str:
    """The same frame with no stamp - a trace line can arrive without one."""
    return re.sub(r"\s\d+\.\d+:\s", " ", line)


class PortsTests(unittest.TestCase):
    """Both ports in one capture: who wrote what, and where a burst ends.

    The property that matters is the one round fifty-one used: two captures
    that agree on a port's opening burst have the same digest for it, and a
    later frame - which differs boot to boot - does not move that digest.
    """

    def _census(self, lines, gap=None):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "cap.trace"
            path.write_text("\n".join(lines) + "\n")
            return B.port_census(path, B.DEFAULT_GAP if gap is None else gap)

    def test_a_capture_names_every_port_it_holds(self):
        census = self._census([
            port_line("ccci_rpcd_com", 9.82, 0x4014, [b"\x01" * 4]),
            port_line("ccci_fsd", 9.93, 0x1001, [b"\x02" * 4]),
            port_line("ccci_fsd", 9.94, 0x1005, [b"\x03" * 4]),
        ])
        self.assertEqual(census["order"], ["ccci_rpcd_com", "ccci_fsd"],
                         "the ports are listed in the order they first wrote")
        self.assertEqual(census["ports"]["ccci_fsd"]["frames"], 2)
        self.assertEqual(census["ports"]["ccci_fsd"]["bursts"], [2])
        self.assertEqual(census["schema"], B.SCHEMA + ".ports")

    def test_a_quiet_period_ends_a_burst(self):
        census = self._census([
            port_line("ccci_fsd", 10.0, 0x1001),
            port_line("ccci_fsd", 10.1, 0x1001),
            port_line("ccci_fsd", 11.0, 0x1001),
        ])
        self.assertEqual(census["ports"]["ccci_fsd"]["bursts"], [2, 1],
                         "1 s of quiet is a new burst, 0.1 s is not")

    def test_the_same_opening_burst_hashes_the_same_across_two_captures(self):
        opening = [port_line("ccci_rpcd_com", 9.80 + i / 1000.0, 0x4014,
                             [b"\x21\x00\x01\x80"]) for i in range(3)]
        first = self._census(opening + [
            port_line("ccci_rpcd_com", 20.0, 0x4014, [b"\x01" * 4])])
        second = self._census(opening + [
            port_line("ccci_rpcd_com", 30.0, 0x4014, [b"\xff" * 4])])
        self.assertEqual(first["ports"]["ccci_rpcd_com"]["first_burst_sha256"],
                         second["ports"]["ccci_rpcd_com"]["first_burst_sha256"],
                         "a frame past the first burst does not move the digest")
        moved = self._census([
            port_line("ccci_rpcd_com", 9.80, 0x4014, [b"\x21\x00\x01\x80"]),
            port_line("ccci_rpcd_com", 9.81, 0x4014, [b"\x21\x00\x02\x80"]),
            port_line("ccci_rpcd_com", 9.82, 0x4014, [b"\x21\x00\x03\x80"]),
        ])
        self.assertNotEqual(moved["ports"]["ccci_rpcd_com"]["first_burst_sha256"],
                            first["ports"]["ccci_rpcd_com"]["first_burst_sha256"],
                            "a byte inside the first burst does move it")

    def test_a_frame_without_a_stamp_is_outside_every_burst(self):
        """The digest must slice the frames the runs were counted from.

        A capture can hold a frame whose line carries no timestamp. The first
        form hashed sub up to the first burst size - the unfiltered list - so
        one unstamped frame at the head of a port moved the opening-burst
        digest of a capture that had not changed, and a comparison of two
        captures would have reported a difference that was the reader own.
        """
        stamped = [port_line("ccci_rpcd_com", 9.80 + i / 1000.0, 0x4014,
                             [b"\x21\x00\x01\x80"]) for i in range(3)]
        clean = self._census(stamped)
        mixed = self._census([_unstamped(stamped[0])] + stamped)
        self.assertEqual(mixed["ports"]["ccci_rpcd_com"]["unstamped"], 1)
        self.assertEqual(mixed["ports"]["ccci_rpcd_com"]["frames"], 4)
        self.assertEqual(
            mixed["ports"]["ccci_rpcd_com"]["first_burst_sha256"],
            clean["ports"]["ccci_rpcd_com"]["first_burst_sha256"],
            "an unstamped frame is not part of the burst it sits beside")

    def test_a_burst_repeating_at_one_size_is_named_as_one(self):
        lines = []
        for pass_no in range(3):
            base = 10.0 + pass_no * 2.0
            for i in range(2):
                lines.append(port_line("ccci_rpcd_com", base + i / 1000.0, 0x4014))
        census = self._census(lines)
        port = census["ports"]["ccci_rpcd_com"]
        self.assertEqual(port["bursts"], [2, 2, 2])
        self.assertEqual(port["uniform"], {"size": 2, "count": 3},
                         "three bursts of one size are the modem repeating a pass")
        uneven = self._census([
            port_line("ccci_rpcd_com", 10.0, 0x4014),
            port_line("ccci_rpcd_com", 10.001, 0x4014),
            port_line("ccci_rpcd_com", 12.0, 0x4014),
        ])
        self.assertIsNone(uneven["ports"]["ccci_rpcd_com"]["uniform"],
                          "two bursts of two sizes is not a uniform pass")

    def test_a_capture_with_no_stamp_is_a_usage_error(self):
        """A census of nothing exited 0, which reads as measured."""
        import argparse

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "nostamp.trace"
            path.write_text(chr(10).join(
                _unstamped(port_line("ccci_fsd", 10.0 + i, 0x1001))
                for i in range(3)) + chr(10))
            ns = argparse.Namespace(trace=str(path), gap=B.DEFAULT_GAP, json=False)
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                code = B.cmd_ports(ns)
        self.assertEqual(code, 2)
        self.assertIn("kernel stamp", stderr.getvalue())

    def test_an_unreadable_trace_is_a_usage_error(self):
        import argparse

        ns = argparse.Namespace(trace=str(Path(tempfile.gettempdir()) / "v5-no-such.trace"),
                                gap=B.DEFAULT_GAP, json=False)
        self.assertEqual(B.cmd_ports(ns), 2)


class RequestTests(unittest.TestCase):
    """The modem's own half of the wire.

    Every test here is about *not inventing a field*: the capture is a 64-byte
    window into a buffer the daemon reuses, so the frame's length word decides
    what is a field, and a loose write's payload bytes are not one.
    """

    def _run(self, tmp, left, right, comm_a="ccci_fsd", comm_b="lg6151m-mdfs",
             log_a=False, log_b=False):
        import argparse

        pa, pb = Path(tmp) / "a.trace", Path(tmp) / "b.trace"
        pa.write_text("\n".join(left) + "\n")
        pb.write_text("\n".join(right) + "\n")
        ns = argparse.Namespace(a=str(pa), b=str(pb), first=4, json=True,
                                comm_a=comm_a, comm_b=comm_b,
                                log_a=log_a, log_b=log_b)
        return B.cmd_requests(ns)

    def test_the_request_side_reads_the_fields_a_daemon_cannot_choose(self):
        raw = request_frame(0x1002, [b"\x01\x00\x00\x00", b"\x04\x00\x00\x00",
                                     b"\x00\x00\x00\x00"])
        shape = B.request_shape(raw[:64])
        self.assertEqual(shape["op"], "0x1002")
        self.assertEqual(shape["count"], 3)
        self.assertEqual(shape["handle"], 1)
        self.assertEqual(shape["elens"], [4, 4, 4])
        self.assertFalse(shape["loose"])
        self.assertEqual(shape["length"], len(raw))

    def test_a_residue_beyond_the_frame_length_is_not_a_field(self):
        # A close frame whose count says three elements, in a buffer that still
        # holds the previous frame's path.  The length word is what stops the
        # walk - without it the residue reads as two more element lengths.
        frame = request_frame(0x1005, [b"\x02\x00\x00\x00"], count=3)
        dirty = frame + b"\x00\x6e\x00\x76\x00\x5f\x00\x00"
        clean = frame + b"\x00" * 8
        self.assertEqual(B.request_shape(dirty[:64])["elens"], [4])
        self.assertEqual(B.request_shape(dirty[:64])["count"], 3)
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, [request_line("ccci_fsd", dirty)],
                                       [request_line("lg6151m-mdfs", clean)]), 0)

    def test_a_daemon_log_is_a_whole_frame_source(self):
        """A boot of our daemon leaves its requests in its own log.

        The log holds the frame whole where the kprobe holds a window, so a
        vendor trace can be compared against it - one source per side, and the
        comparison is of the same bytes off the wire.
        """
        raw = request_frame(0x1022, [b"\x02\x00\x00\x00", b"\x01" * 40])
        logged = ("mdfs.rx op=0x1022 name=cmptread len=%d hd=0 raw=%s"
                  % (len(raw), raw.hex()))
        other = request_frame(0x1001, [b"\x02\x00\x00\x00", b"\x01" * 40])
        other_logged = ("mdfs.rx op=0x1001 name=open len=%d hd=0 raw=%s"
                        " " % (len(other), other.hex()))
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, [request_line("ccci_fsd", raw)],
                                       [logged], log_b=True), 0)
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, [request_line("ccci_fsd", other)],
                                       [logged], log_b=True), 1)
        scratch = tempfile.mkdtemp()
        frames, census = B._log_frames(self._write(scratch, logged))
        self.assertEqual(census, {"mdfs.rx": 1})
        self.assertEqual(frames[0], raw)

    def _write(self, tmp, line):
        p = Path(tmp) / "one.log"
        p.write_text(line + "\n")
        return p

    def test_the_widened_arm_compares_the_bytes_past_the_sixty_fourth(self):
        """A 64-byte window cannot see a request's flag, offset or length.

        The request a cell boot stops on is 112 bytes and those fields sit past
        byte 64, so a comparison made with the single window is a comparison of
        the header only. Two windows are joined in order, and a byte only the
        second one carries is still a difference.
        """
        path = "Z:\\NVRA56C1012.log".encode("utf-16-le") + b"\x00\x00"
        # two elements whose lengths trade places: the frame is the same length,
        # so the length word agrees, and the first differing field (the second
        # element's length) sits at byte 64 - the first byte outside the window
        raw = request_frame(0x1022, [path, b"\x00\x07\x00\x00\x02\x00\x00\x00",
                                     b"\x01" * 8])
        other = request_frame(0x1022, [path, b"\x00\x07\x00\x00\x02\x00\x00\x00"
                                             b"\x03" * 4, b"\x01" * 4])
        self.assertGreater(len(raw), 64)
        seen = [request_line_two("ccci_fsd", raw),
                request_line_two("lg6151m-mdfs", other)]
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, [seen[0]], [seen[1]]), 1)
        blind = [request_line("ccci_fsd", raw), request_line("lg6151m-mdfs", other)]
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, [blind[0]], [blind[1]]), 0)

    def test_a_loose_write_is_judged_by_its_length_not_by_its_payload(self):
        same_length = [request_line("ccci_fsd", loose_request(b"A" * 40)),
                       request_line("lg6151m-mdfs", loose_request(b"B" * 40))]
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, same_length,
                                       list(reversed(same_length))), 0)
        one_byte = [request_line("ccci_fsd", loose_request(b"A" * 40)),
                    request_line("lg6151m-mdfs", loose_request(b"A" * 41))]
        with tempfile.TemporaryDirectory() as tmp:
            # A payload length the window cannot see is reported, not judged.
            self.assertEqual(self._run(tmp, one_byte, list(reversed(one_byte))), 0)

    def test_a_different_op_is_a_difference(self):
        left = [request_line("ccci_fsd", request_frame(0x100c, [b"\x18\x00\x00\x00"]))]
        right = [request_line("lg6151m-mdfs", request_frame(0x1001, [b"\x20\x00\x00\x00"]))]
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(self._run(tmp, left, right), 1)

    def test_the_census_names_who_read_the_port(self):
        raw = request_frame(0x1009, [b"\x01\x00\x00\x00"])
        frames = B._request_frames
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "a.trace"
            path.write_text("\n".join([request_line("ccci_fsd", raw),
                                       request_line("ccci_rpcd_com", raw)]) + "\n")
            got, census = frames(path, "ccci_fsd")
            self.assertEqual(len(got), 1)
            self.assertEqual(census["ccci_rpcd_com"], 1)


class StateTests(unittest.TestCase):
    def _snapshot(self, root, name):
        """One snapshot file per call: two snapshots of the same tree must not
        be the same file, or a comparison would silently compare a state with
        itself and pass."""
        rows = B.snapshot_tree(root)
        path = Path(root).parent / ("%s.tsv" % name)
        path.write_text(B.SNAPSHOT_HEADER + "\n"
                        + "".join("%s\t%d\t%d\t%o\t%s\n" % row for row in rows))
        return path

    def test_a_state_snapshot_round_trips(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "views"
            (root / "nvdata" / "md").mkdir(parents=True)
            (root / "nvdata" / "md" / "MT00A001").write_bytes(b"A" * 16)
            snap = self._snapshot(root, "one")
            rows = B._read_snapshot(snap)
            expected_mode = os.stat(root / "nvdata" / "md" / "MT00A001").st_mode & 0o777
        self.assertEqual(len(rows), 1)
        path, (size, _mtime, mode, sha) = next(iter(rows.items()))
        self.assertTrue(path.endswith("MT00A001"))
        self.assertEqual(size, 16)
        self.assertEqual(mode, expected_mode)
        self.assertEqual(len(sha), 64)

    def test_a_changed_byte_is_a_difference_and_a_touched_mtime_can_be_ignored(self):
        import argparse

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "views"
            (root / "md").mkdir(parents=True)
            target = root / "md" / "MT00B001"
            target.write_bytes(b"A" * 16)
            first = self._snapshot(root, "first")
            os.utime(target, (1_700_000_000, 1_700_000_000))
            touched = self._snapshot(root, "touched")
            target.write_bytes(b"B" * 16)
            changed = self._snapshot(root, "changed")

            def run(a, b, content_only=False):
                ns = argparse.Namespace(diff=[str(a), str(b)], json=False,
                                        content_only=content_only)
                return B.state_diff(ns)

            self.assertEqual(run(first, touched, content_only=True), 0,
                             "a restore that rewrites the same bytes is not a side effect")
            self.assertEqual(run(first, touched, content_only=False), 1,
                             "but it is reported when mtime is judged")
            self.assertEqual(run(first, changed), 1)

    def test_a_file_that_appeared_is_a_difference(self):
        import argparse

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "views"
            (root / "md").mkdir(parents=True)
            (root / "md" / "A").write_bytes(b"A")
            before = self._snapshot(root, "before")
            (root / "md" / "B").write_bytes(b"B")
            after = self._snapshot(root, "after")
            ns = argparse.Namespace(diff=[str(before), str(after)], json=False,
                                    content_only=False)
            self.assertEqual(B.state_diff(ns), 1)

    def test_the_remote_command_names_every_view_and_one_format(self):
        script = B.remote_script(["/mnt/vendor/nvdata/md", "/mnt/vendor/nvcfg"])
        self.assertIn("'/mnt/vendor/nvdata/md'", script)
        self.assertIn("'/mnt/vendor/nvcfg'", script)
        self.assertIn("sha256sum", script)
        self.assertNotIn("VIEWS", script)
        self.assertIn("\t".join(["%s"] * 5), script,
                      "five tab-separated columns, or the snapshot reader "
                      "splits the wrong fields")


@unittest.skipUnless((EVIDENCE / "vendor-tx-coldboot.trace").is_file(),
                     "the vendor cold-boot capture is not in _local")
class RealCaptureTests(unittest.TestCase):
    """The one captured vendor boot, read as a record.

    It is the only full boot captured at the port, and its per-op census was
    counted by hand in round forty-four. The numbers below are that census: if
    the tool's reading drifts, this fails.
    """

    def test_the_vendor_capture_reads_as_the_recorded_census(self):
        rec = B.record_vendor_trace(EVIDENCE / "vendor-tx-coldboot.trace",
                                    "ccci_fsd", 0x1000)
        counts = {}
        for entry in B._effective(rec["entries"]):
            counts[entry["op"]] = counts.get(entry["op"], 0) + 1
        self.assertEqual(counts["0x1001"], 283)
        self.assertEqual(counts["0x1002"], 327)
        self.assertEqual(counts["0x1004"], 70)
        self.assertEqual(counts["0x1009"], 70)
        self.assertEqual(counts["0x1022"], 724)
        self.assertEqual(counts["0x1003"], 734)
        self.assertEqual(counts["0x1010"], 27)
        self.assertEqual(counts["0x1007"], 1)
        self.assertGreaterEqual(rec["filter"]["skipped_frames"], 1,
                                "the responder writes through the same function")



CAPTURES = ("V1", "V1b", "C1", "C1b")


@unittest.skipUnless(all((PORTS / (name + ".trace")).is_file() for name in CAPTURES),
                     "the four round-46 captures are not in _local")
class RealPortsTests(unittest.TestCase):
    """The four captures of round forty-six, read as two ports on one clock.

    These are the numbers round fifty-one reasoned from, and the one that
    matters is the last: the responder's opening burst hashes the same in a
    vendor boot and in a cell boot. If either side drifts, this fails.
    """

    def test_a_vendor_boot_is_one_pass_of_the_modem(self):
        census = B.port_census(PORTS / "V1.trace")
        rpcd = census["ports"]["ccci_rpcd_com"]
        fsd = census["ports"]["ccci_fsd"]
        self.assertEqual(rpcd["frames"], 46)
        self.assertEqual(rpcd["bursts"], [45, 1],
                         "45 polls, then one late frame")
        self.assertEqual(fsd["frames"], 5444)
        self.assertEqual(fsd["bursts"], [14, 194, 5236],
                         "the vendor's file service runs its pass and leaves")

    def test_a_cell_boot_repeats_its_pass(self):
        census = B.port_census(PORTS / "C1.trace")
        rpcd = census["ports"]["ccci_rpcd_com"]
        mdfs = census["ports"]["lg6151m-mdfs"]
        self.assertEqual(rpcd["frames"], 720)
        self.assertEqual(rpcd["uniform"], {"size": 45, "count": 16},
                         "16 passes, 45 polls each")
        self.assertEqual(mdfs["bursts"][:4], [121, 32, 121, 32],
                         "121 replies, the modem's own assert window, 32 more")
        self.assertEqual(len(mdfs["bursts"]), 31,
                         "sixteen passes' worth of 121, fifteen of 32")

    def test_the_two_configurations_answer_the_polls_identically(self):
        """One digest for the RPC responder across all four captures.

        Two vendor-pair boots and two cell boots (V1, V1b, C1, C1b): the
        responder opening burst is the same 45 polls in every one of them,
        which is what makes the second port not the place a cell boot parts
        company. The digest is the one the round fifty-one record quotes.
        """
        digests, windows = {}, {}
        for name in CAPTURES:
            port = B.port_census(PORTS / (name + ".trace"))["ports"]["ccci_rpcd_com"]
            digests[name] = port["first_burst_sha256"]
            windows[name] = port["window_bytes"]
        self.assertEqual(len(set(digests.values())), 1, digests)
        self.assertTrue(digests["V1"].startswith("de1de149"), digests["V1"])
        self.assertEqual(set(windows.values()), {128})
