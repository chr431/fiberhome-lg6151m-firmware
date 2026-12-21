#!/usr/bin/env python3
"""lk_write.py -- write files into /data over the LK raw shell, verified end to end.

Ported from the V4 bench tool of the same name (`lg6151m-public/tools/lk_write.py`),
which is the version that survived a year of flash nights on this hardware. The
V5 copy keeps every mechanism that was paid for with a failed write and drops
the V4-only scaffolding (serial broker, deploy2.sh, 169.254.162.221 depot).

What it does, in order
----------------------
A. Trap LK (15 ms Ctrl-C barrage) unless --resume is given.
B. `kcmdline append init=/bin/sh`, verified with `kcmdline print`, then
   `repeat 2000 heap alloc 65536` -- the console loop only exits when its parser
   cannot allocate.
C. Raw shell environment: /proc first, then SysRq silence (reversed order kills
   the console), then devtmpfs/sysfs, then /data via /proc/partitions + mknod.
D. Each file is sent as base64, one line per command, and every line carries
   the marker `__WOK<n>_$?`. The shell's echo of the command line contains the
   literal `$?`, so only a genuinely executed line can produce `__WOK<n>_0`.
   A line that never confirms is retried three times; if it was in fact applied
   twice the trailing md5 comparison fails and nothing is rebooted. The staged
   base64 is decoded with the first decoder the box has - `openssl`, BusyBox
   `base64`, or BusyBox `awk` (V6 has only the last one, measured 2026-12-12) -
   in short lines, with the awk program written to its own file first.
E. `sync`, and `reboot -f` only when every file matched its md5.

Hard-won rules encoded here (see docs/runbooks/lk-raw-shell.md)
--------------------------------------------------------------
1. Character pacing of 6 ms; faster drops characters on the LK console.
2. `cmd && echo MARK_0` is fooled by the echoed command line -- always
   `cmd; echo MARK_$?`.
3. The raw rootfs is read-only with no /dev/null: no redirection, no 2>&1.
4. Partition minors drift between boots: read /proc/partitions, never hard-code.
5. md5 is a one-vote veto. A single mismatch means no reboot, console left open.
6. A typed line beyond ~500 characters loses its tail (measured 2026-11-12 and
   2026-12-12). Every emitted line stays far below that; the awk program is a
   file, not a command-line argument.

Scope and safety
----------------
* Writes only below /mnt/data. p39 and /dev/mmcblk0 are unreachable by design:
  `safe_remote()` rejects anything that is not a plain relative path.
* This tool moves small files (scripts, configs, command lists). It is far too
  slow for a 32 MiB boot image: 76 base64 characters per line at 6 ms each.
  For images use `lk_selfdrive.py` (device pulls over Ethernet) or dd from an
  image already staged in /data.

Usage
-----
  python tools/devkit/lk_write.py --yes COM6 gw/v2_access.sh /data/gw/v2_access.sh
  python tools/devkit/lk_write.py --yes --resume a.sh /data/a.sh b.sh /data/b.sh
  python tools/devkit/lk_write.py --cmdlist _local/work/diag.cmds
  python tools/devkit/lk_write.py --selftest
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import re
import sys
import time
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from lk_console import Console

sys.path.insert(0, str(Path(__file__).resolve().parent))

DATA_ROOT = "/mnt/data"
STAGING = "/mnt/w.b64"
AWK_STAGING = "/mnt/w.awk"
MARK_RE = re.compile(r"__WOK(\d+)_(\d+)")

# The payload arrives base64-encoded and is decoded on the box. The V5 raw shell
# has `openssl base64 -d`; some images carry BusyBox `base64 -d`; V6's BusyBox
# (OpenWrt, measured 2026-12-12) has neither and does have `awk`. The decoders
# are tried in that order, each writing the destination itself, so a decoder
# that fails truncates its own attempt instead of leaving a partial file for the
# next one.
#
# A raw-shell line loses its tail beyond ~500 characters (measured 2026-11-12,
# and again 2026-12-12: the one-line decoder was cut mid-`awk` and the shell sat
# at a `>` continuation). So the decode is a handful of short lines, and the awk
# program is written to its own file first, in short `printf` appends. The
# program is split only at statement boundaries (`;`, `}`), because each append
# adds a newline and awk would reject a line broken inside an expression. It is
# plain arithmetic and `printf "%c"` - no `and()`/`lshift()` and no `ord()` -
# because that is the subset the measured BusyBox awk has; the alphabet is
# looked up with `index()`, and a `=` (index 0, minus one) ends the group.
B64_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
AWK_B64_LINES = (
    'BEGIN{b="%s"}' % B64_ALPHABET,
    "{for(i=1;i<=length($0);i+=4){",
    "a=index(b,substr($0,i,1))-1;c=index(b,substr($0,i+1,1))-1;",
    "e=index(b,substr($0,i+2,1))-1;d=index(b,substr($0,i+3,1))-1;",
    'if(a<0||c<0)continue;printf "%c",a*4+int(c/16);',
    'if(e<0)break;printf "%c",(c%16)*16+int(e/4);',
    'if(d<0)break;printf "%c",(e%4)*64+d}}',
)
AWK_B64 = "".join(AWK_B64_LINES)
# The measured limit with margin: a test asserts every emitted line stays under
# this, with a path longer than anything the tool has been given.
LINE_LIMIT = 400


# ---------------------------------------------------------------- pure helpers
def b64_lines(data: bytes) -> list[str]:
    """Base64 the payload into the lines that are fed to the shell one by one."""
    return base64.encodebytes(data).decode("ascii").splitlines()


def marker(index: int) -> str:
    """Command suffix; the echo shows `$?`, the result shows the number."""
    return "echo __WOK%d_$?" % index


def marker_ok(index: int) -> str:
    return "__WOK%d_0" % index


def confirmed_line(index: int, line: str) -> str:
    """One shell command that appends a base64 line and proves it ran."""
    return "echo %s >>%s; %s" % (line, STAGING, marker(index))


def safe_remote(remote: str) -> str:
    """Accept only a plain relative path below /mnt/data; reject everything else."""
    if not remote or remote.startswith("/"):
        raise ValueError("remote path must be relative, got %r" % remote)
    if ".." in Path(remote).parts:
        raise ValueError("remote path must not contain '..', got %r" % remote)
    if not remote.strip():
        raise ValueError("empty remote path")
    if remote.endswith("/"):
        raise ValueError("remote path is a directory: %r" % remote)
    return remote


def data_path(remote: str) -> str:
    return "%s/%s" % (DATA_ROOT, safe_remote(remote))


def awk_append(index: int, chunk: str, path: str = AWK_STAGING) -> str:
    """One short command that appends a chunk of the awk program and proves it ran.

    `printf '%s\\n'` and not `echo`: the chunk contains `%`, `"` and `$0`, which
    are data inside single quotes, and the format string is the literal
    `%s\\n` - the shell hands both through unchanged. The `__WAK` marker is
    echo-immune for the same reason `__WOK` is: the echo shows `$?`.
    """
    return "printf '%%s\\n' '%s' >>%s; echo __WAK%d_$?" % (chunk, path, index)


def awk_marker_ok(index: int) -> str:
    return "__WAK%d_0" % index


def awk_stage_lines(path: str = AWK_STAGING) -> list[str]:
    """The short lines that write the decoder file, from a clean file."""
    return ["rm -f %s" % path] + [awk_append(index, chunk, path)
                                  for index, chunk in enumerate(AWK_B64_LINES)]


def decode_first_lines(staging: str, dest: str) -> list[str]:
    """The short lines that decode with openssl, then BusyBox base64.

    The first line makes the destination's directory and lets openssl write
    `dest` (the redirection truncates it even when openssl is missing, so a
    stale file is never mistaken for this attempt's output). The third line
    takes base64 only when the first left nothing.
    """
    parent = dest.rsplit("/", 1)[0]
    return [
        "mkdir -p %s" % parent,
        "(openssl base64 -d < %s > %s)" % (staging, dest),
        "[ -s %s ] || (base64 -d < %s > %s)" % (dest, staging, dest),
    ]


def decode_awk_line(staging: str, dest: str, awk_file: str = AWK_STAGING) -> str:
    """The awk fallback, short: the program is a file already on the box."""
    return "[ -s %s ] || awk -f %s %s > %s" % (dest, awk_file, staging, dest)


def decode_lines(staging: str, dest: str, awk_file: str = AWK_STAGING) -> list[str]:
    """The whole decode as short shell lines, in order."""
    return decode_first_lines(staging, dest) + [
        decode_awk_line(staging, dest, awk_file),
        "md5sum %s" % dest,
    ]


def decode_command(remote: str) -> str:
    """The decode as one multi-line string, one short command per line.

    `paced()` sends the newlines as typed characters, so the shell executes
    each line on its own and no line can lose its tail to the console's limit.
    """
    return "\n".join(decode_lines(STAGING, data_path(remote)))


def parse_md5(text: str) -> str | None:
    match = re.search(r"\b([0-9a-f]{32})\b", text)
    return match.group(1) if match else None


def echoes_marker(text: str, index: int) -> bool:
    """True when the console merely echoed the command instead of running it."""
    return marker(index) in text and marker_ok(index) not in text


def selftest() -> int:
    payload = bytes(range(256)) * 3
    lines = b64_lines(payload)
    assert base64.decodebytes(("\n".join(lines) + "\n").encode()) == payload
    assert marker(7) == "echo __WOK7_$?"
    assert "__WOK7_0" in "x\r\n__WOK7_0\r\n~ #"
    assert echoes_marker("echo __WOK7_$?\r\n", 7)
    assert not echoes_marker("__WOK7_0\r\n", 7)
    assert safe_remote("a/b.txt") == "a/b.txt"
    for bad in ["/etc/passwd", "../x", "a/../../b", "", "d/"]:
        try:
            safe_remote(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted %r" % bad)
    assert data_path("v5/x") == "/mnt/data/v5/x"
    assert "of=/dev" not in decode_command("x")
    assert parse_md5("d41d8cd98f00b204e9800998ecf8427e  /mnt/data/x\n") == \
        "d41d8cd98f00b204e9800998ecf8427e"
    assert parse_md5("no hash here") is None
    print("selftest ok")
    return 0


# ---------------------------------------------------------------- console side
def attach(port: str, log_dir: Path, resume: bool, trap_timeout: float,
           extra_cmdline: str = "", at_lk: bool = False,
           reset: str = "") -> Console:
    from lk_console import Console

    log_dir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    con = Console(port, log_dir / ("lk-write-%s.raw" % stamp))
    if resume:
        if not con.resume():
            con.close()
            raise SystemExit("RESUME failed: no live raw shell on %s -- power-cycle and rerun "
                             "without --resume" % port)
        print("resumed existing raw shell", flush=True)
        return con
    if at_lk:
        if not con.at_console():
            con.close()
            raise SystemExit("NOT AT THE LK CONSOLE -- power-cycle and rerun without --at-lk")
        print("LK console confirmed (--at-lk)", flush=True)
    else:
        if reset == "sysrq":
            # No operator and no usable user space: reset the running kernel over
            # the console (BREAK + 'b') and catch LK on the way back up. This is
            # the software stand-in for a power cycle (2026-11-14).
            print("reset the box through the kernel (BREAK + sysrq b), then trap LK",
                  flush=True)
            con.reset()
        else:
            print("arm the Ctrl-C trap, then power-cycle the device", flush=True)
        if not con.trap(trap_timeout):
            con.close()
            raise SystemExit("TRAP FAILED")
    print("LK caught", flush=True)
    if not con.enter_raw_shell(extra_cmdline=extra_cmdline):
        con.close()
        raise SystemExit("RAW SHELL NOT READY")
    print("raw shell up", flush=True)
    return con


def prepare(con) -> None:
    con.prepare()
    if not con.mount_data():
        con.close()
        raise SystemExit("DATA MOUNT FAILED -- nothing written, console left open")
    if "WT_0" not in con.paced("touch %s/.wt && rm %s/.wt; echo WT_$?" % (DATA_ROOT, DATA_ROOT), 3):
        con.close()
        raise SystemExit("%s is not writable -- nothing written" % DATA_ROOT)
    print("%s mounted and writable" % DATA_ROOT, flush=True)


def stage_awk(con, path: str = AWK_STAGING) -> bool:
    """Write the base64 decoder to the box as its own file, in short lines.

    Each append is confirmed, so a lost line is retried instead of leaving a
    program that fails only when it is first used; the decoded file's md5 is
    still the judge. The cost is paid only when the first two decoders left
    nothing (V6), never on the openssl path (V5).
    """
    con.paced("rm -f %s" % path, 2)
    missed = 0
    for index, chunk in enumerate(AWK_B64_LINES):
        if not con.confirmed(awk_append(index, chunk, path), awk_marker_ok(index),
                             wait=1.0, tries=3):
            missed += 1
    if missed:
        print("  awk decoder: %d chunk(s) unconfirmed (md5 will decide)" % missed,
              flush=True)
    return not missed


def send_file(con, local: Path, remote: str, pace_wait: float) -> bool:
    data = local.read_bytes()
    if b"\r\n" in data:
        raise SystemExit("%s has CRLF line endings; the raw shell would mangle it" % local)
    lines = b64_lines(data)
    want = hashlib.md5(data, usedforsecurity=False).hexdigest()
    con.paced("rm -f %s" % STAGING, 2)
    missed = 0
    for index, line in enumerate(lines):
        if not con.confirmed(confirmed_line(index, line), marker_ok(index),
                             wait=pace_wait, tries=3):
            missed += 1
            print("  line %d unconfirmed after 3 tries (md5 will decide)" % index, flush=True)
        if index and index % 200 == 0:
            print("  %s: %d/%d lines" % (local.name, index, len(lines)), flush=True)
    dest = data_path(remote)
    out = con.paced("\n".join(decode_first_lines(STAGING, dest)), wait=6)
    # The awk decoder is staged only when openssl and base64 both left nothing.
    # `NE_0` is echo-immune: the echoed line carries the literal `$?`.
    if "NE_0" not in con.paced("[ -s %s ]; echo NE_$?" % dest, wait=3):
        stage_awk(con)
        out += con.paced(decode_awk_line(STAGING, dest), wait=8)
    out += con.paced("md5sum %s" % dest, wait=4)
    got = parse_md5(out)
    good = got == want
    print("%s -> %s : %s%s" % (local, data_path(remote),
                               "OK" if good else "MD5 MISMATCH",
                               " (%d unconfirmed lines)" % missed if missed else ""),
          flush=True)
    if not good:
        print("  want %s got %s" % (want, got), flush=True)
    return good


def run_cmdlist(con, path: Path) -> None:
    lines = [ln.strip() for ln in path.read_text(encoding="utf-8").splitlines()
             if ln.strip() and not ln.lstrip().startswith("#")]
    print("--- cmdlist: %d commands ---" % len(lines), flush=True)
    for index, line in enumerate(lines, 1):
        print(">>> [%d] %s" % (index, line), flush=True)
        print(con.paced(line, wait=4.0)[-800:], flush=True)


def main() -> int:
    try:  # a GBK console must never kill a live serial session (2026-11-09)
        sys.stdout.reconfigure(errors="replace")
    except Exception:
        pass

    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", nargs="?", default="COM6")
    ap.add_argument("pairs", nargs="*", metavar="local remote",
                    help="file pairs to upload; remote is relative to /data")
    ap.add_argument("--cmdlist", help="file of raw-shell commands to run (read-only use)")
    ap.add_argument("--resume", action="store_true", help="reuse a live raw shell, skip the trap")
    ap.add_argument("--at-lk", action="store_true",
                    help="the LK console is already caught; skip the trap")
    ap.add_argument("--reboot", action="store_true", help="reboot -f once every file verified")
    ap.add_argument("--yes", action="store_true", help="required for any write or reboot")
    ap.add_argument("--reset", choices=["sysrq"],
                    help="reset a wedged box over the console (BREAK + SysRq b) instead of "
                         "waiting for a power cycle")
    ap.add_argument("--log-dir", default="_local/evidence/lk")
    ap.add_argument("--trap-timeout", type=float, default=600.0)
    ap.add_argument("--root", metavar="DEV",
                    help="append root=DEV rootwait (rescue a boot image with no root=)")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    if len(args.pairs) % 2:
        return int(bool(sys.stderr.write("unpaired argument %r\n" % args.pairs[-1])) or 2)
    jobs = [(Path(args.pairs[i]), args.pairs[i + 1]) for i in range(0, len(args.pairs), 2)]
    for _, remote in jobs:
        safe_remote(remote)
    if not jobs and not args.cmdlist:
        ap.print_help()
        return 2
    if (jobs or args.reboot) and not args.yes:
        sys.stderr.write("refusing to write or reboot without --yes\n")
        return 2

    extra = "root=%s rootwait" % args.root if args.root else ""
    con = attach(args.port, Path(args.log_dir), args.resume, args.trap_timeout, extra,
                 args.at_lk, args.reset or "")
    try:
        prepare(con)
        if args.cmdlist:
            run_cmdlist(con, Path(args.cmdlist))
        ok = True
        for local, remote in jobs:
            ok = send_file(con, local, remote, 1.5) and ok
        if not ok:
            print("*** md5 veto: nothing rebooted, console left open ***", flush=True)
            return 4
        con.paced("sync", wait=4)
        if not jobs:
            print("*** cmdlist done -- console left open ***", flush=True)
        elif args.reboot:
            print("*** all files verified -- reboot -f ***", flush=True)
            con.paced("reboot -f", wait=5)
        else:
            print("*** all files verified -- console left open (no --reboot) ***", flush=True)
        return 0
    finally:
        con.close()


if __name__ == "__main__":
    sys.exit(main())
