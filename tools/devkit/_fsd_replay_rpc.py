"""RPC-port replay helpers for tools/devkit/fsd_replay.py.

Internal module (leading underscore; not registered in TOOLS.tsv). Pure
functions receive the shared framing/transport helpers from fsd_replay.py
so there is no circular import regardless of how fsd_replay.py is invoked.
"""

from __future__ import annotations

import os
import shlex
import struct
import subprocess
import sys
import tempfile
import time

NL = chr(10)
TAB = chr(9)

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

RPC_FIXTURE_HEADER = ["op", "request", "expect"]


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


def read_rpc_trace(path, allow_truncated=False, keep_duplicates=False, *, core):
    """Read one recorded RPC-port trace into (exchanges, skipped, duplicates).

    Same shape as read_trace, three differences: the port is fd 3, the capture
    carries the modem image's own reads beside it, and the double a wrapper can
    write here is not a half-and-half repeat of the *record* list - the image
    reads appear once while the port traffic appears twice - so the duplicate
    pass is dropped on the exchanges, where the repeat is exact.
    """
    records, skipped = core.read_records(path, allow_truncated)

    exchanges = []
    pending = None
    for kind, fd, raw, t in records:
        if fd != RPC_PORT_FD:
            continue
        core.require_port_kind(path, kind)
        if kind == "RX":
            if pending is not None and pending["replies"]:
                exchanges.append(pending)
            pending = {"request": raw, "replies": [], "t": t}
        elif kind == "TX":
            if pending is None:
                raise core.TraceError("a reply with no request in front of it")
            pending["replies"].append(raw)
    if pending is not None and pending["replies"]:
        exchanges.append(pending)
    if not exchanges:
        raise core.TraceError(
            "%s: no request/reply exchange on fd %d" % (path, RPC_PORT_FD)
        )

    duplicates = 0
    if not keep_duplicates:
        exchanges, duplicates = drop_doubled_exchanges(exchanges)
    return exchanges, skipped, duplicates


def render_rpc_reply(raw, *, parse_frame, decode_packets):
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
    for i, (a, b) in enumerate(zip(want[3], have[3], strict=False)):
        if a != b:
            return False, "element %d: %s, not %s" % (i, b.hex() or "-",
                                                      a.hex() or "-")
    return True, ""


def rpc_rows(exchanges, *, core):
    """One row per recorded request, carrying the request frame and its answer.

    The request travels as the frame it arrived as, header and all, because the
    replayed daemon must read the same 16-byte header the vendor's daemon read.
    """
    rows = []
    for ex in exchanges:
        if len(ex["replies"]) != 1:
            raise core.TraceError("one request, %d answers: this port answers once"
                                  % len(ex["replies"]))
        op, _ = core.decode_packets(core.parse_frame(ex["request"])[1])
        reply_op, _ = core.decode_packets(core.parse_frame(ex["replies"][0])[1])
        if reply_op != (op | 0xFFFF0000):
            raise core.TraceError("the answer to 0x%04x carries op 0x%08x"
                                  % (op, reply_op))
        rows.append(
            {
                "op": op,
                "request": ex["request"],
                "expect": render_rpc_reply(
                    ex["replies"][0],
                    parse_frame=core.parse_frame,
                    decode_packets=core.decode_packets,
                ),
                "t": ex["t"],
            }
        )
    return rows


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


def read_rpc_fixture(path, *, trace_error):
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
                raise trace_error("%s: %d columns, not 3" % (path, len(cols)))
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


def replay_rpc(rows, binary, img_size, verbose=False, *, core):
    """Feed the recorded requests to the real responder and compare the answers."""
    workdir = tempfile.mkdtemp(prefix="lg6151m-rpcd-replay-")
    image = os.path.join(workdir, "md1img")
    make_rpc_image(image, img_size)

    master, slave = core.open_port_pty()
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
            raise core.TraceError("the daemon exited with %s" % proc.returncode)
        for i, row in enumerate(rows):
            if verbose:
                print("send %d: op 0x%04x, %d bytes"
                      % (i, row["op"], len(row["request"])))
            core.write_all(master, row["request"])
            frame = core.read_one_frame(master)
            if frame is None:
                results.append({"op": row["op"], "ok": False,
                                "why": "no answer inside the read timeout",
                                "expect": row["expect"], "got": "",
                                "request": row["request"].hex()})
                continue
            got = render_rpc_reply(
                frame,
                parse_frame=core.parse_frame,
                decode_packets=core.decode_packets,
            )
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


def main_rpc(args, *, core):
    try:
        skipped = 0
        duplicates = 0
        if args.fixture:
            rows = read_rpc_fixture(args.fixture, trace_error=core.TraceError)
        elif args.trace:
            exchanges, skipped, duplicates = read_rpc_trace(
                args.trace, args.allow_truncated, args.keep_duplicates, core=core)
            rows = rpc_rows(exchanges, core=core)
        else:
            print("fsd_replay: give --trace or --fixture", file=sys.stderr)
            return 2
    except (OSError, core.TraceError) as exc:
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
                                         args.verbose, core=core)
        explained = core.read_explained(args.explained)
    except (OSError, core.TraceError) as exc:
        print("fsd_replay: replay failed: %s" % exc, file=sys.stderr)
        return 2

    return core.report_results(results, explained, args)
