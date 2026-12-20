#!/usr/bin/env python3
"""lk_flash.py -- write A/B slot partitions from the LK raw shell behind hard on-device gates.

Ported from the V4 pair deploy2.sh (device-side gated flasher) and
lk_flash_v4.py (PC-side kick/poll driver). The V5 shape keeps the mechanism and
drops the V4 scaffolding:

  V4                                    V5
  ------------------------------------  ---------------------------------------
  curl the plan from a PC depot         plan is uploaded line by line through
                                        lk_write.py (base64, per-line ack, md5)
  gates inside one 67-line shell script  same gates, generated from --part/--sum
  PC only kicks and polls                PC only kicks and polls

Dual-V5 A/B layout (ADR-0050)
-----------------------------
Only the four OS slot partitions are writable (`p25` `boot_a`, `p26` `rootfs_a`,
`p38` `boot_b`, `p39` `rootfs_b`); B0 partitions (`p1`..`p24`, `p27`..`p37`) and
`/dev/mmcblk0` are unreachable.

Gates, in order
---------------
1. the source exists under /data and is not larger than the partition;
2. boot partitions (`p25`, `p38`) additionally must be **exactly** the partition
   size: LK authenticates the whole 32 MiB, so a short image is a brick risk;
3. the block node is built from /proc/partitions, never hard-coded;
4. rootfs (`p26`/`p39`) is written before boot (`p25`/`p38`), `dd`, then `sync`;
5. read-back hash. For `p25`/`p38` that is the whole partition. For a rootfs
   (`p26`/`p39`) the image occupies a prefix of the 128 MiB partition, so
   exactly FS bytes are hashed through "head -c";
6. bootctrl (optional: `a`, `b`, or `clear`) is written to p1 offset 2060 and
   verified by comparing the read-back with the bytes that were written;
7. "ALL OK" only when every gate passed; reboot only with --reboot.

--skip-if-match NAME (repeatable) adds a pre-read before the dd: the partition
is hashed with exactly the reader the verify step would use, and when *every*
supplied --sum digest already matches, the write for that partition is skipped
and reported as "SKIP <name> already-matching" (the partition still counts as
verified - the pre-read is the same read-back proof). A partition whose digest
differs, or whose hash tool never answered, takes the normal write path and its
gates unchanged; boot partitions (`p25`, `p38`) stay written last.

Safety
------
* Only the A/B slot partitions (`p25`, `p26`, `p38`, `p39`) are addressable via
  `--part`; B0 partitions and raw `/dev/mmcblk0` are rejected (the plan uses
  generated nodes below /mnt).
* --yes is required. --reboot is separate: a verified write can be left
  un-rebooted for inspection.
* Any gate failure prints "GATE: <reason>", leaves the console open, and the
  tool exits non-zero without rebooting.

Usage
-----
  # Restore slot A:
  python tools/devkit/lk_flash.py --yes --at-lk \
      --part p26=/data/v5/update/rootfs-v5.0.0-alpha.42.squashfs \
      --sum p26=sha256:... \
      --part p25=/data/v5/update/boot-g26.img \
      --sum p25=sha256:... \
      --bootctrl a --reboot

  # Flash slot B:
  python tools/devkit/lk_flash.py --yes --at-lk \
      --part p39=/data/v5/update/rootfs-v5.0.0-alpha.42.squashfs \
      --sum p39=sha256:... \
      --part p38=/data/v5/update/boot-g26.img \
      --sum p38=sha256:... \
      --bootctrl b --reboot

  # inspect a finished plan without touching the device
  python tools/devkit/lk_flash.py --part p25=/data/x.img --sum p25=md5:... --print-plan
"""
from __future__ import annotations

import argparse
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import lk_write  # noqa: E402

PLAN_REL = "v5/tmp/.lkplan.sh"
PLAN = "/mnt/data/" + PLAN_REL
PLOG = "/mnt/data/v5/tmp/.lkplan.log"
BOOT_PARTS = frozenset({"p25", "p38"})
ROOTFS_PARTS = frozenset({"p26", "p39"})
SLOT_PARTS = BOOT_PARTS | ROOTFS_PARTS
SLOT_A_PARTS = frozenset({"p25", "p26"})
SLOT_B_PARTS = frozenset({"p38", "p39"})
SAFE_DEV = re.compile(r"^[A-Za-z0-9._/-]+$")
BOOTCTRL = {
    "a": "\\017\\000\\001\\000\\000\\016\\000\\001\\000\\000",
    "b": "\\016\\000\\001\\000\\000\\017\\000\\001\\000\\000",
    "clear": "\\000\\000\\001\\000\\000\\016\\000\\001\\000\\000",
}


# ---------------------------------------------------------------- pure helpers
def part_name(raw: str) -> str:
    """p25/p26/p38/p39 or /dev/mmcblk0pNN -> pNN; B0 and raw disk are rejected."""
    name = raw.strip().split("/")[-1]
    if name.startswith("mmcblk0"):
        name = name[len("mmcblk0"):]
    if name not in SLOT_PARTS:
        raise ValueError("not a writable A/B slot partition (p25, p26, p38, p39): %r" % raw)
    return name


def check_dev_path(path: str) -> str:
    if not SAFE_DEV.match(path) or ".." in Path(path).parts:
        raise ValueError("unsafe source path: %r" % path)
    if not path.startswith("/data/"):
        raise ValueError("source must live under /data: %r" % path)
    return path


def parse_sum(raw: str) -> tuple[str, str, str]:
    """p25=sha256:<hex> -> (part, algo, hex). Only md5 and sha256 are accepted."""
    if "=" not in raw or ":" not in raw:
        raise ValueError("--sum wants PART=ALGO:HEX, got %r" % raw)
    part, rest = raw.split("=", 1)
    algo, digest_in = rest.split(":", 1)
    algo = algo.strip().lower()
    digest = digest_in.strip().lower()
    widths = {"md5": 32, "sha256": 64}
    if algo not in widths:
        raise ValueError("unsupported algorithm %r" % algo)
    if len(digest) != widths[algo] or not re.fullmatch(r"[0-9a-f]+", digest):
        raise ValueError("bad %s digest %r" % (algo, digest))
    return part_name(part), algo, digest


def build_plan(parts: dict[str, str], sums: dict[str, dict[str, str]],
               bootctrl: str | None, reboot: bool, stamp: str,
               skip_if_match: frozenset[str] = frozenset()) -> str:
    part_set = set(parts)
    if bootctrl == "a" and part_set and part_set <= SLOT_B_PARTS:
        raise ValueError("--bootctrl a conflicts with B-only partitions %s" % sorted(parts))
    if bootctrl == "b" and part_set and part_set <= SLOT_A_PARTS:
        raise ValueError("--bootctrl b conflicts with A-only partitions %s" % sorted(parts))
    out = [
        "#!/bin/sh",
        "# generated by tools/devkit/lk_flash.py %s -- do not edit on the device" % stamp,
        "L=%s" % PLOG,
        ": > $L",
        'say() { echo "$*" >> $L; echo "$*"; }',
        'gate() { echo "GATE: $*" >> $L; echo "GATE: $*"; exit 1; }',
        "VERIFIED=",
        'say "plan start uptime=$(cut -d" " -f1 /proc/uptime)"',
    ]
    # Boot partitions (p25, p38) last: they are the boot selectors, so they must
    # be the final OS images written before bootctrl.
    for name in sorted(parts, key=lambda n: (n in BOOT_PARTS, n)):
        # /data is the device path; in the raw shell the partition is at /mnt/data.
        source = "/mnt" + check_dev_path(parts[name])
        wants = sums.get(name, {})
        if not wants:
            raise ValueError("%s has no --sum; refusing to write an unverifiable image" % name)
        out += [
            "",
            "say '== %s =='" % name,
            "S=%s" % source,
            '[ -f "$S" ] || gate "%s source missing"' % name,
            "set -- $(grep ' %s$' /proc/partitions)" % ("mmcblk0" + name),
            '[ -n "$2" ] || gate "%s not in /proc/partitions"' % name,
            "SZ=$(( $3 * 1024 ))",
            'FS=$(wc -c < "$S")',
        ]
        if name in BOOT_PARTS:
            # LK authenticates the whole 32 MiB partition: a short image is a brick risk.
            out.append('[ "$FS" = "$SZ" ] || gate "%s must be exactly $SZ bytes '
                       '(LK hashes the whole partition), got $FS"' % name)
        else:
            out.append('[ "$FS" -le "$SZ" ] || gate "%s image $FS > partition $SZ"' % name)
        out.append("rm -f /mnt/n%s; mknod /mnt/n%s b $1 $2 || gate \"%s mknod\""
                   % (name, name, name))

        # The reader a read-back uses, per algorithm: the whole partition for
        # boot_a/boot_b (LK authenticates all of it), exact image bytes for rootfs.
        readers: dict[str, tuple[str, str]] = {}
        for algo in sorted(wants):
            if algo == "sha256":
                tool = "sha256sum"
                reader = ("sha256sum /mnt/n%s" % name if name in BOOT_PARTS
                          else "head -c $FS /mnt/n%s | sha256sum" % name)
            else:
                tool = "md5sum"
                reader = ("md5sum /mnt/n%s" % name if name in BOOT_PARTS
                          else "head -c $FS /mnt/n%s | md5sum" % name)
            readers[algo] = (tool, reader)

        # Probing with "command -v X" is unusable here: /dev/null may not exist, the
        # redirection failure cancels the whole && chain and silently skips the gate
        # (observed 2026-11-10), and the vendor raw shell has no "command" builtin
        # at all -- it answers "command: not found", the probe yields nothing, and a
        # completed write is then refused as unverifiable (observed 2026-11-11, p25).
        # Run the tool on a tiny always-present file and count the checks that ran.
        write_lines = [
            'say "%s writing $FS bytes of $SZ"' % name,
            'dd if="$S" of=/mnt/n%s bs=65536 || gate "%s dd"' % (name, name),
            "sync",
            "CK=0",
        ]
        for algo, (tool, reader) in readers.items():
            write_lines.append(
                'T=$(%s /proc/uptime | cut -d" " -f1); [ -n "$T" ] && '
                '{ [ "$(%s | cut -d" " -f1)" = %s ] '
                '|| gate "%s %s mismatch"; CK=$((CK+1)); say "%s %s OK"; }'
                % (tool, reader, wants[algo], name, algo, name, algo))
        write_lines.append(
            '[ "$CK" -gt 0 ] || gate "%s: no hash tool available, refusing to trust the write"'
            % name)

        if name in skip_if_match:
            # Pre-read the partition with the verify reader itself; skip only when
            # every supplied digest was actually checked and matched (SK_N counts
            # the probes that ran, so a missing hash tool degrades to the write
            # path and its CK gate instead of a silent skip).
            out.append("SK_N=0; SK_OK=0")
            for algo, (tool, reader) in readers.items():
                out.append(
                    'T=$(%s /proc/uptime | cut -d" " -f1); [ -n "$T" ] && '
                    '{ [ "$(%s | cut -d" " -f1)" = %s ] && SK_OK=$((SK_OK+1)); '
                    'SK_N=$((SK_N+1)); }' % (tool, reader, wants[algo]))
            out += [
                'if [ "$SK_N" -gt 0 ] && [ "$SK_OK" = "$SK_N" ]; then',
                '  say "%s skip already-matching"' % name,
                "else",
            ]
            out += ["  " + line for line in write_lines]
            out.append("fi")
        else:
            out += write_lines
        out.append('VERIFIED="$VERIFIED %s"' % name)
    if bootctrl:
        out += [
            "",
            "say '== bootctrl %s =='" % bootctrl,
            "set -- $(grep ' mmcblk0p1$' /proc/partitions)",
            '[ -n "$2" ] || gate "p1 not in /proc/partitions"',
            "rm -f /mnt/np1; mknod /mnt/np1 b $1 $2 || gate \"p1 mknod\"",
            "printf '%s' > /mnt/bc" % BOOTCTRL[bootctrl],
            "W=$(wc -c < /mnt/bc)",
            'dd if=/mnt/bc of=/mnt/np1 bs=1 seek=2060 conv=notrunc || gate "bootctrl dd"',
            "dd if=/mnt/np1 bs=1 skip=2060 count=$W | cmp -s - /mnt/bc "
            "|| gate 'bootctrl readback mismatch'",
            "say 'bootctrl OK'",
        ]
    out += [
        "",
        "sync",
        'say "ALL OK verified:$VERIFIED"',
    ]
    if reboot:
        out += [
            "say 'rebooting'",
            "sleep 1",
            "reboot -f || echo b > /proc/sysrq-trigger",
        ]
    return "\n".join(out) + "\n"


def selftest() -> int:
    assert part_name("p25") == "p25"
    assert part_name("/dev/mmcblk0p26") == "p26"
    assert part_name("p38") == "p38"
    assert part_name("/dev/mmcblk0p39") == "p39"
    for bad in ["p1", "p23", "p36", "p46", "p0", "p99", "etc/passwd"]:
        try:
            part_name(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted %r" % bad)
    assert check_dev_path("/data/v5/x.img") == "/data/v5/x.img"
    for bad in ["/tmp/x", "/data/../etc/x", "/data/x;rm", "/data/a b"]:
        try:
            check_dev_path(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted %r" % bad)
    part, algo, digest = parse_sum("p25=sha256:" + "a" * 64)
    assert (part, algo, digest) == ("p25", "sha256", "a" * 64)
    assert parse_sum("p38=md5:" + "b" * 32)[0] == "p38"
    for bad in ["p25=sha1:" + "a" * 40, "p25=nohash", "p23=sha256:" + "a" * 64]:
        try:
            parse_sum(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted %r" % bad)

    plan = build_plan({"p25": "/data/x.img", "p26": "/data/r.squashfs"},
                      {"p25": {"md5": "c" * 32}, "p26": {"md5": "d" * 32}},
                      "a", False, "test")
    assert plan.index("mmcblk0p26") < plan.index("mmcblk0p25"), "p25 must be written last"
    assert "seek=2060" in plan and "cmp -s -" in plan
    assert "p39" not in plan and "/dev/mmcblk0" not in plan
    assert "S=/mnt/data/x.img" in plan, "source must be relocated into the raw mount"
    assert "reboot -f" not in plan
    # p25/p38 must be exact, the rootfs must be a prefix
    assert plan.count("must be exactly") == 1
    assert plan.index("head -c $FS /mnt/np26") < plan.index("mmcblk0p25")
    assert "head -c $FS /mnt/np25" not in plan

    plan_b = build_plan({"p38": "/data/x.img", "p39": "/data/r.squashfs"},
                        {"p38": {"md5": "c" * 32}, "p39": {"md5": "d" * 32}},
                        "b", False, "test", skip_if_match=frozenset(("p38", "p39")))
    assert plan_b.index("mmcblk0p39") < plan_b.index("mmcblk0p38"), "p38 must be written last"
    assert "head -c $FS /mnt/np39" in plan_b and "head -c $FS /mnt/np38" not in plan_b
    assert "\\016\\000\\001\\000\\000\\017\\000\\001\\000\\000" in plan_b

    assert "reboot -f" in build_plan({"p25": "/data/x.img"},
                                     {"p25": {"md5": "c" * 32}}, None, True, "test")
    try:
        build_plan({"p25": "/data/x.img"}, {}, None, False, "t")
    except ValueError:
        pass
    else:
        raise AssertionError("built a plan with no sums")
    try:
        build_plan({"p38": "/data/x.img"}, {"p38": {"md5": "c" * 32}}, "a", False, "t")
    except ValueError:
        pass
    else:
        raise AssertionError("accepted --bootctrl a for Slot B")

    # --skip-if-match: pre-read with the verify reader, skip branch before the dd,
    # gates and the CK refusal kept, p25 still written last, both still verified.
    skip_plan = build_plan({"p25": "/data/x.img", "p26": "/data/r.squashfs"},
                           {"p25": {"md5": "c" * 32}, "p26": {"md5": "d" * 32}},
                           "a", False, "test", skip_if_match=frozenset(("p25", "p26")))
    assert skip_plan.count("skip already-matching") == 2
    assert skip_plan.index('SK_N=0; SK_OK=0') < skip_plan.index('dd if="$S" of=/mnt/np26')
    assert 'if [ "$SK_N" -gt 0 ] && [ "$SK_OK" = "$SK_N" ]; then' in skip_plan
    assert "no hash tool available" in skip_plan, "a skip plan keeps the CK refusal"
    assert 'VERIFIED="$VERIFIED p26"' in skip_plan and 'VERIFIED="$VERIFIED p25"' in skip_plan
    assert skip_plan.index("mmcblk0p26") < skip_plan.index("mmcblk0p25"), \
        "p25 must be written last even with skips"
    print("selftest ok")
    return 0


# ---------------------------------------------------------------- device driver
def wait_for_marker(con, want: str, absent: str, timeout: float, poll: float = 5.0) -> str:
    """Poll the on-device log; return the tail when want appears, raise on absent."""
    end = time.time() + timeout
    tail = ""
    while time.time() < end:
        tail = con.paced("tail -n 4 %s" % PLOG, wait=8)
        if want in tail:
            return tail
        if absent in tail:
            raise SystemExit("plan failed:\n%s" % tail)
        time.sleep(poll)
    raise SystemExit("plan timed out after %.0fs, last log:\n%s" % (timeout, tail))


def main() -> int:
    try:  # a GBK console must never kill a live serial session (2026-11-09)
        sys.stdout.reconfigure(errors="replace")
    except Exception:
        pass

    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port", nargs="?", default="COM6")
    ap.add_argument("--part", action="append", default=[], metavar="NAME=PATH",
                    help="partition to write and the image in /data to write from")
    ap.add_argument("--sum", action="append", default=[], metavar="NAME=ALGO:HEX",
                    help="expected hash (md5 and/or sha256, repeatable)")
    ap.add_argument("--skip-if-match", action="append", default=[], metavar="NAME",
                    help="pre-hash this partition and skip its write when it "
                         "already matches every --sum digest")
    ap.add_argument("--bootctrl", choices=sorted(BOOTCTRL), help="slot state to write")
    ap.add_argument("--reboot", action="store_true", help="reboot only after every gate passed")
    ap.add_argument("--resume", action="store_true", help="reuse a live raw shell")
    ap.add_argument("--reset", choices=["sysrq"],
                    help="reset a wedged box over the console (BREAK + SysRq b) instead of "
                         "waiting for a power cycle")
    ap.add_argument("--at-lk", action="store_true",
                    help="the LK console is already caught; skip the trap")
    ap.add_argument("--yes", action="store_true", help="required for any write")
    ap.add_argument("--print-plan", action="store_true", help="render the plan and exit")
    ap.add_argument("--timeout", type=float, default=900.0, help="plan wall clock")
    ap.add_argument("--log-dir", default="_local/evidence/lk")
    ap.add_argument("--trap-timeout", type=float, default=600.0)
    ap.add_argument("--root", metavar="DEV",
                    help="append root=DEV rootwait when catching LK (rescue boot)")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    parts: dict[str, str] = {}
    for raw in args.part:
        if "=" not in raw:
            ap.error("--part wants NAME=PATH, got %r" % raw)
        name, path = raw.split("=", 1)
        try:
            parts[part_name(name)] = check_dev_path(path)
        except ValueError as exc:
            ap.error(str(exc))
    sums: dict[str, dict[str, str]] = {}
    for raw in args.sum:
        try:
            name, algo, digest = parse_sum(raw)
        except ValueError as exc:
            ap.error(str(exc))
        sums.setdefault(name, {})[algo] = digest
    for name in sums:
        if name not in parts:
            ap.error("--sum for %s but no --part %s" % (name, name))
    skips: set[str] = set()
    for raw in args.skip_if_match:
        try:
            name = part_name(raw)
        except ValueError as exc:
            ap.error(str(exc))
        if name not in parts:
            ap.error("--skip-if-match for %s but no --part %s" % (name, name))
        if name not in sums:
            ap.error("--skip-if-match for %s but no --sum %s" % (name, name))
        skips.add(name)
    if not parts:
        ap.print_help()
        return 2

    stamp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    try:
        plan_text = build_plan(parts, sums, args.bootctrl, args.reboot, stamp,
                               frozenset(skips))
    except ValueError as exc:
        ap.error(str(exc))
    if args.print_plan:
        print(plan_text)
        return 0
    if not args.yes:
        sys.stderr.write("refusing to write without --yes\n")
        return 2

    log_dir = Path(args.log_dir)
    log_dir.mkdir(parents=True, exist_ok=True)
    plan_path = log_dir / ("lk-plan-%s.sh" % time.strftime("%Y%m%d-%H%M%S"))
    plan_path.write_text(plan_text, encoding="utf-8", newline="\n")
    print("plan -> %s" % plan_path, flush=True)

    extra = "root=%s rootwait" % args.root if args.root else ""
    con = lk_write.attach(args.port, log_dir, args.resume, args.trap_timeout, extra,
                          args.at_lk, args.reset or "")
    try:
        lk_write.prepare(con)
        if not lk_write.send_file(con, plan_path, PLAN_REL, 1.0):
            print("*** plan upload failed verification -- nothing executed ***", flush=True)
            return 4
        # Foreground: backgrounding needs /dev/null, and a queued poll while the
        # plan runs would execute later as a stray command.
        out = con.paced("sh %s" % PLAN, wait=300, until=(b"ALL OK", b"GATE:"))
        print(out[-600:], flush=True)
        # Decide from what the plan itself printed: after a --reboot the console is
        # gone, so a follow-up "tail" would just time out and misreport a success.
        if "GATE:" in out:
            raise SystemExit("plan failed: " + out[-600:])
        if "ALL OK" not in out:
            tail = con.paced("tail -n 6 %s" % PLOG, wait=10)
            if "GATE:" in tail:
                raise SystemExit("plan failed: " + tail)
            if "ALL OK" not in tail:
                tail = wait_for_marker(con, "ALL OK", "GATE:", args.timeout)
        print("*** every gate passed on device ***", flush=True)
        if args.reboot:
            print("device is rebooting; watch the console for boot markers", flush=True)
        return 0
    finally:
        con.close()


if __name__ == "__main__":
    sys.exit(main())
