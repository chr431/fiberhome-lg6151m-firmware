#!/usr/bin/env python3
"""Replay a recorded CCCI file-service trace against this repository's daemon.

The substitution protocol asks a replacement to reproduce the vendor's own
recorded behaviour: "same bytes, same order, same count". This tool takes one
recorded trace and does that, in three steps:

  1. read a trace of the vendor daemon's port traffic (the devkit wrappers wrote
     one line per read and write: RX and TX records carrying hex bytes),
  2. turn every exchange into a canonical, *sanitised* line - the request that
     arrived and the answer that went out, both decoded through this repository's
     own framing,
  3. start the real daemon on a pseudo-terminal, feed it the same requests, and
     compare the rendered answers with the recorded ones.

What is compared is the whole reply framing - the op word, the element count and
every element length - plus the first word of every element, which is where the
return codes, the handles and the sizes live. What is *not* compared is payload
beyond that first word: a read answers file content, and the content of this
board's NVRAM is not something the repository may carry (invariant 4). A request
whose element is a payload is replayed as a pattern of the same length, and the
fixture tree is built from the sizes the vendor itself reported, so lengths still
match exactly.

It replays both CCCI ports the vendor pair serves. The default is the file
service (fd 4, --port fs); --port rpc replays the RPC responder (fd 3), whose
answers are small enough to compare byte for byte rather than by first word. The
RPC run needs a fixture image, because that daemon reads the modem image and
answers a copy command from it: the fixture carries the header the daemon scans
for and nothing else, and the window the copy lands in is anonymous on a host
(--window anon), so no content and no vendor bytes are involved.

Exit codes: 0 every exchange matched, 1 a mismatch, 2 the trace or the daemon
could not be used.
"""

from __future__ import annotations

import argparse
import errno
import json
import os
import re
import shlex
import struct
import subprocess
import sys
import time

NL = chr(10)
TAB = chr(9)
BS = chr(92)

HDR = 16                 # the CCCI header region: 4 words, then the payload

RPC_PORT_FD = 3          # the trace's fd for /dev/ccci_rpc

# The md1drdi sub-image, as the daemon scans for it (src/lg6151m-rpcd/drdi.h owns the
# format): u32 magic, u32 size, char name[16] at +8, data at +0x200. A fixture
# carries the header and zeros; the board's own base is 0x270e740 of md1img.
DRDI_IMAGE_MAGIC = 0x58881688
DRDI_IMAGE_HDR = 0x200
DRDI_IMAGE_NAME = b"md1drdi" + bytes(9)   # the 16-byte field, NUL padded
DRDI_IMAGE_OFF = 0x1000                   # where a fixture puts it: a bench choice
DRDI_BOARD_SIZE = 0x18ECE20               # the sub-image size measured on this board

# The RPC op ids this port is known to carry, for the summary only.
RPC_OPS = {0x4010: "sar", 0x4014: "amms-drdi"}
FS_PORT_FD = 4           # the trace's fd for /dev/ccci_fs

OPS = {
    0x1001: "open",
    0x1002: "seek",
    0x1003: "read",
    0x1004: "write",
    0x1005: "close",
    0x1009: "size",
    0x100c: "move",
    0x1011: "open-echo",
    0x1016: "wakeup",
    0x1022: "cmpt-read",
    0x1024: "cmpt-write",
}

# The ops whose first request element is a handle. A replay rewrites that word
# so a request is compared on the file it names, not on a number per run.
HANDLE_OPS = (0x1002, 0x1003, 0x1004, 0x1005, 0x1009)

# A handle is an answer like any other when this is set: the numbering rule is
# then on trial instead of excused (`--compare-handles`). It exists because the
# captured boot shows the vendor's rule exactly - one open answers 1, the next 2,
# and a number the modem closed comes back (`fsd_replay --compare-handles` with
# the daemon's `--reuse-handles`). Off by default so the committed gate does not
# depend on a rule the daemon does not ship.
COMPARE_HANDLES = False

RECORD_RE = re.compile(
    r"^(OPEN|CLOSE|IOCTL|RX|TX|SEEK|WRAP|READ|WRITE|MMAP) fd=([0-9]+) n=([0-9]+):"
    r"[ ]*([0-9a-f ]*)[ ]*(?:t=([0-9.]+))?$"
)
HEX_RE = re.compile(r"^[0-9a-f]{2}$")
# The kinds a wrapper can write. Only these can appear on a port fd: the port's
# own frames, and its mmap - the DRDI window *is* the port's mapping (the RPC
# capture logs MMAP fd=3 with the window's address). READ/WRITE/SEEK/WRAP are
# another file's plumbing (an RPC capture carries the modem image's own reads),
# and a port record of those kinds is refused rather than ignored.
TRACE_KINDS = ("OPEN", "CLOSE", "IOCTL", "RX", "TX", "SEEK", "WRAP", "READ",
               "WRITE", "MMAP")
PORT_KINDS = ("OPEN", "CLOSE", "IOCTL", "RX", "TX", "MMAP")


class TraceError(Exception):
    """The trace is not the shape this tool understands."""


class Truncated(TraceError):
    """A record the capture cut off - the wrapper died mid-line."""


def pad4(n):
    return (n + 3) & ~3


def parse_frame(raw):
    """One frame -> its four header words and its payload."""
    if len(raw) < HDR:
        raise TraceError("frame of %d bytes is shorter than the header" % len(raw))
    words = struct.unpack_from("<IIII", raw, 0)
    return words, raw[HDR:]


def decode_packets(payload):
    """The packet list a request or a reply carries: op, count, (len, bytes)..."""
    if len(payload) < 8:
        raise TraceError("payload of %d bytes is shorter than op+count" % len(payload))
    op, count = struct.unpack_from("<II", payload, 0)
    off = 8
    items = []
    for _ in range(count):
        if off + 4 > len(payload):
            raise TraceError("packet length word runs past the payload")
        (n,) = struct.unpack_from("<I", payload, off)
        off += 4
        if off + n > len(payload):
            raise TraceError("packet body of %d bytes runs past the payload" % n)
        items.append(payload[off:off + n])
        off += pad4(n)
    return op, items


def encode_packets(op, items):
    """The inverse of decode_packets, padded the way the modem pads."""
    out = bytearray(struct.pack("<II", op, len(items)))
    for item in items:
        out += struct.pack("<I", len(item))
        out += item
        out += bytes(pad4(len(item)) - len(item))
    return bytes(out)


def build_frame(op, items, words=None):
    """A request frame: the trace's own header words, a correct length word."""
    payload = encode_packets(op, items)
    w = list(words) if words else [0, 0, 0, 0]
    w[1] = HDR + len(payload)
    return struct.pack("<IIII", *w) + payload


def word0(item):
    """The words of an element, signed - the code, handle or size.

    One word is the usual case. An eight-byte element is rendered as both of its
    words joined by `/`, because that is where a composite read keeps the map of
    the steps that ran and the status beside it, and those two words are the only
    part of that reply which is a statement about the service. Leaving them out
    is how a daemon that echoed the request's step map on a *failed* read passed
    this replay four times while the modem asserted on every boot.
    """
    if len(item) == 8:
        lo, hi = struct.unpack("<ii", item)
        return "%d/%d" % (lo, hi)
    if len(item) != 4:
        return None
    return struct.unpack("<i", item)[0]


def render_element(op, index, item):
    """A request element as a fixture token.

    A printable UTF-16LE string stays as it is: the paths are the interesting
    part of a request and the fixture needs them to resolve. A four-byte word
    becomes u:<signed>. Anything else - a write payload, a log buffer - becomes
    P:<n>, a pattern of the same length: the repository may not carry this
    board's NVRAM content, and the answer to such a request does not depend on
    the bytes.
    """
    if len(item) == 4:
        return "u:%d" % word0(item)
    if len(item) >= 6 and len(item) % 2 == 0:
        text = None
        try:
            text = item.decode("utf-16-le")
        except UnicodeDecodeError:
            text = None
        if text:
            body = text.rstrip(chr(0))
            nuls = len(text) - len(body)
            plain = body and all(0x20 <= ord(c) < 0x7F for c in body)
            if plain and " " not in body:
                return "s:" + body if nuls == 0 else "z%d:%s" % (nuls, body)
    if len(item) <= 64:
        return "h:" + item.hex()
    return "P:%d" % len(item)


def parse_element(token):
    """The inverse of render_element."""
    if token.startswith("s:"):
        return token[2:].encode("utf-16-le")
    if token.startswith("z") and ":" in token:
        nuls, _, body = token[1:].partition(":")
        return body.encode("utf-16-le") + bytes(2 * int(nuls))
    if token.startswith("u:"):
        return struct.pack("<i", int(token[2:]))
    if token.startswith("h:"):
        return bytes.fromhex(token[2:])
    if token.startswith("P:"):
        n = int(token[2:])
        return bytes((0x41 + i % 26) for i in range(n))
    raise TraceError("unknown element token %r" % token)


def explained_value(op, index, want, got):
    """True when two first words cannot be compared, and why that is not a hole.

    Two such positions exist, and both hold numbers the run or the modem owns
    rather than answers about a file:

    - a handle (the first element of an open reply, the second of a composite
      write). The vendor reuses slot numbers; this daemon issues each number
      once per boot, because handing a number back for a different file cost a
      modem assert on 2026-11-12. The replay therefore maps handles by the path
      they stand for, and compares everything those handles answer - which is
      the part that matters. A *refusal*, though, is a statement: two negative
      codes are compared, and so is a refusal against a handle.
      `--compare-handles` drops the mapping and compares the number itself. Paired
      with the daemon's `--reuse-handles` - the vendor's own rule, a slot's number
      handed out again on close - both captured boots then reproduce every handle
      position for position, so what the mapping excuses is measured rather than
      unknown.

    The composite read used to be excused at index 1 as well, as "the opid_map,
    an address in the modem's address space". That was wrong and it hid a real
    difference: the second element is the modem's own cached *timestamp* for the
    file, which the daemon echoes, and the vendor echoes it too - measured over
    all six 0x1022 exchanges of the 2026-11-13 capture, reply element 1 equals
    request block word +16 every time (0x243365e8, 0x24336508, 0x24336598,
    0x24336458, 0x243364f8, 0x24336608). So it is compared now, and the daemon
    echoes it in the refusal arm too, where it used to answer zero.
    """
    base = op & 0xFFFF
    if base in (0x1001, 0x1011) and index == 0:
        if COMPARE_HANDLES:
            return False
        try:
            return int(want) >= 0 and int(got) >= 0
        except ValueError:
            return False
    if base == 0x1024 and index == 1:
        return not COMPARE_HANDLES
    return False


def parse_groups(text):
    """A rendered reply list -> [(op, count, lens, words)]."""
    return [parse_group(g) for g in text.split(";") if g]


def compare(expect, got):
    """Compare two rendered reply lists. Returns (ok, reason)."""
    try:
        want = parse_groups(expect)
        have = parse_groups(got)
    except (TraceError, ValueError):
        return False, "unparsable"
    if len(want) != len(have):
        return False, "frame count %d vs %d" % (len(want), len(have))
    for f, (a, b) in enumerate(zip(want, have)):
        if a[0] != b[0]:
            return False, "frame %d answers op 0x%04x, not 0x%04x" % (f, b[0], a[0])
        if a[1] != b[1]:
            return False, "frame %d: %d elements, not %d" % (f, b[1], a[1])
        if a[2] != b[2]:
            return False, "frame %d: element lengths %s, not %s" % (f, b[2], a[2])
        for idx, (x, y) in enumerate(zip(a[3], b[3])):
            if explained_value(a[0], idx, x, y):
                continue
            if x != y:
                return False, "frame %d element %d: %s, not %s" % (f, idx, y, x)
    return True, ""


def render_replies(frames):
    """The answers to one request, rendered so two sides compare as text.

    One group per frame, semicolon separated: the reply's op word, its element
    count, the length of every element, then the first word of every element that
    is a single word. That is the part of an answer that is a statement about the
    service rather than about the file's content.
    """
    groups = []
    for _, payload in frames:
        op, items = decode_packets(payload)
        lens = ",".join(str(len(i)) for i in items)
        words = []
        for item in items:
            value = word0(item)
            words.append("-" if value is None else str(value))
        words = ",".join(words)
        groups.append("%s:%d:%s:%s" % (hex(op), len(items), lens, words))
    return ";".join(groups)


def render_request(op, items):
    return " ".join([hex(op)] + [render_element(op, i, it) for i, it in enumerate(items)])


def drop_doubled(records):
    """Drop a second, identical pass over the same records, if there is one.

    A wrapper that logs each record twice turns one boot into two identical
    passes: the same kinds, the same sequence numbers, the same lengths, in
    the same order. Replaying that performs every write and every move twice
    and then reports the second pass as a dozen mismatches that are pure
    artefact (measured on the dev7 capture: 12 unexplained rows, all of them
    the second copy). Only an *exact* half-and-half repeat is dropped, so a
    trace that merely reuses a sequence number somewhere keeps every record.
    """
    n = len(records)
    if n < 2 or n % 2:
        return records, 0
    half = n // 2

    def key(rec):
        kind, fd, raw, _ = rec
        return (kind, fd, len(raw), raw[10:12])

    if [key(r) for r in records[:half]] == [key(r) for r in records[half:]]:
        return records[:half], half
    return records, 0


def read_trace(path, allow_truncated=False, keep_duplicates=False):
    """Read one recorded trace into (exchanges, skipped, duplicates).

    Only the file-service fd is taken. Every record kind the wrappers can write
    is understood; anything else raises, because a record this tool skips could
    be a frame it then reports as absent. The one exception is a record the
    capture cut off - a line whose bytes do not add up to the length it
    declares, which is what a wrapper killed mid-write leaves behind. Those are
    counted and skipped only when allow_truncated says so, so a fixture never
    silently loses an exchange.

    The file is read as latin-1: one wrapper wrote raw bytes into its own log,
    and re-decoding those as UTF-8 would rewrite the hex this tool parses.

    A wrapper can also log the same record twice - measured on the dev7
    capture, whose 80 records are the same 80 again with identical sequence
    numbers. Replaying that would perform every write and move twice and
    report the second pass as a dozen mismatches that are pure artefact, so a
    record whose direction, sequence number and length already appeared is
    counted and kept once (keep_duplicates turns that off).
    """
    records, skipped = read_records(path, allow_truncated)

    if not keep_duplicates:
        records, duplicates = drop_doubled(records)
    else:
        duplicates = 0

    exchanges = []
    pending = None
    for kind, fd, raw, t in records:
        if fd != FS_PORT_FD:
            continue
        require_port_kind(path, kind)
        if kind == "RX":
            if pending is not None and pending["replies"]:
                exchanges.append(pending)
            pending = {"request": raw, "replies": [], "t": t}
        elif kind == "TX":
            if pending is None:
                raise TraceError("a reply with no request in front of it")
            pending["replies"].append(raw)
    if pending is not None and pending["replies"]:
        exchanges.append(pending)
    if not exchanges:
        raise TraceError("%s: no request/reply exchange on fd %d" % (path, FS_PORT_FD))
    return exchanges, skipped, duplicates


def require_port_kind(path, kind):
    if kind not in PORT_KINDS:
        raise TraceError("%s: a %s record on a port fd is not a frame" % (path, kind))


def read_records(path, allow_truncated=False):
    """Every record a trace carries, as (kind, fd, bytes, time).

    The wrapper formats differ only in which syscalls they log; the line shape
    is shared, so this is the one place that parses it.
    """
    records = []
    skipped = 0
    with open(path, "r", encoding="latin-1") as fh:
        for lineno, line in enumerate(fh, 1):
            line = line.strip()
            if not line:
                continue
            m = RECORD_RE.match(line)
            if not m:
                if allow_truncated:
                    skipped += 1
                    continue
                raise Truncated("%s:%d: not a trace record (cut off mid-line?): %r"
                                % (path, lineno, line[:60]))
            kind, fd, n, hexes, t = m.groups()
            if kind not in TRACE_KINDS:
                raise TraceError("%s:%d: record kind %s is not one this tool decodes"
                                 % (path, lineno, kind))
            raw = b""
            for part in hexes.split():
                if not HEX_RE.match(part):
                    raise TraceError("%s:%d: bad hex byte %r" % (path, lineno, part))
                raw += bytes([int(part, 16)])
            if raw and len(raw) != int(n):
                if allow_truncated:
                    skipped += 1
                    continue
                raise Truncated("%s:%d: %s says n=%s but carries %d bytes"
                                % (path, lineno, kind, n, len(raw)))
            records.append((kind, int(fd), raw, float(t) if t else None))
    return records, skipped


def read_rpc_trace(path, allow_truncated=False, keep_duplicates=False):
    """Read one recorded RPC-port trace into (exchanges, skipped, duplicates).

    Same shape as read_trace, three differences: the port is fd 3, the capture
    carries the modem image's own reads beside it, and the double a wrapper can
    write here is not a half-and-half repeat of the *record* list - the image
    reads appear once while the port traffic appears twice - so the duplicate
    pass is dropped on the exchanges, where the repeat is exact.
    """
    records, skipped = read_records(path, allow_truncated)

    exchanges = []
    pending = None
    for kind, fd, raw, t in records:
        if fd != RPC_PORT_FD:
            continue
        require_port_kind(path, kind)
        if kind == "RX":
            if pending is not None and pending["replies"]:
                exchanges.append(pending)
            pending = {"request": raw, "replies": [], "t": t}
        elif kind == "TX":
            if pending is None:
                raise TraceError("a reply with no request in front of it")
            pending["replies"].append(raw)
    if pending is not None and pending["replies"]:
        exchanges.append(pending)
    if not exchanges:
        raise TraceError("%s: no request/reply exchange on fd %d" % (path, RPC_PORT_FD))

    duplicates = 0
    if not keep_duplicates:
        exchanges, duplicates = drop_doubled_exchanges(exchanges)
    return exchanges, skipped, duplicates


def drop_doubled_exchanges(exchanges):
    """Drop a second, identical pass over the same exchanges, if there is one.

    The record-level drop_doubled cannot see this capture's repeat, because the
    image reads between the two passes appear only once. An exchange is a
    request and the answers to it, so a repeat at this level is exact or it is
    not a repeat at all.
    """
    n = len(exchanges)
    if n < 2 or n % 2:
        return exchanges, 0
    half = n // 2

    def key(ex):
        return (ex["request"], tuple(ex["replies"]))

    if [key(e) for e in exchanges[:half]] == [key(e) for e in exchanges[half:]]:
        return exchanges[:half], half
    return exchanges, 0


def exchanges_to_rows(exchanges):
    """Decode the exchanges into replay rows, keeping only own-op answers.

    A recorded reply carries the op it answers, so it can be checked against the
    request in front of it. The dev5 capture lost four records to a wrapper that
    died mid-line, and a lost request leaves its reply attributed to the request
    before it - which would look like the vendor answering a seek with a write.
    A reply that answers a different op is not a fact about this request, so it is
    dropped and counted rather than compared.
    """
    rows = []
    dropped = 0
    for ex in exchanges:
        req_words, req_payload = parse_frame(ex["request"])
        op, items = decode_packets(req_payload)
        frames = []
        for raw in ex["replies"]:
            frame = parse_frame(raw)
            reply_op, _ = decode_packets(frame[1])
            if reply_op != (op | 0xFFFF0000):
                dropped += 1
                continue
            frames.append(frame)
        if not frames:
            continue
        rows.append(
            {
                "op": op,
                "request": render_request(op, items),
                "items": items,
                "words": list(req_words),
                "expect": render_replies(frames),
                "t": ex["t"],
            }
        )
    return rows, dropped


FIXTURE_HEADER = ["op", "request", "expect"]


def write_fixture(rows, path, source, skipped=0, duplicates=0):
    with open(path, "w", encoding="utf-8", newline=NL) as fh:
        fh.write("# Recorded CCCI file-service exchanges, %d of them." % len(rows) + NL)
        fh.write("# source: %s" % source + NL)
        if skipped:
            fh.write("# %d record(s) the capture cut off, left out." % skipped + NL)
        if duplicates:
            fh.write("# %d record(s) the capture logged twice, kept once."
                     % duplicates + NL)
        fh.write("# Request elements are s:<utf-16 text>, u:<word>, h:<hex> or P:<n>, a" + NL)
        fh.write("# pattern of n bytes standing in for content this repository may not" + NL)
        fh.write("# carry. 'expect' is count:lengths:first-words per reply frame, with ';'" + NL)
        fh.write("# between frames. Replay it with fsd_replay.py --fixture --replay." + NL)
        fh.write(TAB.join(FIXTURE_HEADER) + NL)
        for r in rows:
            req = r["request"].split(" ", 1)
            body = req[1] if len(req) > 1 else ""
            fh.write("%s" % hex(r["op"]) + TAB + body + TAB + r["expect"] + NL)


def read_fixture(path):
    rows = []
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.rstrip(NL)
            if not line or line.startswith("#"):
                continue
            cols = line.split(TAB)
            if cols == FIXTURE_HEADER:
                continue
            if len(cols) != 3:
                raise TraceError("%s: %d columns, not 3" % (path, len(cols)))
            op_s, req_s, expect = cols
            rows.append(
                {
                    "op": int(op_s, 16),
                    "request": op_s + (" " + req_s if req_s else ""),
                    "expect": expect,
                    "items": [parse_element(tok) for tok in req_s.split(" ") if tok],
                }
            )
    return rows


def read_one_frame(fd, timeout_s=2.0):
    """Read one reply frame from the port, framed by its own structure.

    The daemon does not fill the header's length word - the driver does that on
    the device (port_proxy.c:661) - so the boundary has to come from the payload:
    op, count, then count (length, body) pairs.
    """
    def read_exact(n, deadline):
        buf = b""
        while len(buf) < n:
            if time.time() > deadline:
                return None
            try:
                chunk = os.read(fd, n - len(buf))
            except OSError as exc:
                if exc.errno in (errno.EAGAIN, errno.EIO):
                    time.sleep(0.005)
                    continue
                raise
            if not chunk:
                return None
            buf += chunk
        return buf

    deadline = time.time() + timeout_s
    head = read_exact(HDR, deadline)
    if head is None:
        return None
    op_count = read_exact(8, deadline)
    if op_count is None:
        return None
    count = struct.unpack_from("<I", op_count, 4)[0]
    if count > 64:
        raise TraceError("reply claims %d elements" % count)
    body = op_count
    for _ in range(count):
        lenw = read_exact(4, deadline)
        if lenw is None:
            return None
        (n,) = struct.unpack("<I", lenw)
        chunk = read_exact(n + pad4(n) - n, deadline)
        if chunk is None:
            return None
        body += lenw + chunk
    return head + body


ROOTS = {
    "Z": "/mnt/vendor/nvdata/md",
    "X": "/mnt/vendor/protect_f/md",
    "Y": "/mnt/vendor/protect_s/md",
    "T": "/mnt/vendor/mdota2",
}


def resolved_under(root, modem_path):
    """The fixture path for a modem path, mirroring fs_path_resolve."""
    if len(modem_path) < 2 or modem_path[1] != ":":
        return None
    base = ROOTS.get(modem_path[0].upper())
    if base is None:
        return None
    rest = modem_path[2:].replace(BS, "/").lstrip("/")
    return os.path.join(root, base.lstrip("/"), rest)


def parse_group(text):
    """One rendered reply frame -> (op, count, lengths, first words)."""
    parts = text.split(":", 3)
    if len(parts) != 4:
        raise TraceError("rendered reply %r is not op:count:lens:words" % text)
    op = int(parts[0], 16)
    count = int(parts[1])
    lens = [int(v) for v in parts[2].split(",")] if parts[2] else []
    words = parts[3].split(",") if parts[3] else []
    return op, count, lens, words


def build_fixture_tree(rows, root, verbose=False):
    """Create the files the vendor itself said exist, at the sizes it reported.

    The trace answers an open with a handle and a size with a number; a replay
    that starts from an empty tree would answer -9 to every open and match
    nothing. So the tree is derived from the vendor's own answers, sparse, and
    filled by the writes the replay itself performs.
    """
    handles = {}
    opened = set()
    # the nine roots exist on the device; a fixture tree without them answers
    # ENOENT to a move whose destination root was never created
    for base in ROOTS.values():
        os.makedirs(os.path.join(root, base.lstrip("/")), exist_ok=True)
    sized = set()
    created = 0
    for r in rows:
        items = r.get("items")
        if items is None:
            items = [parse_element(tok) for tok in r["request"].split(" ")[1:] if tok]
        groups = r["expect"].split(";")
        try:
            _, _, _, words = parse_group(groups[0])
        except (TraceError, ValueError):
            continue
        if r["op"] in (0x1001, 0x1011) and items and words:
            path = items[0].decode("utf-16-le", "replace").rstrip(chr(0))
            try:
                handle = int(words[0])
            except ValueError:
                continue
            if handle >= 0:
                handles[handle] = path
                opened.add(path)
                if path.endswith(chr(92)) or path.endswith("/"):
                    # a modem path that ends in a separator is a directory, and
                    # the vendor opened it: the trace says so by giving a handle
                    rel = resolved_under(root, path)
                    if rel is not None:
                        os.makedirs(rel, exist_ok=True)
                        sized.add(path)
                        created += 1
        elif r["op"] == 0x1009 and items and len(words) > 1:
            handle = word0(items[0]) if items else None
            # element 0 is the status, element 1 the size
            size = int(words[1]) if len(words) > 1 and words[1] != "-" else -1
            path = handles.get(handle)
            if path is None or size < 0:
                continue
            if path in sized:
                # the *first* size answer is the file's state when the replay
                # starts; the writes that follow grow it, and a later size query
                # then matches because the growth was reproduced.
                continue
            rel = resolved_under(root, path)
            if rel is None:
                continue
            parent = os.path.dirname(rel)
            if parent:
                os.makedirs(parent, exist_ok=True)
            with open(rel, "wb") as fh:
                fh.truncate(size)
            sized.add(path)
            created += 1
            if verbose:
                print("fixture: %s %d bytes" % (rel, size), file=sys.stderr)

    # A composite read names a path and a (offset, length); a file that holds
    # that many bytes at that offset answers the recorded length, which is what
    # the comparison checks. This is the only size evidence for the NVRAM
    # records, which the trace never opens by name.
    wanted = {}
    for r in rows:
        items = r.get("items") or []
        if r["op"] != 0x1022 or len(items) < 2 or len(items[1]) < 40:
            continue
        try:
            path = items[0].decode("utf-16-le").rstrip(chr(0))
        except UnicodeDecodeError:
            continue
        # the read block layout fs_params_parse documents: offset +20,
        # whence +24, length +32
        offset, whence, length = (
            struct.unpack_from("<I", items[1], 20)[0],
            struct.unpack_from("<I", items[1], 24)[0],
            struct.unpack_from("<I", items[1], 32)[0],
        )
        if whence != 0 or length == 0:
            continue
        groups = r["expect"].split(";")
        try:
            _, _, lens, _ = parse_group(groups[0])
        except (TraceError, ValueError):
            continue
        if len(lens) < 4 or lens[3] == 0:
            # it asked for bytes and got none back, so the file did not hold
            # that many at that offset - sizing it here would invent content
            continue
        wanted[path] = max(wanted.get(path, 0), offset + length)
    for path, size in wanted.items():
        rel = resolved_under(root, path)
        if rel is None:
            continue
        parent = os.path.dirname(rel)
        if parent:
            os.makedirs(parent, exist_ok=True)
        if os.path.exists(rel):
            continue
        with open(rel, "wb") as fh:
            fh.truncate(size)
        created += 1
        if verbose:
            print("fixture: %s %d bytes (from a composite read)" % (rel, size),
                  file=sys.stderr)

    # An opened path with no size answer that other requests reach *through* is
    # a directory: the modem opens the NVRAM tree and then reads records under
    # it. A path nobody sized and nobody walked stays absent, so both sides
    # answer the same refusal.
    walked = set()
    for r in rows:
        for item in r.get("items") or []:
            if len(item) >= 6 and len(item) % 2 == 0:
                try:
                    text = item.decode("utf-16-le").rstrip(chr(0))
                except UnicodeDecodeError:
                    continue
                if text:
                    walked.add(text)
    for path in opened:
        if path in sized:
            continue
        prefix = path.rstrip(chr(92)) + chr(92)
        if not any(w != path and w.startswith(prefix) for w in walked):
            continue
        rel = resolved_under(root, path)
        if rel is None:
            continue
        os.makedirs(rel, exist_ok=True)
        created += 1
        if verbose:
            print("fixture: %s (directory)" % rel, file=sys.stderr)
    return created


def replay(rows, binary, roots, verbose=False, read_timeout_s=0.25,
           first_read_timeout_s=2.0):
    """Feed the recorded requests to the real daemon and render what it answers.

    Two questions, two budgets. The *first* read waits for the daemon to answer
    at all; the read *after* a frame only decides whether more of the answer
    follows. They used to share the tail budget, so a daemon scheduled out for
    more than 50 ms on a loaded runner looked like a protocol difference -
    compare() reported it as "frame count 1 vs 0", which is the shape both
    recorded CI flakes took (audit 12 and 14). A reply measured at about 1 ms
    on an idle workstation is not a bound on a shared runner.

    The pseudo-terminal that stands in for the CCCI character port comes from
    open_port_pty, one per run; both ports use it.
    """
    master, slave = open_port_pty()
    node = os.ttyname(slave)
    # --binary may be a command line, which is how a cross-built binary is run:
    # --binary "/usr/bin/qemu-aarch64-static _local/build/p1/bin/v5mdfs"
    cmd = shlex.split(binary) + ["--node", node, "--serve", "--no-wait",
                                "--roots", roots]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    results = []
    try:
        time.sleep(0.15)
        if proc.poll() is not None:
            raise TraceError("the daemon exited with %s" % proc.returncode)
        # Handles are per run, so the replay translates them: the trace's own
        # open says which path a vendor handle stood for, and this run's answer
        # to that open says which handle stands for the same path here. Every
        # later request that carries a handle is rewritten through that map, so
        # a size, a seek or a write is compared on the file it names rather than
        # on a number neither side controls.
        vpath = {}
        opath = {}
        for row in rows:
            items = list(row["items"])
            note = ""
            vendor_handle = None
            if row["op"] in HANDLE_OPS and items:
                vendor_handle = word0(items[0])
                path = vpath.get(vendor_handle)
                if path is not None:
                    mine = opath.get(path)
                    if mine is not None:
                        items[0] = struct.pack("<i", mine)
                    else:
                        note = "no open of %s to take a handle from" % path
                else:
                    note = "the trace's handle %d has no path" % vendor_handle
            os.write(master, build_frame(row["op"], items))
            frames = []
            sizes = []
            while True:
                budget = first_read_timeout_s if not frames else read_timeout_s
                raw = read_one_frame(master, timeout_s=budget)
                if raw is None:
                    break
                frames.append(parse_frame(raw))
                sizes.append(len(raw))
                if verbose:
                    print("  got %d bytes" % len(raw), file=sys.stderr)
            got = render_replies(frames) if frames else ""
            if not frames and row["expect"].strip():
                # Nothing answered inside the first-frame budget. Name the
                # budget rather than letting compare() call it "frame count 1
                # vs 0": a late answer and a wrong answer are different
                # verdicts, and only one of them is about the protocol.
                ok, why = False, ("no answer inside %g ms"
                                  % (first_read_timeout_s * 1000.0))
            else:
                ok, why = compare(row["expect"], got)
            # Word 4 of the port header is the frame's own length. Every frame
            # the vendor wrote carries it - 114 of 114 across the two captured
            # boots - and the modem writes it on its own requests, so a reply
            # that is right in its elements and zero here is still not the
            # vendor's frame. Nothing used to compare this: the rendered
            # expectation starts at the elements.
            for i, (words, _payload) in enumerate(frames):
                if words[1] != sizes[i]:
                    why = "frame %d: length word %d, frame is %d bytes" % (
                        i, words[1], sizes[i])
                    ok = False
                    break
            if note and ok:
                why = note
            if row["op"] in (0x1001, 0x1011) and frames and items:
                try:
                    path = items[0].decode("utf-16-le").rstrip(chr(0))
                    vh = int(parse_groups(row["expect"])[0][3][0])
                    oh = int(parse_groups(got)[0][3][0])
                except (TraceError, ValueError, IndexError):
                    vh = oh = None
                if vh is not None and vh >= 0 and oh is not None and oh >= 0:
                    vpath[vh] = path
                    opath[path] = oh
            elif row["op"] == 0x1005 and ok and vendor_handle is not None:
                path = vpath.pop(vendor_handle, None)
                if path is not None:
                    opath.pop(path, None)
            results.append(
                {
                    "op": row["op"],
                    "request": row["request"],
                    "expect": row["expect"],
                    "got": got,
                    "ok": ok,
                    "why": why,
                }
            )
    finally:
        proc.terminate()
        try:
            out, _ = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate()
        os.close(master)
        os.close(slave)
    return results, out.decode("utf-8", "replace")


# --- the RPC port --------------------------------------------------------
#
# The responder's answers are two small elements, so this side compares them
# byte for byte rather than by first word: a sequence number, a version word and
# a status byte are all it says, and all three are answers.


def open_port_pty():
    """A pseudo-terminal standing in for the CCCI character port. Linux only.

    The daemon opens one path read-write, and a raw pty is a byte stream with no
    framing of its own. Imported here so the parsing half of this tool runs
    anywhere.
    """
    import pty
    import termios

    master, slave = pty.openpty()
    attrs = termios.tcgetattr(master)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CREAD | termios.CS8
    attrs[3] = 0
    attrs[6][termios.VMIN] = 1
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(master, termios.TCSANOW, attrs)
    # A blocking read on the master would wait for a daemon that may never
    # answer, which is the one failure this tool must report instead of
    # hanging on.
    os.set_blocking(master, False)
    return master, slave


def write_all(fd, data, timeout_s=2.0):
    """Write one frame to a non-blocking port, or say it could not go out."""
    deadline = time.time() + timeout_s
    view = memoryview(data)
    while view:
        if time.time() > deadline:
            raise TraceError("the port accepted no more bytes for %gs" % timeout_s)
        try:
            n = os.write(fd, view)
        except OSError as exc:
            if exc.errno in (errno.EAGAIN, errno.EIO):
                time.sleep(0.005)
                continue
            raise
        view = view[n:]


def render_rpc_reply(raw):
    """One answer as text: op, element count, lengths, then every element's bytes.

    The whole element, not its first word: these answers are four and eight
    bytes of status, sequence and version, and the device proves they matter.
    """
    _, payload = parse_frame(raw)
    op, items = decode_packets(payload)
    return "%s:%d:%s:%s" % (
        hex(op),
        len(items),
        ",".join(str(len(i)) for i in items),
        ",".join(i.hex() if i else "-" for i in items),
    )


def parse_rpc_reply(text):
    """The inverse of render_rpc_reply: (op, count, lengths, [bytes])."""
    op_s, count_s, lens_s, items_s = text.split(":", 3)
    items = [] if not items_s else [bytes.fromhex(t) if t != "-" else b""
                                    for t in items_s.split(",")]
    return int(op_s, 16), int(count_s), lens_s, items


def compare_rpc(expect, got):
    """Compare two rendered answers. Returns (ok, reason)."""
    try:
        want = parse_rpc_reply(expect)
        have = parse_rpc_reply(got)
    except ValueError:
        return False, "unparsable"
    if want[0] != have[0]:
        return False, "answers op 0x%08x, not 0x%08x" % (have[0], want[0])
    if want[1] != have[1]:
        return False, "%d elements, not %d" % (have[1], want[1])
    if want[2] != have[2]:
        return False, "element lengths %s, not %s" % (have[2], want[2])
    for i, (a, b) in enumerate(zip(want[3], have[3])):
        if a != b:
            return False, "element %d: %s, not %s" % (i, b.hex() or "-",
                                                      a.hex() or "-")
    return True, ""


def rpc_rows(exchanges):
    """One row per recorded request, carrying the request frame and its answer.

    The request travels as the frame it arrived as, header and all, because the
    replayed daemon must read the same 16-byte header the vendor's daemon read.
    """
    rows = []
    for ex in exchanges:
        if len(ex["replies"]) != 1:
            raise TraceError("one request, %d answers: this port answers once"
                             % len(ex["replies"]))
        op, _ = decode_packets(parse_frame(ex["request"])[1])
        reply_op, _ = decode_packets(parse_frame(ex["replies"][0])[1])
        if reply_op != (op | 0xFFFF0000):
            raise TraceError("the answer to 0x%04x carries op 0x%08x"
                             % (op, reply_op))
        rows.append(
            {
                "op": op,
                "request": ex["request"],
                "expect": render_rpc_reply(ex["replies"][0]),
                "t": ex["t"],
            }
        )
    return rows


RPC_FIXTURE_HEADER = ["op", "request", "expect"]


def write_rpc_fixture(rows, path, source, skipped=0, duplicates=0):
    with open(path, "w", encoding="utf-8", newline=NL) as fh:
        fh.write("# Recorded CCCI RPC exchanges, %d of them." % len(rows) + NL)
        fh.write("# source: %s" % source + NL)
        if skipped:
            fh.write("# %d record(s) the capture cut off, left out." % skipped + NL)
        if duplicates:
            fh.write("# %d exchange(s) the capture logged twice, kept once."
                     % duplicates + NL)
        fh.write("# 'request' is the request frame byte for byte, CCCI header" + NL)
        fh.write("# included: the replayed daemon reads the same frame the vendor's" + NL)
        fh.write("# read. 'expect' is op:count:lengths:element-bytes per answer." + NL)
        fh.write("# Replay it with fsd_replay.py --port rpc --fixture --replay." + NL)
        fh.write(TAB.join(RPC_FIXTURE_HEADER) + NL)
        for r in rows:
            fh.write("%s%s%s%s%s%s" % (hex(r["op"]), TAB, r["request"].hex(),
                                       TAB, r["expect"], NL))


def read_rpc_fixture(path):
    rows = []
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.rstrip(NL)
            if not line or line.startswith("#"):
                continue
            cols = line.split(TAB)
            if cols == RPC_FIXTURE_HEADER:
                continue
            if len(cols) != 3:
                raise TraceError("%s: %d columns, not 3" % (path, len(cols)))
            rows.append(
                {
                    "op": int(cols[0], 16),
                    "request": bytes.fromhex(cols[1]),
                    "expect": cols[2],
                }
            )
    return rows


def make_rpc_image(path, size):
    """A fixture md1drdi sub-image: the header the daemon scans for, then zeros.

    Nothing of the vendor's image is in it - not a byte - so the copies the
    recorded commands ask for land in the window as zeros and their crc says
    nothing. What the replay compares is the answer, which is why this is enough.
    """
    with open(path, "wb") as fh:
        fh.truncate(DRDI_IMAGE_OFF + DRDI_IMAGE_HDR + size)
    with open(path, "r+b") as fh:
        fh.seek(DRDI_IMAGE_OFF)
        fh.write(struct.pack("<II", DRDI_IMAGE_MAGIC, size))
        fh.write(DRDI_IMAGE_NAME)


def replay_rpc(rows, binary, img_size, verbose=False):
    """Feed the recorded requests to the real responder and compare the answers."""
    import tempfile

    workdir = tempfile.mkdtemp(prefix="v5rpcd-replay-")
    image = os.path.join(workdir, "md1img")
    make_rpc_image(image, img_size)

    master, slave = open_port_pty()
    node = os.ttyname(slave)
    cmd = shlex.split(binary) + [
        "--node", node,
        "--img-node", image,
        "--window", "anon",
        "--no-status-node",
        "--answer-all",
        "--exit-after", str(len(rows)),
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    results = []
    try:
        time.sleep(0.2)
        if proc.poll() is not None:
            raise TraceError("the daemon exited with %s" % proc.returncode)
        for i, row in enumerate(rows):
            if verbose:
                print("send %d: op 0x%04x, %d bytes"
                      % (i, row["op"], len(row["request"])))
            write_all(master, row["request"])
            frame = read_one_frame(master)
            if frame is None:
                results.append({"op": row["op"], "ok": False,
                                "why": "no answer inside the read timeout",
                                "expect": row["expect"], "got": "",
                                "request": row["request"].hex()})
                continue
            got = render_rpc_reply(frame)
            ok, why = compare_rpc(row["expect"], got)
            # Word 4 is the frame's own length, as on the file service: every
            # frame the vendor's responder wrote carries it (135 of 135).
            if ok:
                (words,) = struct.unpack_from("<I", frame, 4)
                if words != len(frame):
                    ok = False
                    why = "length word %d, frame is %d bytes" % (words, len(frame))
            results.append({"op": row["op"], "ok": ok, "why": why,
                            "expect": row["expect"], "got": got,
                            "request": row["request"].hex()})
    finally:
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
        daemon_log = proc.stdout.read().decode("utf-8", "replace")
        proc.stdout.close()
        for fd in (master, slave):
            try:
                os.close(fd)
            except OSError:
                pass
    return results, daemon_log


def cmd_rpc_summary(rows):
    print("%-4s %-8s %-10s %-9s %s"
          % ("#", "op", "name", "request", "answered"))
    for i, r in enumerate(rows):
        print("%-4d 0x%04x   %-10s %-9d %s"
              % (i, r["op"], RPC_OPS.get(r["op"], "unknown"),
                 len(r["request"]), r["expect"]))
    counts = {}
    for r in rows:
        counts[r["op"]] = counts.get(r["op"], 0) + 1
    print("")
    for op in sorted(counts):
        print("op 0x%04x %-10s %d" % (op, RPC_OPS.get(op, "unknown"), counts[op]))


def main_rpc(args):
    try:
        skipped = 0
        duplicates = 0
        if args.fixture:
            rows = read_rpc_fixture(args.fixture)
        elif args.trace:
            exchanges, skipped, duplicates = read_rpc_trace(
                args.trace, args.allow_truncated, args.keep_duplicates)
            rows = rpc_rows(exchanges)
        else:
            print("fsd_replay: give --trace or --fixture", file=sys.stderr)
            return 2
    except (OSError, TraceError) as exc:
        print("fsd_replay: %s" % exc, file=sys.stderr)
        return 2

    if args.emit_fixture:
        write_rpc_fixture(rows, args.emit_fixture, args.trace or args.fixture,
                          skipped, duplicates)
        print("fsd_replay: wrote %d RPC exchanges to %s "
              "(%d records cut off, %d logged twice)"
              % (len(rows), args.emit_fixture, skipped, duplicates))
        return 0

    if args.summary:
        cmd_rpc_summary(rows)
        if skipped:
            print("%d record(s) the capture cut off, left out" % skipped)
        if duplicates:
            print("%d exchange(s) the capture logged twice, kept once" % duplicates)

    if not args.replay:
        return 0

    if not args.binary:
        print("fsd_replay: --replay needs --binary", file=sys.stderr)
        return 2

    try:
        results, daemon_log = replay_rpc(rows, args.binary, args.img_size,
                                         args.verbose)
        explained = read_explained(args.explained)
    except (OSError, TraceError) as exc:
        print("fsd_replay: replay failed: %s" % exc, file=sys.stderr)
        return 2

    return report_results(results, explained, args)


def report_results(results, explained, args, tail="", extra=None):
    """Print what matched, what the trace explains, and what nothing explains."""
    good = 0
    known = 0
    bad = 0
    for i, r in enumerate(results):
        if r["ok"]:
            good += 1
            if i in explained:
                print("STALE explanation for row %d (%s): it matches"
                      % (i, hex(r["op"])))
                bad += 1
            continue
        if i in explained:
            known += 1
            print("EXPLAINED row %d op=0x%04x: %s" % (i, r["op"], explained[i]))
            continue
        bad += 1
        print("MISMATCH row %d op=0x%04x %s" % (i, r["op"], r.get("request", "")))
        print("  because:  %s" % r["why"])
        print("  recorded: %s" % r["expect"])
        print("  replayed: %s" % r["got"])
    print("fsd_replay: %d matched, %d explained, %d unexplained%s"
          % (good, known, bad, tail))
    if args.json:
        doc = {"results": results}
        if extra is not None:
            doc["daemon"] = extra
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(doc, fh, indent=1)
    return 0 if bad == 0 else 1


def read_explained(path):
    """A recorded list of mismatches the trace itself accounts for.

    The protocol allows a mismatch that is explained. An explanation that lives
    only in a conversation is not one, so it lives in a file next to the fixture:
    a row index and the reason, checked by the same run that would otherwise
    fail. A row that stops failing leaves a stale explanation behind, and this
    tool says so.
    """
    out = {}
    if not path:
        return out
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            line = line.rstrip(NL)
            if not line or line.startswith("#"):
                continue
            cols = line.split(TAB, 1)
            if len(cols) != 2:
                raise TraceError("%s: an explanation needs a row and a reason" % path)
            out[int(cols[0])] = cols[1]
    return out


def cmd_summary(rows):
    print("%-4s %-7s %-8s %-30s %s" % ("#", "op", "name", "request", "answered"))
    for i, r in enumerate(rows):
        name = OPS.get(r["op"], "unknown")
        req = r["request"].split(" ", 1)
        req = req[1] if len(req) > 1 else ""
        print("%-4d 0x%04x %-8s %-30s %s" % (i, r["op"], name, req[:30], r["expect"]))
    counts = {}
    for r in rows:
        counts[r["op"]] = counts.get(r["op"], 0) + 1
    print("")
    for op in sorted(counts):
        print("op 0x%04x %-10s %d" % (op, OPS.get(op, "unknown"), counts[op]))


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", choices=("fs", "rpc"), default="fs",
                    help="which CCCI port to replay: the file service, or the "
                         "RPC responder")
    ap.add_argument("--trace", help="a recorded vendor port trace (RX/TX lines)")
    ap.add_argument("--fixture", help="a fixture this tool wrote, to replay instead")
    ap.add_argument("--emit-fixture", help="write the canonical fixture and stop")
    ap.add_argument("--binary", help="the daemon to replay against")
    ap.add_argument("--roots", help="the fixture tree the daemon should use")
    ap.add_argument("--img-size", type=lambda s: int(s, 0), default=DRDI_BOARD_SIZE,
                    help="the md1drdi size a --port rpc fixture stands in for")
    ap.add_argument("--replay", action="store_true", help="run the replay")
    ap.add_argument("--summary", action="store_true", help="print the decoded trace")
    ap.add_argument("--keep-duplicates", action="store_true",
                    help="replay a record the wrapper logged twice rather than once")
    ap.add_argument("--allow-truncated", action="store_true",
                    help="skip records the capture cut off, and say how many")
    ap.add_argument("--json", metavar="PATH", help="write the result as JSON")
    ap.add_argument("--explained", metavar="PATH",
                    help="lines of <row><tab><reason>: mismatches already accounted for")
    ap.add_argument("--compare-handles", action="store_true",
                    help="compare handle numbers exactly instead of mapping "
                         "them by the path they stand for; pair it with a daemon "
                         "that numbers handles the vendor's way")
    ap.add_argument("--read-timeout-ms", type=int, default=50,
                    help="how long an exchange waits for another reply before it "
                         "decides the answer is complete; every exchange pays it once "
                         "(measured 2026-11-18: 0.25 s made a replay 14.8 s and 0.05 s "
                         "made it 7.3 s, with the same verdict at every value from 250 "
                         "down to 10 ms - a reply arrives in about 1 ms, and a cut "
                         "frame would show as a mismatch, never as a pass)")
    ap.add_argument("--first-frame-ms", type=int, default=2000,
                    help="how long an exchange waits for its first reply at all; "
                         "the tail wait (--read-timeout-ms) then decides the answer "
                         "is complete. Separate on purpose: a runner's scheduling "
                         "delay is a slow answer, not a protocol difference, and "
                         "one budget for both reported it as one (audit 12/14)")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args(argv)

    if args.port == "rpc":
        return main_rpc(args)

    global COMPARE_HANDLES
    COMPARE_HANDLES = args.compare_handles

    try:
        skipped = 0
        duplicates = 0
        if args.fixture:
            rows = read_fixture(args.fixture)
        elif args.trace:
            exchanges, skipped, duplicates = read_trace(
                args.trace, args.allow_truncated, args.keep_duplicates)
            rows, orphaned = exchanges_to_rows(exchanges)
            skipped += orphaned
        else:
            print("fsd_replay: give --trace or --fixture", file=sys.stderr)
            return 2
    except (OSError, TraceError) as exc:
        print("fsd_replay: %s" % exc, file=sys.stderr)
        return 2

    if args.emit_fixture:
        write_fixture(rows, args.emit_fixture, args.trace or args.fixture, skipped,
                      duplicates)
        print("fsd_replay: wrote %d exchanges to %s (%d records cut off, %d logged twice)"
              % (len(rows), args.emit_fixture, skipped, duplicates))
        return 0

    if args.summary:
        cmd_summary(rows)
        if skipped:
            print("%d record(s) the capture cut off, left out" % skipped)
        if duplicates:
            print("%d record(s) the capture logged twice, kept once" % duplicates)

    if not args.replay:
        return 0

    if not args.binary or not args.roots:
        print("fsd_replay: --replay needs --binary and --roots", file=sys.stderr)
        return 2

    try:
        made = build_fixture_tree(rows, args.roots, args.verbose)
        results, daemon_log = replay(rows, args.binary, args.roots, args.verbose,
                                 read_timeout_s=args.read_timeout_ms / 1000.0,
                                 first_read_timeout_s=args.first_frame_ms / 1000.0)
        explained = read_explained(args.explained)
    except (OSError, TraceError) as exc:
        print("fsd_replay: replay failed: %s" % exc, file=sys.stderr)
        return 2

    return report_results(results, explained, args,
                          tail=" (%d fixture files)" % made, extra=daemon_log)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
