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
   `base64`, or BusyBox `awk` (V6 has only the last one, measured 2026-12-12).
E. `sync`, and `reboot -f` only when every file matched its md5.

Hard-won rules encoded here (see docs/runbooks/lk-raw-shell.md)
--------------------------------------------------------------
1. Character pacing of 6 ms; faster drops characters on the LK console.
2. `cmd && echo MARK_0` is fooled by the echoed command line -- always
   `cmd; echo MARK_$?`.
3. The raw rootfs is read-only with no /dev/null: no redirection, no 2>&1.
4. Partition minors drift between boots: read /proc/partitions, never hard-code.
5. md5 is a one-vote veto. A single mismatch means no reboot, console left open.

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

sys.path.insert(0, str(Path(__file__).resolve().parent))

DATA_ROOT = "/mnt/data"
STAGING = "/mnt/w.b64"
MARK_RE = re.compile(r"__WOK(\d+)_(\d+)")

# The payload arrives base64-encoded and is decoded on the box. The V5 raw shell
# has `openssl base64 -d`; some images carry BusyBox `base64 -d`; V6's BusyBox
# (OpenWrt, measured 2026-12-12) has neither and does have `awk`. The decoders
# are tried in that order, and each writes the destination itself: a decoder
# that fails truncates its own attempt, so a partial write from one is never
# left standing as another's output. The awk form is plain arithmetic and
# `printf "%c"` - no `and()`/`lshift()` and no `ord()` - because that is the
# subset the measured BusyBox awk has; the alphabet is looked up with `index()`,
# and a `=` (index 0, minus one) ends the group.
B64_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
AWK_B64 = ("BEGIN{b=\"%s\"}"
           "{for(i=1;i<=length($0);i+=4){"
           "a=index(b,substr($0,i,1))-1;c=index(b,substr($0,i+1,1))-1;"
           "e=index(b,substr($0,i+2,1))-1;d=index(b,substr($0,i+3,1))-1;"
           "if(a<0||c<0)continue;printf \"%%c\",a*4+int(c/16);"
           "if(e<0)break;printf \"%%c\",(c%%16)*16+int(e/4);"
           "if(d<0)break;printf \"%%c\",(e%%4)*64+d}}" % B64_ALPHABET)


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


def decode_shell(staging: str, dest: str) -> str:
    """One shell line that decodes |staging| into |dest| with the first decoder
    the box has: `openssl`, then `base64`, then `awk`."""
    return ("(openssl base64 -d < %s > %s || base64 -d < %s > %s "
            "|| awk '%s' %s > %s)" % (staging, dest, staging, dest, AWK_B64,
                                      staging, dest))


def decode_command(remote: str) -> str:
    """Decode the staged base64 into its final place and hash it in one round trip."""
    dest = data_path(remote)
    parent = dest.rsplit("/", 1)[0]
    return "mkdir -p %s; %s; md5sum %s" % (parent, decode_shell(STAGING, dest), dest)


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
           reset: str = "") -> "Console":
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


def send_file(con, local: Path, remote: str, pace_wait: float) -> bool:
    data = local.read_bytes()
    if b"\r\n" in data:
        raise SystemExit("%s has CRLF line endings; the raw shell would mangle it" % local)
    lines = b64_lines(data)
    want = hashlib.md5(data).hexdigest()
    con.paced("rm -f %s" % STAGING, 2)
    missed = 0
    for index, line in enumerate(lines):
        if not con.confirmed(confirmed_line(index, line), marker_ok(index),
                             wait=pace_wait, tries=3):
            missed += 1
            print("  line %d unconfirmed after 3 tries (md5 will decide)" % index, flush=True)
        if index and index % 200 == 0:
            print("  %s: %d/%d lines" % (local.name, index, len(lines)), flush=True)
    out = con.paced(decode_command(remote), wait=8)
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
