#!/usr/bin/env python3
"""Compare two boots of the CCCI file service, and the views they leave behind.

Two questions this answers, and it answers only these:

1. **Where do two boots stop agreeing on the wire?** Both the vendor daemon
   and this one write their replies through the same kernel function, so a
   kprobe on it records the same thing for both: one line per reply frame,
   with the frame's first bytes. A daemon's own log records the same frames
   with a little more context. 'record' turns either source into one
   normalised exchange list, and 'diff' aligns two of them. What is compared
   is the *shape* of each reply - the op word's upper half, the count word and
   the element lengths - never the values: handles, sizes, offsets and the
   modem's cached stamp differ between two healthy boots, so a value
   difference is context, not a defect (round forty-four measured exactly
   that: same op, same shape, different numbers, both boots healthy).
   Element values are kept and printed under --values for the reader who
   needs them, and they never change the exit code.

2. **Does a daemon leave the views in the same state?** The substitution
   protocol's first part names "file and port side effects" and rounds
   thirty-nine to forty-five compared only the bytes on the wire. 'state'
   records path, size, mtime, mode and sha256 for every file under the vendor
   views, and 'state --diff' names what a boot added, removed or changed. This
   is what separates "the daemon answered correctly" from "the daemon answered
   correctly and the modem is now reading a different disk".

3. **Do the two boots' modems ask for the same thing?** The wire has two
   sides and every comparison above reads the daemon's half. 'requests'
   reads the modem's half - the frames a daemon *read* off the port - and
   compares the fields a daemon cannot choose: the op, its count, the handle,
   and the length of every element that is not a write's payload. A write's
   payload length is reported and not judged, because the payload sits outside
   the 64-byte kprobe window; the modem's own trace text is the one thing
   measured to make that length differ between two boots.

4. **Which port wrote what, and where does a pass begin?** A kprobe on
   `port_dev_write` fires for every daemon that answers the modem, so one
   capture already holds both ports - the file service and the RPC responder.
   'ports' counts the frames per port, reports the first and last stamp of each
   and splits its stream into bursts, a burst ending where a quiet period longer
   than --gap sits. That is how a boot shows its own structure: the modem runs
   one pass - the DRDI polls first, then a fixed number of file operations - and
   a boot that keeps repeating the same burst is a boot whose pass keeps failing.
   Round fifty-one read four captures this way: the vendor boot answers 45 polls
   once (and one late frame), the cell boot answers the same 45 sixteen times,
   and behind them the file service runs its 153 operations per pass - one burst
   at --gap 1.0, two at 0.5, which is why the gap is a parameter.

What it does not do: it does not replay (that is fsd_replay.py), it does not
talk to the device beyond the read-only state command, and it does not judge
whether a boot was healthy - it says where two boots differ and leaves the
cause to the investigation.

Sources it can record from
--------------------------
* --daemon-log    the lg6151m-mdfs log: "mdfs.tx op=.. len=.. head=.." lines.
* --vendor-trace  a kprobe capture of port_dev_write: "fsw: .. cnt=.. b0={..}".

The request side is read by 'requests' directly, from either of two sources:
a kprobe capture of port_dev_read ("fsr2: .. size=.. data={..}"), or a lg6151m-mdfs
log ("mdfs.rx .. raw=.."), which holds each frame whole instead of windowed.
One source per side - --log-a / --log-b say which - because a vendor boot leaves
no daemon log and our boot leaves no trace unless one was armed. It is not turned
into an exchange record, because what a request comparison needs - the raw first
bytes of each frame - is exactly what a record normalises away.

A kprobe on that function also catches the RPC responder, which writes its own
frames through it, so the vendor record filters by comm name and by op family
(the file service is 0x10xx, the responder 0x4xxx). Both filters are written
into the record so a later reader knows what was left out.

Frames that continue a stream (op 0x1003, count 0) are kept in the record and
collapsed by 'diff': the vendor sends a 43,808-byte read as twelve frames and
a truncated one as fewer, and comparing frame counts would attribute a
difference in the modem's own reading to the daemon.

Exit codes: 0 agree, 1 differ, 2 usage or unreadable input.
"""
from __future__ import annotations

import argparse
import difflib
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

try:
    import sshopts
except ImportError:  # imported as tools.devkit.fsd_bootdiff (host tests)
    from . import sshopts

SCHEMA = "v5.fsd.bootdiff.v1"

# The vendor views the file service owns, and the directory the modem keeps its
# own configuration in. Kept in one place: the state comparison, the docstring
# and the tests all read this list.
DEFAULT_VIEWS = (
    "/mnt/vendor/nvdata/md",
    "/mnt/vendor/protect_f/md",
    "/mnt/vendor/protect_s/md",
    "/mnt/vendor/nvcfg",
)

TX_RE = re.compile(r"^mdfs\.tx op=0x([0-9a-fA-F]+) len=(\d+)(?: head=([0-9a-fA-F]*))?")
CTX_DAEMON_RE = re.compile(
    r"^mdfs\.(open|cmpt|move|createdir|removedir|restore|seek|bulk|size)\b")
VENDOR_RE = re.compile(
    r"(\S+)-(\d+)\s+\[\d+\][^:]*:\s+fsw: \(port_dev_write[^)]*\)\s+"
    r"cnt=0x([0-9a-fA-F]+)\s+b0=\{([^}]*)\}(?:\s+b1=\{([^}]*)\})?"
)

# The same frame with no kernel stamp on the line. Every kprobe line carries
# one, so this is the fallback for a capture that lost it - and it exists
# because the alternative is worse: the pattern that requires a stamp drops
# such a line, and a census that silently omits a frame is not a census.
VENDOR_UNSTAMPED_RE = re.compile(
    r"(\S+)-(\d+)\s+\[\d+\]\s+(?:[^:\n]*\s+)?fsw: \(port_dev_write[^)]*\)\s+"
    r"cnt=0x([0-9a-fA-F]+)\s+b0=\{([^}]*)\}(?:\s+b1=\{([^}]*)\})?"
)

# The other half of the wire: one line per frame the daemon *read*, with the
# frame's first 64 bytes. The probe fires for every caller of port_dev_read,
# so the RPC responder appears in the same file - the comm filter and the op
# family (0x10xx is the file service) are what keep them apart.
# Two probe arms are in use: one 64-byte window ("data="), and two of them
# ("d0="/"d1=") for the frames a 64-byte window cannot hold - the one request a
# cell boot stops on is 112 bytes, and its flag, offset, length and stamp sit
# past byte 64. Both arms are read here and joined in order.
REQ_RE = re.compile(
    r"(\S+)-(\d+)\s+\[\d+\][^:]*:\s+fsr2: \(vfs_read[^)]*\)\s+"
    r"size=0x([0-9a-fA-F]+)\s+"
    r"(?:data=\{([^}]*)\}|d0=\{([^}]*)\}(?:\s+d1=\{([^}]*)\})?)"
)


def rd32(buf: bytes, off: int) -> int:
    return int.from_bytes(buf[off:off + 4], "little")


def _hex_bytes(text: str) -> bytes:
    text = (text or "").strip()
    return bytes.fromhex(text) if text and len(text) % 2 == 0 else b""


def _kprobe_bytes(b0: str, b1: str) -> bytes:
    """The two 64-byte kprobe windows, each written as a list of 0x.. cells.

    The second window is cut off by the trace line's own length limit, so only
    the cells that are whole are taken - the record keeps what it saw and says
    how much that was.
    """
    out = bytearray()
    for window in (b0, b1):
        cells = re.findall(r"0x([0-9a-fA-F]{1,2})", window or "")
        out.extend(int(c, 16) for c in cells)
    return bytes(out)


def reply_shape(buf: bytes, opid: int):
    """Read op word, count and element lengths out of a reply frame.

    The op word is found, not assumed at a fixed offset: this daemon's log
    prints its buffer from a different starting point than the kernel buffer
    the vendor's kprobe sees (eight bytes apart, measured on both captures),
    and a shape that silently read one frame's count as another frame's
    element length would be worse than no instrument at all. The word is
    identified by its own contents - the low half is the op id the caller
    already knows, the high half is 0 (request side) or 0xffff (reply side).
    """
    limit = min(len(buf), 48)
    for off in range(0, max(limit - 3, 0), 4):
        word = rd32(buf, off)
        if (word & 0xFFFF) != opid or (word >> 16) not in (0, 0xFFFF):
            continue
        count = rd32(buf, off + 4) if len(buf) >= off + 8 else None
        if count is not None and count > 64:
            count = None  # this daemon's own log says the count can be text
        elens = []
        words = []
        truncated = False
        pos = off + 8
        for _ in range(count or 0):
            if pos + 4 > len(buf):
                truncated = True
                break
            ln = rd32(buf, pos)
            elens.append(ln)
            body = pos + 4
            if body + ln <= len(buf):
                words.extend(rd32(buf, body + k)
                             for k in range(0, max(min(ln, 8) - 3, 0), 4))
                pos = body + ((ln + 3) & ~3)
            else:
                truncated = True
                break
        return {"op_word": word, "count": count, "elens": elens,
                "words": words, "truncated": truncated}
    return None


def _continuation(opid: int, count, prev_op) -> bool:
    """Is this frame a later part of the reply the previous frame started?

    A reply that does not fit one 3,476-byte frame leaves as several: the first
    carries the packet count, the rest carry count 0 (measured on the vendor's
    own streamed 0x1003 reads, and on its streamed 0x1022 reads too - a
    4,566-byte composite read leaves as one frame with count 4 and one with
    count 0). A streamed frame is therefore one whose count is 0 *and* whose op
    is the op of the frame before it: an op that legitimately answers an empty
    list (0x1017, which closes every handle) follows a different op and stays
    an exchange of its own. A frame too short to carry a count is judged by its
    neighbour, and the record keeps the flag it decided on.
    """
    if count is not None:
        return count == 0 and prev_op == opid
    return prev_op == opid and opid == 0x1003


# The daemon's own log: every request it read, whole rather than windowed.
# "mdfs.rx op=0x1022 name=cmptread len=112 hd=.. raw=<the frame>".
LOG_RE = re.compile(r"^mdfs\.rx\b.*?\braw=([0-9a-fA-F]+)")


WRITE_OPS = ("0x1004", "0x1024")


def _trace_frames(path: Path, comm: str):
    """The frames one kprobe capture holds, with the census of who read them.

    The census is not decoration: the same probe fires for the RPC responder,
    and one cell boot had thirty times the responder traffic of the vendor's
    ([round forty-seven] in the contract). A comparison that mixed the two
    would report the responder's retries as a file-service difference.
    """
    frames, census = [], {}
    for raw in path.read_text(errors="replace").splitlines():
        m = REQ_RE.search(raw)
        if not m:
            continue
        who = m.group(1)
        census[who] = census.get(who, 0) + 1
        if comm and not who.startswith(comm):
            continue
        windows = [m.group(4), m.group(5), m.group(6)]
        buf = b"".join(bytes(int(c, 16) for c in re.findall(r"0x([0-9a-fA-F]{1,2})", w))
                       for w in windows if w)
        frames.append(buf)
    return frames, census


def _log_frames(path: Path):
    """The request frames a lg6151m-mdfs log recorded - whole, not windowed.

    This is the second source, and for one direction it is the only one: a boot
    of our daemon leaves no kprobe behind unless one was armed, but it logs every
    request it read ("mdfs.rx ... raw=") with the frame intact. The vendor leaves
    no such log, so a vendor-against-our comparison pairs its trace with this log
    - the shapes are comparable because both are the same bytes off the wire.
    """
    frames = []
    for raw in path.read_text(errors="replace").splitlines():
        m = LOG_RE.match(raw)
        if m:
            frames.append(bytes.fromhex(m.group(1)))
    return frames, {"mdfs.rx": len(frames)}


def _request_frames(path: Path, comm: str, source: str = "trace"):
    """Every request frame one capture holds, from either source."""
    if source == "log":
        return _log_frames(path)
    return _trace_frames(path, comm)


def request_shape(buf: bytes):
    """The fields a request carries, bounded by the frame's own length word.

    Word 4 of the port header is the frame's own length (measured in round
    forty-three), and it is what makes this parse honest: the kprobe window is
    64 bytes wide and the daemon reuses one buffer, so everything past the
    frame's length is the *previous* frame's residue - the capture shows a
    close frame still carrying the write's payload length. Elements are read as
    the wire frames them, (u32 length, bytes padded to four), and a length word
    that falls outside the window stops the walk instead of being invented.
    """
    if len(buf) < 24:
        return None
    length = rd32(buf, 4)
    opid = None
    for off in range(0, max(min(len(buf), 48) - 3, 0), 4):
        word = rd32(buf, off)
        if (word >> 16) in (0, 0xFFFF) and (word & 0xF000) == 0x1000:
            opid = word & 0xFFFF
            break
    if opid is None:
        return None
    count = rd32(buf, 20)
    loose = opid in [int(op, 16) for op in WRITE_OPS] and count > 64
    if count > 64:
        count = None
    elens, pos = [], 24
    for _ in range(count or 0):
        if pos + 4 > min(len(buf), length):
            break
        ln = rd32(buf, pos)
        elens.append(ln)
        pos += 4 + ((ln + 3) & ~3)
    return {"length": length, "op": "0x%04x" % opid, "count": count,
            "elens": elens, "loose": loose,
            "handle": int.from_bytes(buf[28:32], "little", signed=True)
            if len(buf) >= 32 else None,
            "bytes": buf[:min(length, len(buf))]}


def _semantic(shape):
    """What a daemon cannot choose; a write's payload is not in it.

    A *loose* write - op 0x1004/0x1024 whose count word is not a count at all,
    because the frame carries payload only - has no fields past its op: the
    words this window shows there are the payload's own bytes. Judging them as
    a handle would turn the first byte of a trace line into a defect.
    """
    if shape is None:
        return None
    if shape["loose"]:
        return (shape["op"], "loose")
    els = shape["elens"]
    keep = 1 if shape["op"] in WRITE_OPS else len(els)
    return (shape["op"], shape["count"], shape["handle"], tuple(els[:keep]))


def _payload(shape):
    """The element lengths the daemon did not choose but this window cannot see."""
    if shape is None:
        return ()
    if shape["loose"]:
        return (shape["length"],)
    if shape["op"] not in WRITE_OPS:
        return ()
    return (shape["length"],) + tuple(shape["elens"][1:])


def _fmt_request(shape):
    if shape is None:
        return "undecodable (no 0x10xx op word in the window)"
    return ("%s%s count=%s elens=%s hd=%s len=%s"
            % (shape["op"], " loose" if shape["loose"] else "",
               shape["count"], shape["elens"], shape["handle"], shape["length"]))


def _reportable(shape):
    """The shape without its bytes: a report is text, and json has no bytes."""
    return {k: v for k, v in shape.items() if k != "bytes"}


def cmd_requests(args) -> int:
    source_a = "log" if getattr(args, "log_a", False) else "trace"
    source_b = "log" if getattr(args, "log_b", False) else "trace"
    left, census_a = _request_frames(Path(args.a), args.comm_a, source_a)
    right, census_b = _request_frames(Path(args.b), args.comm_b, source_b)
    n = min(len(left), len(right))
    semantic, payload, unknown = [], [], 0
    for i in range(n):
        one, two = request_shape(left[i]), request_shape(right[i])
        if one is None or two is None:
            unknown += 1
            continue
        if _semantic(one) != _semantic(two):
            semantic.append((i, one, two))
        elif _payload(one) != _payload(two):
            payload.append((i, one, two))
    report = {"a": str(args.a), "b": str(args.b),
              "comm_a": args.comm_a, "comm_b": args.comm_b,
              "frames_a": len(left), "frames_b": len(right),
              "census_a": census_a, "census_b": census_b,
              "compared": n, "semantic": len(semantic),
              "payload_length": len(payload), "unknown": unknown,
              "first_semantic": [{"index": i, "a": _reportable(one),
                                  "b": _reportable(two)}
                                 for i, one, two in semantic[:args.first]],
              "first_payload": [{"index": i, "a": _reportable(one),
                                 "b": _reportable(two)}
                                for i, one, two in payload[:args.first]],
              "verdict": "differ" if semantic else "agree"}
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print("A: %s comm=%s %d request frames (%s)"
              % (args.a, args.comm_a or "any", len(left),
                 ", ".join("%s %d" % kv for kv in sorted(census_a.items())) or "-"))
        print("B: %s comm=%s %d request frames (%s)"
              % (args.b, args.comm_b or "any", len(right),
                 ", ".join("%s %d" % kv for kv in sorted(census_b.items())) or "-"))
        print("compared %d frames: semantic differences %d, payload-length"
              " differences %d (not judged), undecodable %d"
              % (n, len(semantic), len(payload), unknown))
        for item in report["first_semantic"]:
            print("\nSEMANTIC #%d\n  A %s\n  B %s"
                  % (item["index"], _fmt_request(item["a"]),
                     _fmt_request(item["b"])))
        for item in report["first_payload"]:
            print("  payload-length #%d  A %s  B %s"
                  % (item["index"], _payload(item["a"]), _payload(item["b"])))
        print("\nverdict: %s" % report["verdict"])
    return 1 if semantic else 0


# ---- the ports, as one timeline ------------------------------------------
#
# The kprobe on port_dev_write fires for every daemon that answers the modem,
# so one capture already holds both ports. Round fifty-one needed them
# together: if the RPC stage were where a cell boot parts company, the
# responder's frames would differ before the file service reaches its own
# first difference - and they do not (45 opening polls, byte for byte, in both
# boots). What the two ports *do* show is the modem's own pass, because every
# pass starts by arming the DRDI stage: one burst of polls, then a fixed
# number of file operations, and a restart when the pass fails.

TIMESTAMP_RE = re.compile(r"\s(\d+\.\d+):\s")
DEFAULT_GAP = 0.5


def vendor_frame(line: str):
    """The frame a trace line carries, stamped or not.

    The stamp belongs to the kernel, which writes it on every line the
    emits, so the unstamped form is the rare one - but a frame the reader
    cannot time is still a frame it must count, or the census becomes a
    count of the lines that happened to be stamped.
    """
    return VENDOR_RE.search(line) or VENDOR_UNSTAMPED_RE.search(line)


def port_frames(path: Path) -> list[dict]:
    """Every write frame a capture holds: who wrote it, when, and its bytes.

    The stamp is the kernel's, so two ports in one file share one clock -
    which is the whole reason this view reads a capture rather than a daemon
    log: a log's own clock is the daemon's, and the two daemons are different
    processes.
    """
    out = []
    for line in path.read_text(errors="replace").splitlines():
        m = vendor_frame(line)
        if not m:
            continue
        stamp = TIMESTAMP_RE.search(line)
        out.append({"comm": m.group(1),
                    "ts": float(stamp.group(1)) if stamp else None,
                    "cnt": int(m.group(3), 16),
                    "buf": _kprobe_bytes(m.group(4), m.group(5))})
    return out


def bursts_of(stamps, gap: float = DEFAULT_GAP):
    """Split one port's stamps into bursts - the runs a quiet period separates.

    The threshold is a parameter because the two ports answer at different
    rates: the DRDI polls arrive about a millisecond apart, and the modem's
    own restart leaves seconds of silence. A view that hard-coded one number
    would either merge two passes or split one.
    """
    if not stamps:
        return []
    out, current = [], [stamps[0]]
    for before, after in zip(stamps, stamps[1:], strict=False):
        if after - before > gap:
            out.append(current)
            current = [after]
        else:
            current.append(after)
    out.append(current)
    return out


def _burst_digest(frames) -> str:
    """One hash over a burst's frames, so two captures can be compared.

    Each frame is prefixed with its own length: the kprobe window is cut by
    the trace line's limit, and a digest that ran the bytes together would
    call two different windows the same.
    """
    h = hashlib.sha256()
    for frame in frames:
        h.update(len(frame).to_bytes(4, "little"))
        h.update(frame)
    return h.hexdigest()


def port_census(path: Path, gap: float = DEFAULT_GAP) -> dict:
    """What each port wrote in one capture, and how its stream split up."""
    frames = port_frames(path)
    stamped_frames = [f for f in frames if f["ts"] is not None]
    by_port = {}
    for frame in frames:
        by_port.setdefault(frame["comm"], []).append(frame)
    ports, firsts = {}, []
    for comm, sub in by_port.items():
        # The digest has to slice the frames the runs were counted from.
        # A frame with no stamp is not in stamps, and the first form sliced
        # sub - the unfiltered list - so one unstamped frame at the head of
        # a port made the first-burst digest a hash of a different set of
        # frames in the two captures being compared.
        stamped = [f for f in sub if f["ts"] is not None]
        stamps = [f["ts"] for f in stamped]
        runs = bursts_of(stamps, gap)
        sizes = [len(run) for run in runs]
        head = stamped[:sizes[0]] if runs else []
        uniform = ({"size": sizes[0], "count": len(sizes)}
                   if len(sizes) >= 3 and len(set(sizes)) == 1 else None)
        ports[comm] = {
            "frames": len(sub),
            "unstamped": len(sub) - len(stamped),
            "first": round(stamps[0], 6) if stamps else None,
            "last": round(stamps[-1], 6) if stamps else None,
            "span": round(stamps[-1] - stamps[0], 3) if len(stamps) > 1 else 0.0,
            "window_bytes": max((len(f["buf"]) for f in sub), default=0),
            "bursts": sizes,
            "first_burst_sha256": (_burst_digest([f["buf"] for f in head])
                                   if head else None),
            "uniform": uniform,
        }
        firsts.append((ports[comm]["first"] if stamps else 0.0, comm))
    return {"schema": SCHEMA + ".ports", "path": str(path), "gap": gap,
            "frames": len(frames), "stamped": len(stamped_frames),
            "ports": ports, "order": [c for _, c in sorted(firsts)]}


def _sizes(sizes, limit: int = 8) -> str:
    """The burst sizes, with the tail elided so a sixteen-pass boot still fits."""
    if not sizes:
        return "-"
    if len(sizes) <= limit:
        return ",".join(str(n) for n in sizes)
    return ",".join(str(n) for n in sizes[:limit]) + ",... (%d bursts)" % len(sizes)


def cmd_ports(args) -> int:
    try:
        census = port_census(Path(args.trace), args.gap)
    except OSError as exc:
        print("ports: cannot read %s: %s" % (args.trace, exc), file=sys.stderr)
        return 2
    if not census["stamped"]:
        # Every burst is measured on the kernel clock. A file with
        # frames and no readable stamp is not this capture, and reporting
        # bursts - with exit 0 read as "measured, nothing to say".
        print("ports: no frame in %s carries a kernel stamp (frames %d);"
              " is this a port_dev_write capture?"
              % (census["path"], census["frames"]), file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(census, indent=2, sort_keys=True))
        return 0
    print("trace %s (a quiet period longer than %.2f s ends a burst)"
          % (census["path"], census["gap"]))
    for comm in census["order"]:
        port = census["ports"][comm]
        print("  %-16s frames %-5d span %8.3fs  bursts %-3d sizes %s"
              % (comm, port["frames"], port["span"], len(port["bursts"]),
                 _sizes(port["bursts"])))
        print("      first %.6f  last %.6f  window %d bytes"
              % (port["first"] or 0.0, port["last"] or 0.0, port["window_bytes"]))
        if port["unstamped"]:
            print("      %d frame(s) carry no stamp and are outside every"
                  " burst" % port["unstamped"])
        if port["uniform"]:
            print("      %d frames every burst, %d bursts - one pass, repeated"
                  % (port["uniform"]["size"], port["uniform"]["count"]))
        if port["first_burst_sha256"]:
            print("      first burst sha256 %s" % port["first_burst_sha256"])
    return 0


def _entry(i: int, opid: int, shape, frame_len, head_bytes: int, cont: bool) -> dict:
    return {"i": i, "op": "0x%04x" % opid, "frame_len": frame_len,
            "count": shape["count"] if shape else None,
            "elens": shape["elens"] if shape else None,
            "words": shape["words"] if shape else [],
            "op_word": shape["op_word"] if shape else None,
            "truncated": bool(shape and shape["truncated"]),
            "head_bytes": head_bytes, "continuation": cont}


def record_daemon_log(path: Path) -> dict:
    entries = []
    context = []
    prev_op = None
    for raw in path.read_text(errors="replace").splitlines():
        line = raw.rstrip("\n")
        m = TX_RE.match(line)
        if m:
            opid = int(m.group(1), 16)
            head = _hex_bytes(m.group(3) or "")
            shape = reply_shape(head, opid)
            count = shape["count"] if shape else None
            entries.append(_entry(len(entries) + 1, opid, shape, int(m.group(2)),
                                  len(head), _continuation(opid, count, prev_op)))
            prev_op = opid
            continue
        if CTX_DAEMON_RE.match(line):
            context.append(line)
    return {"schema": SCHEMA, "source": "lg6151m-mdfs-log", "path": str(path),
            "filter": {}, "entries": entries, "context": context}


def record_vendor_trace(path: Path, comm: str, family: int) -> dict:
    entries = []
    prev_op = None
    skipped = 0
    for raw in path.read_text(errors="replace").splitlines():
        m = vendor_frame(raw)
        if not m:
            continue
        if comm and not m.group(1).startswith(comm):
            skipped += 1
            continue
        buf = _kprobe_bytes(m.group(4), m.group(5))
        # The op word is what says which family this frame belongs to: the
        # kprobe sees both daemons, and the file service is the 0x10xx one.
        opid = None
        for off in range(0, max(min(len(buf), 48) - 3, 0), 4):
            word = rd32(buf, off)
            if (word >> 16) in (0, 0xFFFF) and (word & 0xF000) == family:
                opid = word & 0xFFFF
                break
        if opid is None:
            skipped += 1
            continue
        shape = reply_shape(buf, opid)
        count = shape["count"] if shape else None
        entries.append(_entry(len(entries) + 1, opid, shape, None, len(buf),
                              _continuation(opid, count, prev_op)))
        prev_op = opid
    return {"schema": SCHEMA, "source": "vendor-kprobe", "path": str(path),
            "filter": {"comm": comm, "op_family": "0x%04x" % family,
                       "skipped_frames": skipped},
            "entries": entries, "context": []}


def record_vendor_dmesg(path: Path) -> dict:
    """The vendor daemon's own op log, for context around a divergence.

    It is not aligned with the frames: it carries the paths and the return
    codes, the frames carry the shapes, and both are needed to read a boot.
    """
    context = []
    for raw in path.read_text(errors="replace").splitlines():
        if "ccci_fsd:" in raw:
            context.append(raw.split("ccci_fsd:", 1)[1].strip())
    return {"schema": SCHEMA, "source": "vendor-dmesg", "path": str(path),
            "filter": {}, "entries": [], "context": context}


def _load(path: Path) -> dict:
    data = json.loads(path.read_text())
    if data.get("schema") != SCHEMA:
        raise SystemExit("%s: not a %s record" % (path, SCHEMA))
    return data


def _effective(entries) -> list:
    return [e for e in entries if not e.get("continuation")]


def _shape_of(entry: dict):
    if entry.get("count") is None and not entry.get("elens"):
        return None
    return ((entry.get("op_word") or 0) >> 16, entry.get("count"),
            tuple(entry.get("elens") or ()))


def cmd_diff(args) -> int:
    a, b = _load(Path(args.a)), _load(Path(args.b))
    ea, eb = _effective(a["entries"]), _effective(b["entries"])
    sa = [e["op"] for e in ea]
    sb = [e["op"] for e in eb]

    prefix = 0
    for x, y in zip(sa, sb, strict=False):
        if x != y:
            break
        prefix += 1

    report = {"a": str(args.a), "b": str(args.b),
              "source_a": a["source"], "source_b": b["source"],
              "frames_a": len(a["entries"]), "frames_b": len(b["entries"]),
              "stream_frames_a": len(a["entries"]) - len(ea),
              "stream_frames_b": len(b["entries"]) - len(eb),
              "ops_a": len(ea), "ops_b": len(eb),
              "divergences": [],
              "shapes": {"same": 0, "differ": [], "unknown": 0,
                         "past_prefix": 0},
              "values": []}

    matcher = difflib.SequenceMatcher(a=sa, b=sb, autojunk=False)
    for tag, i1, i2, j1, j2 in matcher.get_opcodes():
        if tag == "equal":
            # Shapes are compared only inside the common prefix - the run of
            # exchanges the two boots agree on before anything differs. Past a
            # divergence the two boots are doing different things (one is
            # rebooting a record pass, the other is twelve megabytes into bulk
            # reads), and pairing two 0x1022 answers by index there would report
            # the difference between two *files* as a difference between two
            # daemons. Those positions are counted and left alone.
            for k in range(i2 - i1):
                if i1 + k >= prefix:
                    report["shapes"]["past_prefix"] += 1
                    continue
                left, right = ea[i1 + k], eb[j1 + k]
                one, two = _shape_of(left), _shape_of(right)
                if one is None or two is None:
                    report["shapes"]["unknown"] += 1
                    continue
                common = min(len(one[2]), len(two[2]))
                same = (one[0] == two[0] and one[1] == two[1]
                        and one[2][:common] == two[2][:common])
                if same:
                    report["shapes"]["same"] += 1
                    if args.values and left.get("words") != right.get("words"):
                        n = min(len(left.get("words") or []),
                                len(right.get("words") or []))
                        diff = [k2 for k2 in range(n)
                                if left["words"][k2] != right["words"][k2]]
                        report["values"].append({
                            "op": left["op"], "index_a": left["i"],
                            "index_b": right["i"],
                            "words": {str(k2): [left["words"][k2], right["words"][k2]]
                                      for k2 in diff[:6]}})
                else:
                    report["shapes"]["differ"].append({
                        "op": left["op"], "index_a": left["i"],
                        "index_b": right["i"],
                        "a": {"op_word": left.get("op_word"),
                              "count": left.get("count"),
                              "elens": left.get("elens"),
                              "truncated": left.get("truncated")},
                        "b": {"op_word": right.get("op_word"),
                              "count": right.get("count"),
                              "elens": right.get("elens"),
                              "truncated": right.get("truncated")}})
            continue
        report["divergences"].append(
            {"kind": tag, "a_from": i1, "a_to": i2, "b_from": j1, "b_to": j2,
             "a": [{"i": e["i"], "op": e["op"], "count": e.get("count"),
                    "elens": e.get("elens")} for e in ea[i1:min(i2, i1 + args.first)]],
             "b": [{"i": e["i"], "op": e["op"], "count": e.get("count"),
                    "elens": e.get("elens")} for e in eb[j1:min(j2, j1 + args.first)]],
             "a_more": max(0, (i2 - i1) - args.first),
             "b_more": max(0, (j2 - j1) - args.first)})

    report["common_prefix"] = prefix
    bad = bool(report["divergences"]) or bool(report["shapes"]["differ"])
    report["verdict"] = "differ" if bad else "agree"

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print("A: %s %s (%d frames, %d ops after %d stream continuations)"
              % (report["source_a"], report["a"], report["frames_a"],
                 report["ops_a"], report["stream_frames_a"]))
        print("B: %s %s (%d frames, %d ops after %d stream continuations)"
              % (report["source_b"], report["b"], report["frames_b"],
                 report["ops_b"], report["stream_frames_b"]))
        print("common prefix: %d ops; shapes same %d, unknown %d, differ %d"
              " (%d aligned positions past the divergence, not judged)"
              % (prefix, report["shapes"]["same"], report["shapes"]["unknown"],
                 len(report["shapes"]["differ"]), report["shapes"]["past_prefix"]))
        for block in report["divergences"]:
            print("\n%s at A[%d:%d] B[%d:%d]"
                  % (block["kind"].upper(), block["a_from"], block["a_to"],
                     block["b_from"], block["b_to"]))
            for side in ("a", "b"):
                for entry in block[side]:
                    print("  %s #%d %s count=%s elens=%s"
                          % (side.upper(), entry["i"], entry["op"],
                             entry["count"], entry["elens"]))
                if block[side + "_more"]:
                    print("  %s ... %d more" % (side.upper(), block[side + "_more"]))
        for item in report["shapes"]["differ"][:args.first]:
            print("\nSHAPE A#%d B#%d %s\n  A count=%s elens=%s\n  B count=%s elens=%s"
                  % (item["index_a"], item["index_b"], item["op"],
                     item["a"]["count"], item["a"]["elens"],
                     item["b"]["count"], item["b"]["elens"]))
        if report["values"]:
            print("\nvalues that differ (context, not a defect signal): %d"
                  % len(report["values"]))
            for item in report["values"][:args.first]:
                print("  %s A#%d B#%d %s"
                      % (item["op"], item["index_a"], item["index_b"], item["words"]))
        print("\nverdict: %s" % report["verdict"])
    return 1 if bad else 0


SNAPSHOT_HEADER = "#path\tsize\tmtime\tmode\tsha256"


def _sha_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot_tree(root: Path) -> list:
    rows = []
    for dirpath, _dirnames, filenames in os.walk(root):
        for name in filenames:
            full = Path(dirpath) / name
            try:
                st = full.stat()
            except OSError:
                continue
            rows.append((str(full), st.st_size, int(st.st_mtime),
                         st.st_mode & 0o777, _sha_file(full)))
    rows.sort()
    return rows


REMOTE_STATE = r"""
for r in VIEWS; do
  [ -d "$r" ] || continue
  find "$r" -type f | while read -r f; do
    set -- $(stat -c 'STATFMT' "$f" 2>/dev/null)
    [ -n "$1" ] || continue
    printf 'FMT\n' "$f" "$1" "$2" "$3" "$(sha256sum "$f" | cut -d' ' -f1)"
  done
done
"""


def remote_script(paths) -> str:
    return (REMOTE_STATE
            .replace("VIEWS", " ".join("'%s'" % p for p in paths))
            .replace("STATFMT", "%s %Y %a")
            .replace("FMT", "\t".join(["%s"] * 5)))


def snapshot_ssh(host: str, key: str, paths) -> str:
    argv = ["ssh", "-i", key] + sshopts.options() + [host, remote_script(paths)]
    proc = subprocess.run(argv, capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit("ssh failed (%d): %s"
                         % (proc.returncode, proc.stderr.strip()))
    return proc.stdout


def cmd_state(args) -> int:
    if args.diff:
        return state_diff(args)
    if args.ssh:
        key = args.key or str(sshopts.KEY)
        text = snapshot_ssh(args.ssh, key, list(args.view) + list(args.extra))
        rows = []
        for line in text.splitlines():
            parts = line.split("\t")
            if len(parts) == 5:
                rows.append((parts[0], int(parts[1]), int(parts[2]),
                             int(parts[3], 8), parts[4]))
        rows.sort()
    elif args.tree:
        rows = snapshot_tree(Path(args.tree))
    else:
        raise SystemExit("state: give --ssh or --tree (or --diff with two files)")
    text = "\n".join("%s\t%d\t%d\t%o\t%s" % row for row in rows) + "\n"
    if args.out:
        Path(args.out).write_text(SNAPSHOT_HEADER + "\n" + text)
        print("%d files -> %s" % (len(rows), args.out))
    else:
        sys.stdout.write(SNAPSHOT_HEADER + "\n" + text)
    return 0


def _read_snapshot(path: Path) -> dict:
    out = {}
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) != 5:
            continue
        out[parts[0]] = (int(parts[1]), int(parts[2]), int(parts[3], 8), parts[4])
    return out


def state_diff(args) -> int:
    a = _read_snapshot(Path(args.diff[0]))
    b = _read_snapshot(Path(args.diff[1]))
    only_a = sorted(set(a) - set(b))
    only_b = sorted(set(b) - set(a))
    changed = []
    for path in sorted(set(a) & set(b)):
        fields = []
        if a[path][3] != b[path][3]:
            fields.append("content")
        if a[path][0] != b[path][0]:
            fields.append("size")
        if a[path][1] != b[path][1]:
            fields.append("mtime")
        if a[path][2] != b[path][2]:
            fields.append("mode")
        if fields:
            changed.append((path, fields, a[path][3], b[path][3]))
    # mtime alone is not a side effect: a restore that rewrites a file with the
    # same bytes leaves the modem reading the same disk. It is reported, and it
    # counts as a difference only when --content-only asks for that, so a
    # comparison between two boots does not drown in timestamps.
    real = [c for c in changed if [f for f in c[1] if f != "mtime"]]
    bad = bool(only_a or only_b) or bool(real if args.content_only else changed)
    if args.json:
        print(json.dumps({"only_a": only_a, "only_b": only_b,
                          "changed": [{"path": c[0], "fields": c[1],
                                       "sha_a": c[2], "sha_b": c[3]}
                                      for c in changed],
                          "verdict": "differ" if bad else "agree"}, indent=2))
    else:
        for path in only_a:
            print("only in A: %s" % path)
        for path in only_b:
            print("only in B: %s" % path)
        for path, fields, sha_a, sha_b in changed:
            print("changed %s: %s%s"
                  % (path, ",".join(fields),
                     "" if sha_a == sha_b else
                     " (%s -> %s)" % (sha_a[:12], sha_b[:12])))
        print("verdict: %s (%d files in A, %d in B)"
              % ("differ" if bad else "agree", len(a), len(b)))
    return 1 if bad else 0


def cmd_record(args) -> int:
    if args.daemon_log:
        data = record_daemon_log(Path(args.daemon_log))
    elif args.vendor_trace:
        data = record_vendor_trace(Path(args.vendor_trace), args.comm,
                                   int(args.op_family, 16))
    else:
        raise SystemExit("record: give --daemon-log or --vendor-trace")
    if args.dmesg:
        data["context"] = record_vendor_dmesg(Path(args.dmesg))["context"]
    if args.out:
        Path(args.out).write_text(json.dumps(data, indent=1, sort_keys=True) + "\n")
        print("%s: %d frames (%d stream continuations), %d context lines -> %s"
              % (data["source"], len(data["entries"]),
                 sum(1 for e in data["entries"] if e["continuation"]),
                 len(data["context"]), args.out))
    else:
        print(json.dumps(data, indent=1, sort_keys=True))
    return 0


def cmd_summary(args) -> int:
    data = _load(Path(args.record))
    counts = {}
    for entry in _effective(data["entries"]):
        counts[entry["op"]] = counts.get(entry["op"], 0) + 1
    if args.json:
        print(json.dumps({"source": data["source"], "ops": counts},
                         indent=2, sort_keys=True))
    else:
        print("%s: %d frames, %d ops"
              % (data["source"], len(data["entries"]), sum(counts.values())))
        for op, n in sorted(counts.items(), key=lambda kv: -kv[1]):
            print("  %s %d" % (op, n))
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)

    rec = sub.add_parser("record",
                         help="turn a log or a trace into an exchange record")
    rec.add_argument("--daemon-log")
    rec.add_argument("--vendor-trace")
    rec.add_argument("--dmesg")
    rec.add_argument("--comm", default="ccci_fsd")
    rec.add_argument("--op-family", default="0x1000")
    rec.add_argument("--out")
    rec.set_defaults(func=cmd_record)

    dif = sub.add_parser("diff", help="align two exchange records")
    dif.add_argument("a")
    dif.add_argument("b")
    dif.add_argument("--first", type=int, default=8)
    dif.add_argument("--values", action="store_true",
                     help="also print element values that differ (context only)")
    dif.add_argument("--json", action="store_true")
    dif.set_defaults(func=cmd_diff)

    req = sub.add_parser("requests",
                         help="compare the modem's request frames of two boots")
    req.add_argument("a")
    req.add_argument("b")
    req.add_argument("--comm-a", default="",
                     help="only the frames this daemon read (e.g. ccci_fsd)")
    req.add_argument("--comm-b", default="",
                     help="the same for the second capture (e.g. lg6151m-mdfs)")
    req.add_argument("--log-a", action="store_true",
                     help="A is a lg6151m-mdfs log, not a kprobe capture")
    req.add_argument("--log-b", action="store_true",
                     help="B is a lg6151m-mdfs log, not a kprobe capture")
    req.add_argument("--first", type=int, default=8)
    req.add_argument("--json", action="store_true")
    req.set_defaults(func=cmd_requests)

    prt = sub.add_parser("ports",
                         help="both ports in one capture: frames, stamps, bursts")
    prt.add_argument("trace")
    prt.add_argument("--gap", type=float, default=DEFAULT_GAP,
                     help="seconds of quiet that end a burst (default %.2f)"
                          % DEFAULT_GAP)
    prt.add_argument("--json", action="store_true")
    prt.set_defaults(func=cmd_ports)

    st = sub.add_parser("state",
                        help="snapshot or compare the views the service owns")
    st.add_argument("--ssh")
    st.add_argument("--key")
    st.add_argument("--tree")
    st.add_argument("--view", action="append", default=list(DEFAULT_VIEWS))
    st.add_argument("--extra", action="append", default=[])
    st.add_argument("--out")
    st.add_argument("--diff", nargs=2, metavar=("A", "B"))
    st.add_argument("--content-only", action="store_true",
                    help="a changed mtime alone is not a difference")
    st.add_argument("--json", action="store_true")
    st.set_defaults(func=cmd_state)

    summ = sub.add_parser("summary", help="per-op counts of one record")
    summ.add_argument("record")
    summ.add_argument("--json", action="store_true")
    summ.set_defaults(func=cmd_summary)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
