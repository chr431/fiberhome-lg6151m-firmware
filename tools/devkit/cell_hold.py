#!/usr/bin/env python3
"""Hold one substitution cell and record whether it keeps holding.

The third part of a proof is "it holds in situ, and keeps holding"
(docs/archive/reference/substitution-protocol.md section 2), and that part had no
instrument: the RPC cell was held by hand, 20 samples 60 s apart, and the only
record of it is prose. This tool takes the samples and writes the record: one
row per sample - the modem state, the daemons that are alive and the failure
markers that appeared - then a verdict line.

Two transports, one judgment. The image carries no python, so a device hold is
gathered over ssh: one command per sample, whose only output is a block of
"MD/ROLE/MARK" lines. --root reads a tree instead (a fixture, or a device tree
mounted on the host) and renders the *same* block, so parsers, marker semantics
and verdict are shared by both paths and a round-trip test can prove it.

A sample reads the device and changes nothing on it, with one exception,
and the flag that makes the exception says so: `--watch PATH` records a
state node with every sample - the bytes, their count and the first eight
hex digits of their sha256 - because the instruments the modem branch needs
are nodes, not logs (`/sys/kernel/ccci/md_chn` holds the last ~1 KiB of
channel events the driver wrote, `/dev/ccci_md1_sta` is a queue of status
records that *blocks*, so its read is bounded by `--watch-timeout`).
Reading a queue drains it, and that is a fact about the subject and not only
about the copy: the records one sample took are records the next reader of that
node will not see. A watched hold therefore changes what it watches, so it says
what it took - the TSV names the node and the index the block line carried - and
a state node, which has no reader to rob, is the safer third channel. The copies
are the record for exactly that reason; the TSV only names them.
Those copies land under /data, and that is a device write: a watched hold
over ssh takes the device lock (`tools/devkit/device_lock.py`) for its whole
length and refreshes it with every sample, because a hold outlives the
staleness window of the lock and a lock that goes stale mid-hold invites a
takeover in the middle of a measurement. A hold without `--watch` reads only
and takes no lock. Every device path must be absolute: on the device a
relative path is read under `/`, which is a different node that happens to
exist.

Identity is the executable, not a name. A role is matched by scanning
/proc/PID/exe for the exact path it was started from - never 'pidof', never
'pgrep -f' - because a substring is not an identity and a wrapper can be named
anything (AGENTS.md section 7).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shlex
import subprocess
import sys
import time
from datetime import UTC, datetime
from pathlib import Path

try:
    import sshopts
except ImportError:  # imported as tools.devkit.cell_hold (host tests)
    from . import sshopts

# The boot signal the modem acceptance rests on: /sys/kernel/ccci/boot reads
# "md1:4" when the modem has reached its ready state.
CCCI_BOOT = "sys/kernel/ccci/boot"
READY_STATE = 4

# Lines that mean the cell is not holding. Every one of them was seen on this
# board: the two asserts, the daemon refusing an operation it should serve,
# the modem reporting a failed file operation, a panic and a watchdog reset.
DEFAULT_MARKERS = (
    "dev_fs.c:818",
    "ccismcore_ccci.c:2012",
    "mdfs.op unknown",
    "mdfs.err",
    "mdfs.shortwrite",
    "FS_OP_CMPTREAD[fs_ret:-",
    "FS_OP_CMPTWRITE[fs_ret:-",
    "Kernel panic",
    "kernel BUG at",
)

DEFAULT_ROLES = (
    ("lg6151m-rpcd", "/usr/sbin/lg6151m-rpcd"),
    ("lg6151m-mdfs", "/usr/sbin/lg6151m-mdfs"),
)

# The block a sample is made of. Markers are counted by line and not by
# occurrence, because that is what 'grep -c' does on the device - and a count
# that means two different things on two transports is not a measurement.
BLOCK_HELP = ("MD <n|->, ROLE <index> <pid> (per live instance), "
              "MARK <index> <lines>, READ <index> <bytes> <sha8>")

# A watched node is copied under --watch-dir on whatever side the sample is
# taken from, and the copy is the record. The device directory is in /data,
# which survives a panic, and the ssh command creates it rather than trusting
# it to exist.
DEVICE_WATCH_DIR = "/data/v5/run/cell-hold-watch"

# The lock tool lives beside this one; a hold that writes on the device takes
# it for its whole length (AGENTS.md section 6).
LOCK = Path(__file__).with_name("device_lock.py")
WATCH_TIMEOUT = 2.0
WATCH_LIMIT = 1 << 20


def md_state(root: Path, index: int) -> int | None:
    """The modem state the kernel reports, or None when the file is absent."""
    try:
        text = (root / CCCI_BOOT).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("md%d:" % index):
            tail = line.split(":", 1)[1].strip()
            try:
                return int(tail.split()[0])
            except (ValueError, IndexError):
                return None
    return None


def processes_for(root: Path, exe: str) -> list[int]:
    """Every pid whose executable is exactly 'exe'.

    The set, not one instance: a role can run twice, and a wrapper keeps its
    own path. A deleted binary still matches its name (the kernel appends
    " (deleted)"), because a daemon unlinked under itself is still running.
    """
    found: list[int] = []
    proc = root / "proc"
    try:
        entries = list(proc.iterdir())
    except OSError:
        return found
    for entry in entries:
        if not entry.name.isdigit():
            continue
        try:
            target = os.readlink(entry / "exe")
        except OSError:
            continue  # a race with a process exiting, or another user's process
        if target.endswith(" (deleted)"):
            target = target[: -len(" (deleted)")]
        if target == exe:
            found.append(int(entry.name))
    return sorted(found)


def count_lines(text: str, marker: str) -> int:
    """Lines that mention the marker - the same number 'grep -c' reports."""
    return sum(1 for line in text.splitlines() if marker in line)


def read_log(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def dmesg_text() -> str:
    """A dmesg snapshot, or empty when it cannot be read.

    Called only with --dmesg: a cell that hangs leaves its last words in the
    kernel ring, and the ring is the one log a daemon cannot hide from.
    """
    try:
        done = subprocess.run(
            ["dmesg"], capture_output=True, timeout=20, check=False
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    return done.stdout.decode("utf-8", errors="replace")


def watch_copy_name(sample_no: int, index: int) -> str:
    """The copy one watched node leaves for one sample."""
    return "%03d-%d.bin" % (sample_no, index)


def digest8(data: bytes) -> str:
    """First eight hex digits of a sha256 - what a block line can carry.

    Eight digits is 32 bits: enough to tie a copy to the reading that named
    it, and short enough to keep a TSV cell readable. The copy is the record;
    this is only the handle that proves nothing was swapped.
    """
    return hashlib.sha256(data).hexdigest()[:8]


def render_local(root: Path, roles, logs, markers, md_index: int,
                 want_dmesg: bool, watch=(), watch_dir=None,
                 sample_no: int = 1) -> str:
    """One sample of a tree, in the block format the ssh path produces."""
    lines = []
    state = md_state(root, md_index)
    lines.append("MD %s" % ("-" if state is None else state))
    for i, (_name, exe) in enumerate(roles):
        for pid in processes_for(root, exe):
            lines.append("ROLE %d %d" % (i, pid))
    text = "".join(read_log(Path(p)) for p in logs)
    if want_dmesg:
        text += dmesg_text()
    for i, marker in enumerate(markers):
        lines.append("MARK %d %d" % (i, count_lines(text, marker)))
    for i, path in enumerate(watch):
        target = None
        if watch_dir is not None:
            target = Path(watch_dir) / watch_copy_name(sample_no, i)
        try:
            data = (root / str(path).lstrip("/")).read_bytes()[:WATCH_LIMIT]
        except OSError:
            # A copy left behind by an earlier run that used the same sample
            # number is not this sample's record: the "-" below would then sit
            # beside a file that looks like the reading it denies.  The device
            # side removes its copy for the same reason.
            if target is not None:
                try:
                    target.unlink()
                except OSError:
                    pass
            lines.append("READ %d - -" % i)
            continue
        if target is not None:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
        lines.append("READ %d %d %s" % (i, len(data), digest8(data)))
    return "\n".join(lines) + "\n"


def remote_command(roles, logs, markers, md_index: int, want_dmesg: bool,
                   watch=(), watch_dir: str = DEVICE_WATCH_DIR,
                   watch_timeout: float = WATCH_TIMEOUT,
                   sample_no: int = 1) -> str:
    """The device-side half of a sample: one sh command, block on stdout.

    Every path and marker goes through shlex.quote: a marker carrying a space
    or a bracket must arrive as one word, and the failure would be a marker
    that silently never matches.
    """
    parts = [
        "md=$(sed -n 's/^md%d:\\([0-9][0-9]*\\).*/\\1/p' /%s 2>/dev/null | head -n1)"
        % (md_index, CCCI_BOOT),
        'if [ -z "$md" ]; then echo "MD -"; else echo "MD $md"; fi',
        "i=0",
    ]
    for _name, exe in roles:
        parts.append(
            'for d in /proc/[0-9]*; do t=$(readlink "$d/exe" 2>/dev/null) || continue; '
            'case "$t" in %s|"%s (deleted)") echo "ROLE $i $(basename "$d")" ;; esac; done'
            % (shlex.quote(exe), exe))
        parts.append("i=$((i+1))")
    # A hold may be taken with no log to count markers in (dmesg only).  `cat`
    # with no operand reads stdin, and on the device stdin *is* this script, so
    # it swallows the rest of the sample and the shell then stops at the block
    # boundary with "unterminated quoted string" - measured on 2026-11-15, the
    # first sample of a dmesg-only hold died that way after five markers.
    feeds = " ".join(shlex.quote(str(p)) for p in logs) or "/dev/null"
    parts.append("i=0")
    for marker in markers:
        # One count per source, added up: the earlier form put a brace group
        # inside a command substitution - `$({ cat ...; dmesg; } | grep -c ...)` -
        # and dash (the device's sh) refuses to parse a reserved-word group
        # there ("\")\" unexpected (expecting \"}\"")"), while bash accepts it. A
        # hold that cannot sample is a hold that cannot fail honestly, so the
        # shape is the portable one.
        quoted = shlex.quote(marker)
        parts.append("c=$(cat %s 2>/dev/null | grep -c -F -e %s)" % (feeds, quoted))
        if want_dmesg:
            parts.append(
                "c=$((c + $(dmesg 2>/dev/null | grep -c -F -e %s)))" % quoted)
        parts.append('echo "MARK $i $c"')
        parts.append("i=$((i+1))")
    if watch:
        # `timeout` is not decoration: /dev/ccci_md1_sta blocks on a read with
        # no record to give, so an unbounded `cat` would hang the sample and the
        # hold would report a device that stopped answering. Measured on this
        # board: `timeout 2 cat` returns one 56-byte record and exit 143.
        parts.append("mkdir -p %s 2>/dev/null" % shlex.quote(watch_dir))
        seconds = "%g" % watch_timeout
        for index, path in enumerate(watch):
            copy = "%s/%s" % (watch_dir.rstrip("/"),
                               watch_copy_name(sample_no, index))
            parts.append("timeout %s cat %s > %s 2>/dev/null; rc=$?" % (
                seconds, shlex.quote(str(path)), shlex.quote(copy)))
            # A failed read is not an empty one.  The shell creates the copy
            # before cat runs, so a discard written this way left a zero-byte
            # file behind and the sample recorded it as a reading - 0 bytes and
            # e3b0c442, the hash of nothing - for a node that was never read.
            # The status of cat is kept, and a non-zero one with no bytes
            # removes the copy and says so instead.  A read that the timeout cut
            # after it delivered bytes keeps them: those bytes are the record.
            parts.append(
                "if [ -f %s ]; then n=$(wc -c < %s 2>/dev/null); else n=0; fi;"
                " case $n in ?*) ;; *) n=0 ;; esac;"
                " if [ $rc -ne 0 ] && [ $n -eq 0 ]; then rm -f %s;"
                " echo READ %d - -; else"
                " h=$(sha256sum %s 2>/dev/null | cut -c1-8);"
                " case $h in ?*) ;; *) h=- ;; esac;"
                " echo READ %d $n $h; fi"
                % (shlex.quote(copy), shlex.quote(copy), shlex.quote(copy),
                   index, shlex.quote(copy), index))
    return "\n".join(parts)


def parse_block(text: str, roles, markers, watch=()) -> dict:
    """A block of MD/ROLE/MARK lines as one sample.

    An index outside the lists is ignored on purpose: a role or marker this
    run was not told about is not part of this cell, and inventing an entry
    for it would put a name in the record that no argument asked for.
    """
    row = {
        "at": datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "md": None,
        "roles": {name: [] for name, _exe in roles},
        "markers": {},
        "reads": {},
    }
    for line in text.splitlines():
        cells = line.split()
        if not cells:
            continue
        if cells[0] == "MD" and len(cells) >= 2:
            try:
                row["md"] = None if cells[1] in ("-", "") else int(cells[1])
            except ValueError:
                row["md"] = None
        elif cells[0] == "ROLE" and len(cells) >= 3:
            try:
                index = int(cells[1])
            except ValueError:
                continue
            if 0 <= index < len(roles):
                row["roles"][roles[index][0]].append(int(cells[2]))
        elif cells[0] == "MARK" and len(cells) >= 3:
            try:
                index = int(cells[1])
                count = int(cells[2])
            except ValueError:
                continue
            if 0 <= index < len(markers):
                row["markers"][markers[index]] = count
        elif cells[0] == "READ" and len(cells) >= 4:
            # A reading, not a judgment: the bytes are in the copy, and this
            # line only says which copy and how much of it there is. `-` is
            # "the node could not be read", which is a fact about the node and
            # not a failure of the hold - a hold may watch a node that only
            # exists in one configuration.
            try:
                index = int(cells[1])
            except ValueError:
                continue
            if 0 <= index < len(watch):
                size = int(cells[2]) if cells[2].isdigit() else None
                # The index is kept beside the path: the block is ordered by
                # argument, the dict is not, and a record whose rows cannot be
                # matched to the nodes it names is a record a reader guesses at.
                row["reads"][watch[index]] = {
                    "index": index,
                    "bytes": size,
                    "sha8": None if cells[3] in ("-", "") else cells[3],
                }
    for name in row["roles"]:
        row["roles"][name].sort()
    return row


def sample(root: Path, roles, logs, markers, md_index: int, want_dmesg: bool,
           watch=(), watch_dir=None, sample_no: int = 1) -> dict:
    """One reading of a tree. Everything in it is observed, nothing inferred."""
    block = render_local(root, roles, logs, markers, md_index, want_dmesg,
                         watch, watch_dir, sample_no)
    return parse_block(block, roles, markers, watch)


def error_row(reason: str) -> dict:
    return {
        "at": datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "md": None,
        "roles": {},
        "markers": {},
        "reads": {},
        "error": reason,
    }


def sample_ssh(runner, roles, logs, markers, md_index: int, want_dmesg: bool,
               watch=(), watch_dir: str = DEVICE_WATCH_DIR,
               watch_timeout: float = WATCH_TIMEOUT,
               sample_no: int = 1) -> dict:
    """One reading taken over ssh. A device that stops answering is a sample.

    One retry, because a dropped connection and a dead device look the same
    from here: a device that died fails both attempts, a routing hiccup does
    not, and neither of them may be reported as the other.
    """
    command = remote_command(roles, logs, markers, md_index, want_dmesg,
                             watch, watch_dir, watch_timeout, sample_no)
    text = None
    for attempt in (1, 2):
        try:
            text = runner(command)
            break
        except (OSError, subprocess.SubprocessError) as exc:
            if attempt == 2:
                return error_row("ssh: %s" % exc)
    if text is None:
        return error_row("the device did not answer")
    row = parse_block(text, roles, markers, watch)
    for name, _exe in roles:
        row["roles"].setdefault(name, [])
    for marker in markers:
        row["markers"].setdefault(marker, 0)
    return row


def verdict(rows, roles) -> tuple[bool, str]:
    """Pass only when every sample held.

    A hold is not "the last sample looked fine": the modem tolerates a wrong
    answer for a while before it asserts, so one green sample proves a moment.
    The verdict is the whole series.
    """
    if not rows:
        return False, "no samples were taken"
    for i, row in enumerate(rows, 1):
        if row.get("error"):
            return False, "sample %d: %s" % (i, row["error"])
        for name, _exe in roles:
            if not row["roles"].get(name):
                return False, "sample %d: %s is not running" % (i, name)
        if row["md"] is None:
            return False, "sample %d: no md state" % i
        if row["md"] < READY_STATE:
            return False, "sample %d: md state %d, below %d" % (
                i, row["md"], READY_STATE)
    first = rows[0]["markers"]
    for i, row in enumerate(rows, 1):
        for marker, n in row["markers"].items():
            if n > first.get(marker, 0):
                return False, "sample %d: %s appeared (%d lines)" % (
                    i, marker, n - first.get(marker, 0))
    why = "%d samples held" % len(rows)
    present = {k: v for k, v in first.items() if v}
    if present:
        # Not a pass over a clean slate: the log appends across boots, so what
        # is here at the first sample came from an earlier one. Say so instead
        # of reading as a cell that never failed.
        why += " (pre-existing, from an earlier boot: %s)" % ", ".join(
            "%s=%d" % (k, v) for k, v in sorted(present.items()))
    return True, why


def write_tsv(path: Path, rows, roles, ok: bool, why: str) -> None:
    header = (["sample", "at", "md"] + [n for n, _ in roles]
              + ["markers", "watch", "note"])
    lines = ["\t".join(header)]
    for i, row in enumerate(rows, 1):
        cells = [str(i), row["at"], "" if row["md"] is None else str(row["md"])]
        cells += [",".join(str(p) for p in row["roles"].get(n, [])) for n, _ in roles]
        cells.append(" ".join("%s=%d" % (k, v) for k, v in sorted(row["markers"].items())))
        # "<index>:<path>=<bytes>:<sha8>", in the order the nodes were named:
        # the index is what the block line carries, so a reader can find the
        # line this cell came from without assuming a sort order.
        cells.append(" ".join(
            "%d:%s=%s:%s" % (r.get("index", 0), p,
                             "-" if r["bytes"] is None else r["bytes"],
                             r["sha8"] or "-")
            for p, r in sorted(row.get("reads", {}).items(),
                               key=lambda item: (item[1].get("index", 0), item[0]))))
        cells.append(row.get("error", ""))
        lines.append("\t".join(cells))
    lines.append("VERDICT\t%s\t%s\t" % ("pass" if ok else "fail", why)
                 + "\t" * (len(header) - 3))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def looks_like_a_windows_path(text: str) -> bool:
    """True when a "device" path was rewritten by an MSYS shell before us.

    Measured 2026-11-15: on this workstation `/sys/kernel/ccci/md_chn` reaches
    Python as `C:/Users/.../sys/kernel/ccci/md_chn`, because MSYS2 converts an
    absolute POSIX argument into a host path. The device then has no such file,
    the watch copy comes back empty and the hold reports `-` for a node that
    was never asked for its content - a measurement that measured nothing.
    A device path is absolute POSIX; a drive letter is the tell.
    """
    return len(text) > 1 and text[1] == ":" and text[0].isalpha()


def lock_call(verb: str, owner: str, purpose: str | None = None) -> tuple[int, str]:
    """One device_lock.py verb, as its exit code plus its own words.

    A watched hold lands its copies under /data, so it is a state-changing
    session and it holds the lock (AGENTS.md section 6). The tool is run
    rather than imported: this file is both a script and tools.devkit.cell_hold,
    and one path has to work for both.
    """
    argv = [sys.executable, str(LOCK), verb, "--owner", owner]
    if purpose is not None:
        argv += ["--purpose", purpose]
    try:
        done = subprocess.run(argv, capture_output=True, text=True)
    except OSError as exc:
        return 2, "cannot run %s: %s" % (LOCK, exc)
    return done.returncode, (done.stdout + done.stderr).strip()


def parse_role(text: str) -> tuple[str, str]:
    if "=" not in text:
        raise argparse.ArgumentTypeError("a role is NAME=/absolute/path")
    name, exe = text.split("=", 1)
    if not name or not exe.startswith("/"):
        raise argparse.ArgumentTypeError("a role is NAME=/absolute/path")
    return name, exe


def ssh_runner(host: str, options, timeout: float):
    """A runner that runs one command on the device and returns its stdout.

    The block goes in on **stdin**, with `sh -s` on the far side. Handing it to
    `sh -c` as one argv token does not work: ssh joins its remote arguments with
    spaces and lets the far-side shell re-split them, so a multi-line block
    arrives as several commands and its `for ... do ... done` never closes
    (measured 2026-11-15: "syntax error: unexpected end of file (expecting
    done)"). stdin carries the bytes unaltered, which is also what makes a
    marker containing a space or a bracket safe.
    """
    argv = ["ssh"] + sshopts.options(10)
    argv += list(options)
    argv += [host, "sh", "-s"]

    def run(command: str) -> str:
        done = subprocess.run(argv, input=command.encode(),
                              capture_output=True, timeout=timeout, check=False)
        if done.returncode != 0:
            raise OSError("exit %d: %s" % (
                done.returncode,
                done.stderr.decode("utf-8", errors="replace").strip()[:200]))
        return done.stdout.decode("utf-8", errors="replace")

    return run


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default="/", help="tree to read (default /); ignored with --ssh")
    ap.add_argument("--ssh", metavar="HOST", help="take the samples on HOST over ssh")
    ap.add_argument("--ssh-opt", action="append", default=[],
                    help="extra ssh option, e.g. -i /path/to/key (IdentitiesOnly=yes is always set; repeatable)")
    ap.add_argument("--ssh-timeout", type=float, default=30.0,
                    help="seconds one sample may take (default 30)")
    ap.add_argument("--samples", type=int, default=20, help="samples to take")
    ap.add_argument("--interval", type=float, default=60.0, help="seconds between them")
    ap.add_argument("--role", action="append", type=parse_role,
                    help="NAME=/absolute/path of a daemon that must stay alive")
    ap.add_argument("--log", action="append", default=[],
                    help="log file to scan for failure markers (repeatable)")
    ap.add_argument("--marker", action="append",
                    help="failure marker, replacing the built-in list")
    ap.add_argument("--md", type=int, default=1, help="modem index (default 1)")
    ap.add_argument("--owner", default="cell-hold",
                    help="device lock owner name (default cell-hold)")
    ap.add_argument("--watch", action="append", default=[], metavar="PATH",
                    help="state node to copy with every sample (repeatable), e.g."
                         " /sys/kernel/ccci/md_chn (state) or /dev/ccci_md1_sta"
                         " (a queue: reading it takes records a later reader"
                         " will not get - see the module docstring)")
    ap.add_argument("--watch-dir",
                    help="where the copies go; default %s (device) or"
                         " <out>/watch (tree)" % DEVICE_WATCH_DIR)
    ap.add_argument("--watch-timeout", type=float, default=WATCH_TIMEOUT,
                    help="seconds one watch read may take (default %g); a node"
                         " that is a queue blocks and is cut here" % WATCH_TIMEOUT)
    ap.add_argument("--dmesg", action="store_true", help="add a dmesg snapshot per sample")
    ap.add_argument("--out", help="evidence file (TSV)")
    ap.add_argument("--json", action="store_true", help="print the summary as json")
    args = ap.parse_args(argv)

    root = Path(args.root)
    roles = tuple(args.role) if args.role else DEFAULT_ROLES
    markers = tuple(args.marker) if args.marker else DEFAULT_MARKERS
    logs = list(args.log)  # POSIX strings: the ssh command must not see Windows paths
    stamp = datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")
    out = Path(args.out) if args.out else Path("_local/evidence/%s-cell-hold/hold-%s.tsv"
                                              % (stamp[:8], stamp))

    watch = tuple(args.watch)
    if args.watch_dir:
        watch_dir = args.watch_dir
    elif args.ssh:
        watch_dir = DEVICE_WATCH_DIR
    else:
        watch_dir = str(out.parent / "watch")
    if args.ssh:
        device_paths = list(logs) + list(watch) + ([watch_dir] if watch else [])
        rewritten = [p for p in device_paths if looks_like_a_windows_path(p)]
        if rewritten:
            print("cell_hold: a device path was rewritten on the way in: %s"
                  % ", ".join(rewritten), file=sys.stderr)
            print("cell_hold: set MSYS_NO_PATHCONV=1 (MSYS2 rewrites absolute"
                  " POSIX arguments), or the node read is not the node",
                  file=sys.stderr)
            return 2
        relative = [p for p in device_paths if not p.startswith("/")]
        if relative:
            print("cell_hold: a device path must be absolute: %s"
                  % ", ".join(relative), file=sys.stderr)
            print("cell_hold: on the device a relative path is read under /,"
                  " which is a different node that happens to exist",
                  file=sys.stderr)
            return 2
    if watch and args.watch_timeout <= 0:
        # coreutils reads `timeout 0` as "no limit", so the value that looks
        # like "do not wait" is the one that removes the bound: a queue node
        # would then block the sample until the ssh timeout, and the hold would
        # report a device that stopped answering.
        print("cell_hold: --watch-timeout must be positive (got %g): 0 is"
              " 'no limit' to coreutils, so the sample would block on a queue"
              " node instead of being cut" % args.watch_timeout,
              file=sys.stderr)
        return 2
    if watch and not args.ssh and args.watch_timeout != WATCH_TIMEOUT:
        print("cell_hold: --watch-timeout applies to the device only",
              file=sys.stderr)
    runner = ssh_runner(args.ssh, args.ssh_opt, args.ssh_timeout) if args.ssh else None
    if runner is None and not (root / "proc").is_dir():
        print("cell_hold: no proc under %s" % root, file=sys.stderr)
        return 2

    held = False
    if watch and args.ssh:
        code, text = lock_call("acquire", args.owner,
                               "cell hold on %s" % args.ssh)
        if code != 0:
            print("cell_hold: the device lock refused: %s" % text,
                  file=sys.stderr)
            print("cell_hold: a watched hold writes its copies under %s;"
                  " release that lock, or take the hold without --watch"
                  % watch_dir, file=sys.stderr)
            return 2
        held = True
        # stderr: --json prints one json document on stdout, and a progress line
        # in front of it is a document no parser can read.
        print("cell_hold: device lock held by %s" % args.owner, file=sys.stderr)

    rows = []
    try:
        for i in range(max(1, args.samples)):
            if runner is not None:
                row = sample_ssh(runner, roles, logs, markers, args.md, args.dmesg,
                                 watch, watch_dir, args.watch_timeout, i + 1)
                rows.append(row)
                if row.get("error"):
                    break
            else:
                rows.append(sample(root, roles, logs, markers, args.md, args.dmesg,
                                   watch, watch_dir, i + 1))
            if held:
                code, text = lock_call("touch", args.owner)
                if code != 0:
                    # The lock is gone from under us: whoever took it may be
                    # using the board now, so the hold stops and fails rather
                    # than sampling a device another session is changing.
                    rows[-1]["error"] = ("the device lock stopped holding: %s"
                                         % text)
                    break
            if i + 1 < args.samples:
                if args.interval > 0:
                    time.sleep(args.interval)
                else:
                    time.sleep(0)
    finally:
        if held:
            lock_call("release", args.owner)
    ok, why = verdict(rows, roles)
    write_tsv(out, rows, roles, ok, why)

    summary = {
        "samples": len(rows),
        "held": ok,
        "reason": why,
        "roles": [{"name": n, "exe": e} for n, e in roles],
        "watch": list(watch),
        "watch_dir": watch_dir if watch else None,
        "out": str(out),
        "rows": rows,
    }
    if args.json:
        print(json.dumps(summary, indent=1))
    else:
        print("cell_hold: %s (%s); %d samples -> %s" % (
            "pass" if ok else "fail", why, len(rows), out))
        if watch:
            print("cell_hold: %d watch node(s) copied under %s" % (
                len(watch), watch_dir))
    if rows and rows[0].get("error"):
        return 2
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
