#!/usr/bin/env python3
"""drill.py - the whole flash loop as one unattended command.

A drill is the loop this project runs several times a day by hand: record what
the device holds, put a new image on it, wait for it to come back, and prove it
came back healthy. Doing it by hand costs a session of copy-paste and gets the
order wrong under pressure - the 2026-11-17 soak lost a boot exactly because a
"small" step (the p25 row in flash-state) was skipped.

This tool runs seven steps, in this order, and writes one evidence file:

  1. preflight  the device lock, SSH, and what slot A currently holds - both
                partition hashes, so the session knows what it is deciding
  2. decision   flash or skip, from the slot's own hashes vs the local images
  3. stage      make /data/v5/update and /data/v5/tmp, then push both images to
                /data over TCP (devput, `68 MiB/s), skipping a file that is
                already there with the same hash
  4. flash      lk_flash's LK trap: p26, p25, bootctrl, reboot, every write
                gated, and a partition that already matches its --sum is
                skipped after a pre-read that *is* the proof
  5. boot       drop the host-key pin the replaced image wrote, then poll SSH,
                and the console only if SSH never arrives
  6. accept     the health plane's overall verdict, the release identity, and
                the device's own hashes against the local files; --skip-rows
                names rows the venue cannot satisfy tonight, and the report
                records the exemption
  7. report     _local/evidence/<date>-drill/report.md, lock released

A drill is idempotent where evidence allows. Preflight compares the slot's own
hashes with the local images and skips stage+flash entirely when both already
match (--force-flash overrides - the two writes buy nothing the read has not
proved); stage re-verifies what is on /data and sends only what differs; the
flash plan pre-reads each partition and skips a matching write. A failed
session is therefore resumed by rerunning the same command - each step does
only the work that is left. --resume <dir> adds a guard: it refuses to
continue toward images other than the ones the recorded session was flashing.

What it deliberately does not do: build the images. Image assembly has owners
(`make p1-rootfs`, `tools/build/rootfs_release.py`, `tools/build/bootimg.py`
plus the vendor signing step in docs/reference/boot-image-signing.md) and a
drill that silently built something would make the flash the *second* thing
that happened. Name the images; the drill moves and proves them.

Exit codes: 0 the device came back and passed acceptance; 1 a step failed (the
report says which, and the lock is released); 2 the arguments are wrong; 3 the
flash identity held - version, dirty and both partition hashes - but the
health plane never published ok inside the settle window. That is a tail to
re-judge (rerun the same command, or --resume), not a flash to redo. A venue
that cannot satisfy a row at all says so with --skip-rows: the pass is then
explicit about its exemption, in the verdict line and in the report.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import pathlib
import re
import subprocess
import sys
import time

import boot_audit
import device_lock
import sshopts
from boot_audit import health_snapshot, image_version, sha256_file, sh, ssh
from stocktrip import clear_known_host

# The five checks and their verdict live in boot_audit.py, because the update
# chain's deploy path (deploy.py) asks the same question at a lighter bar. The
# names below are the drill's own, so its call sites and its test read unchanged.
IDENTITY_CHECKS = boot_audit.AUDIT_IDENTITY


def judge_accept(checks):
    """The drill's verdict: a plane miss is a tail (exit 3), never a failure.

    boot_audit's default treats a row the plane *holds* at 'down' as a failure.
    The drill keeps the looser contract because its job is to say whether the
    flash landed, and 2026-11-18 proved a plane verdict can lag a healthy box by
    minutes (10 s after one boot, 266 s after the next, same images). deploy.py
    sits on a boot it just applied and is the caller that wants the strict one.
    """
    return boot_audit.judge(checks, severe=())

ROOT = pathlib.Path(__file__).resolve().parents[2]
KEY = boot_audit.KEY
HOST = boot_audit.HOST
REMOTE_DIR = "/data/v5/update"
PORT = os.environ.get("LG_SERIAL", "COM6")

# V5's first boot lays these out; the V6 prototype has no /data/v5 at all
# (measured 2026-12-12: push died on "...part: nonexistent directory" and the
# directory had to be made by hand under the lock). A drill makes them itself.
STAGING_DIRS = ("/data/v5/update", "/data/v5/tmp")
# Every SSH call the drill makes is root (boot_audit.ssh); staging must use the
# same identity. push.py's default is the V5 legacy `toor`, which the V6 box
# refuses with `Authentication failed` (measured 2026-12-12).
PUSH_USER = "root"
# The recover probe's marker carries `$$`: the console echo prints it literally
# and the shell expands it to its pid, so the echoed command line can never be
# mistaken for the answer. The old probe ended in `echo BOOTED`, and "BOOTED"
# was in its own echo, so a raw shell read as already-booted (2026-12-12).
RECOVER_PROBE = "test -d /run/v5 && echo V5B_$$ || echo V5R_$$"
# The bootctrl record: ten bytes, as lk_bootctrl writes and tripbackup captures.
BOOTCTRL_OFFSET = 2060
BOOTCTRL_BYTES = 10


def plan_decision(device, local, force_flash=False):
    """Decide whether this session writes anything, from the slot's own hashes.

    Pure on purpose: the decision turns two hash reads into a whole skipped
    flash, so the reasoning belongs where a host test can pin it. The hashes
    are the authority - a box whose p25 and p26 already equal the local images
    is running exactly this pair, and writing the same bytes again proves
    nothing the read has not already proved. One changed partition still
    flashes (the plan's --skip-if-match handles the unchanged one).
    """
    if force_flash:
        return "flash", "--force-flash: the operator asked for the write"
    same = sorted(n for n in ("p25", "p26") if device.get(n) == local.get(n))
    if same == ["p25", "p26"]:
        return "skip", "already on device (p25 %s, p26 %s)" % (
            local["p25"][:8], local["p26"][:8])
    changed = [n for n in ("p25", "p26") if n not in same]
    return "flash", "changed: %s" % ", ".join(changed)


def parse_pre_state(text):
    """Parse the prefixed pre-state lines; a field that is not there stays absent.

    Pure on purpose: the parsing is where a report goes quietly wrong (a column
    shift, a JSON body split over lines), and it is the one part of the pre-state
    read a host test can own.
    """
    out = {}
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("K="):
            out["kernel"] = line[2:]
        elif line.startswith("P25="):
            out["p25"] = line[4:]
        elif line.startswith("P26="):
            out["p26"] = line[4:]
        elif line.startswith("REL="):
            try:
                out["release"] = json.loads(line[4:])
            except json.JSONDecodeError:
                out["release_raw"] = line[4:]
        elif line.startswith("BC="):
            out["bootctrl"] = line[3:]
        elif line.startswith("DEVDIR="):
            out["dev_dir"] = line[7:]
        elif line.startswith("DATA_DEV="):
            out["data_dev"] = line[9:]
        elif line.startswith("DATA_FREE="):
            out["data_free"] = line[10:]
    return out


def bootctrl_read(source="/dev/mmcblk0p1"):
    """The bootctrl record as one whitespace-free hex token, with the reader the
    box has: `hexdump` first, `od` as the fallback.

    V6's BusyBox has no `od` (measured 2026-12-12: `od: not found`, and the
    pre-state's BC field came back empty) while V5's has both; the capture tool
    (tripbackup) already tries hexdump first for the same reason. Both forms
    print the same ten bytes, and stripping the whitespace keeps the report's
    field one token on either box. The ten bytes are the record `lk_bootctrl`
    writes and `tripbackup` captures; the old read took twelve and so carried
    two bytes that are not the record.
    """
    dd = ("dd if=%s bs=1 skip=%d count=%d 2>/dev/null"
          % (source, BOOTCTRL_OFFSET, BOOTCTRL_BYTES))
    return ("BC=$(%s | hexdump -v -e '1/1 \" %%02x\"' 2>/dev/null | tr -d ' \\n'); "
            "[ -n \"$BC\" ] || BC=$(%s | od -An -tx1 | tr -d ' \\n'); echo BC=$BC"
            % (dd, dd))


def pre_state(log, rootfs_size=None):
    # Every field is prefixed: a boot's console noise cannot hide a value, and a
    # missing one is visibly missing instead of silently shifting a column.
    # /data is probed through /proc/mounts and stat -f because this image has no
    # /etc/mtab: BusyBox df and mount read it and then report nothing at all
    # (measured 2026-11-18: "df: /data: can't find mount point" on a box whose
    # /data had been mounted the whole time).
    # P26 hashes exactly the image-sized prefix, the same read acceptance
    # judges by, so preflight's copy can be compared with the local file to
    # decide whether this session writes at all. DEVDIR is provenance, not a
    # gate: artifacts left on /data by a dev-loop session (dev-loop.md) explain
    # a box whose running state is not its image, and the report should say so.
    p26cmd = ("echo P26=$(head -c %d /dev/mmcblk0p26 | sha256sum | cut -c1-64); "
              % rootfs_size) if rootfs_size else ""
    p = ssh("echo K=$(uname -r); "
            "echo P25=$(sha256sum /dev/mmcblk0p25 | cut -c1-64); "
            + p26cmd +
            "echo REL=$(tr -d '\n' < /etc/v5-release 2>/dev/null); "
            + bootctrl_read() + "; "
            "ls /data/v5/dev >/dev/null 2>&1 && echo DEVDIR=present || echo DEVDIR=absent; "
            "awk '$2==\"/data\"{print \"DATA_DEV=\" $1}' /proc/mounts; "
            "stat -f -c 'DATA_FREE=%f %S' /data 2>/dev/null || echo 'DATA_FREE=unknown'",
            log, 60)
    out = parse_pre_state(p.stdout)
    overall, doc = health_snapshot(log)
    out["health"] = overall
    out["health_keys"] = sorted(doc.keys())[:8]
    return out


def recover_state(text):
    """What the console answered, from a marker its own echo cannot fake.

    Pure on purpose: the console echoes the typed command line, so the answer
    has to be a shape the echo cannot produce. The probe's marker carries `$$`:
    the echo prints it literally, the shell expands it to its pid, and only a
    line that actually ran can match. The old probe ended in `echo BOOTED` and
    `recover()` tested `"BOOTED" in p.stdout` - the word was always in the echo,
    so a raw shell read as already-booted and the drill skipped the
    `exec /sbin/init` that would have recovered the box (measured 2026-12-12).
    """
    if re.search(r"V5B_\d+", text):
        return "already-booted"
    if re.search(r"V5R_\d+", text):
        return "raw-shell"
    return "console-deaf"


def recover(log):
    """Hand an init=/bin/sh console back to /sbin/init - but only if it is one.

    Probing first is the point. A failed flash step can leave the box at the
    raw shell (plan gate refused, upload veto), at LK's own prompt, or still
    booted with user space alive (the trap never armed), and "exec /sbin/init"
    is correct only in the first case - on a booted box it would start a
    second init. /run/v5 is user space's scratch directory, created by rcS and
    absent from the image, so it separates a live system from the fallback
    shell (which has the rootfs mounted and no rcS).

    One Ctrl-C goes first. A line the console cut short leaves the shell at a
    `>` continuation, and the probe would be swallowed into it (measured
    2026-12-12: the probe and its marker both landed there and the box read as
    console-deaf); the Ctrl-C aborts the line and brings the prompt back.
    """
    sh([sys.executable, "tools/devkit/serial_cmd.py", "--ctrl-c"], log, 30)
    p = sh([sys.executable, "tools/devkit/serial_cmd.py", "-c", RECOVER_PROBE], log, 60)
    state = recover_state(p.stdout)
    if state == "already-booted":
        return "already-booted"
    if state == "console-deaf":
        return "console-deaf"
    print("  recovering: handing the console shell back to /sbin/init", flush=True)
    sh([sys.executable, "tools/devkit/serial_cmd.py", "-c", "exec /sbin/init"], log, 90)
    t0 = time.time()
    while time.time() - t0 < 90:
        time.sleep(5)
        q = ssh("echo SSH_OK", log, 15)
        if "SSH_OK" in q.stdout:
            print("  recovered: SSH is back after %.0fs" % (time.time() - t0), flush=True)
            return "raw-shell-recovered"
    return "recovery-timeout"


def slot_a_hashes(rootfs_size, log):
    """The slot's own read: whole p25 and the rootfs-sized prefix of p26."""
    p = ssh("sha256sum /dev/mmcblk0p25 | cut -c1-64; "
            "head -c %d /dev/mmcblk0p26 | sha256sum | cut -c1-64" % rootfs_size,
            log, 180)
    vals = [l.strip() for l in p.stdout.splitlines()
            if re.fullmatch(r"[0-9a-f]{64}", l.strip())]
    return {"p25": vals[0] if vals else "?",
            "p26": vals[1] if len(vals) > 1 else "?"}


def prepare_staging(log):
    """Make the two /data directories a drill writes into, or refuse with the
    command that would.

    V5's image lays both out; the V6 prototype has no /data/v5 at all, and the
    drill's first attempt there died inside push (`can't create .../x.part:
    nonexistent directory`) with the directory made by hand under the lock
    (measured 2026-12-12). A drill that needs hand-made preparation is not one
    command, so it makes them itself - after the lock and before the first
    byte - and a box that refuses says what to run. ssh's own exit status is
    the answer: a marker would be in the command's echo, the mistake recover()
    was fixed for.
    """
    p = ssh("mkdir -p %s && test -d %s && test -d %s"
            % (" ".join(STAGING_DIRS), STAGING_DIRS[0], STAGING_DIRS[1]), log, 30)
    if p.returncode != 0:
        raise RuntimeError("cannot create the staging directories on the box; "
                           "create them (mkdir -p %s) and rerun"
                           % " ".join(STAGING_DIRS))


def stage(local, log):
    """push.py owns the staging verification (key-only SSH, digest on both
    ends). It replaced the nc-on-port-80 path when ADR-0029 gave 80 to the
    GUI's redirect; --skip-if-match keeps the property that made that path
    cheap: a file already on /data with the same hash costs one hash, not one
    transfer.

    The user is named explicitly. Every other SSH call the drill makes is root
    (boot_audit.ssh), and the V6 box authorises root only; push.py's `toor`
    default is the V5 legacy and failed there with `Authentication failed`
    (measured 2026-12-12).
    """
    remote = "%s/%s" % (REMOTE_DIR, local.name)
    p = sh([sys.executable, "tools/devkit/push.py", "--local", str(local),
            "--remote", remote, "--user", PUSH_USER, "--yes", "--skip-if-match"],
           log, 900)
    if p.returncode != 0:
        raise RuntimeError("push failed for %s" % local.name)
    return remote, "already staged" in p.stdout


def flash(boot_remote, root_remote, boot_sha, root_sha, rootfs_size, log,
          trap_timeout=600.0, flash_timeout=420.0):
    """lk_flash arms the LK trap; we kick the box, then let it finish.

    --skip-if-match goes to both partitions: an unchanged p25 (the common
    rootfs-only iteration) is pre-read, proved equal and not written - the
    32 MiB dd plus whole-partition hash is the most expensive thing the plan
    does for bytes that are already there."""
    cmd = [sys.executable, "tools/devkit/lk_flash.py", "--yes", "--reboot",
           "--trap-timeout", str(trap_timeout),
           "--part", "p26=" + root_remote, "--sum", "p26=sha256:" + root_sha,
           "--part", "p25=" + boot_remote, "--sum", "p25=sha256:" + boot_sha,
           "--skip-if-match", "p26", "--skip-if-match", "p25",
           "--bootctrl", "a", PORT]
    print("  $ " + " ".join(cmd), flush=True)
    log.write("$ " + " ".join(cmd) + "\n")
    log.flush()
    logpath = pathlib.Path(str(log.name) + ".lk")
    with logpath.open("w", encoding="utf-8", errors="replace") as fh:
        proc = subprocess.Popen([str(c) for c in cmd], cwd=str(ROOT),
                                stdout=fh, stderr=subprocess.STDOUT)
        armed = False
        t0 = time.time()
        while proc.poll() is None and time.time() - t0 < min(trap_timeout, flash_timeout):
            time.sleep(0.5)
            text = logpath.read_text(encoding="utf-8", errors="replace")
            if not armed and "arm the Ctrl-C trap" in text:
                armed = True
                print("  trap armed after %.0fs; asking the device to reboot"
                      % (time.time() - t0), flush=True)
                # A soft reboot is all a flash needs: LK comes up with the trap
                # listening and nobody at the board.
                ssh("sync; reboot", log, 15)
        try:
            rc = proc.wait(timeout=max(30.0, flash_timeout - (time.time() - t0)))
        except subprocess.TimeoutExpired:
            # A stuck upload holds the console and, once LK gives up, leaves the
            # box in init=/bin/sh. Kill the tool, then put the box back on its feet.
            proc.kill()
            proc.wait(timeout=30)
            raise RuntimeError("lk_flash stalled after %.0fs (console held); "
                               "device recovery: %s"
                               % (time.time() - t0, recover(log)))
    body = logpath.read_text(encoding="utf-8", errors="replace")
    log.write(body)
    if not armed:
        # The trap never armed, so nothing was written and the box never went
        # to LK; say what state it is in and stop. This is the one failure where
        # "recover" must not run blind - the box may simply be up.
        state = recover(log)
        raise RuntimeError("the LK trap never armed (see drill.log.lk); device: %s"
                           % state)
    if rc != 0 or "ALL OK" not in body:
        # A refused gate or a vetoed upload leaves the console at the LK raw
        # shell (nothing or only part of the plan executed). Put the box back on
        # its feet and record what slot A holds now - a half-written pair must
        # be visible, not discovered at the next preflight. The next move is a
        # rerun: the staged images are still on /data and a matching partition
        # is skipped, so nothing starts from zero.
        state = recover(log)
        detail = "lk_flash failed (exit %d, ALL OK %s); device: %s" % (
            rc, "seen" if "ALL OK" in body else "missing", state)
        if state in ("already-booted", "raw-shell-recovered"):
            now = slot_a_hashes(rootfs_size, log)
            detail += "; slot A now p25=%s p26=%s" % (now["p25"][:8], now["p26"][:8])
        raise RuntimeError(detail)


def console(cmd, log, timeout=120.0):
    """One command on the serial console: serial_cmd owns the port, this owns none."""
    p = sh([sys.executable, "tools/devkit/serial_cmd.py", "-c", cmd], log, timeout)
    return p.stdout or ""


def wait_boot(log, timeout_s=150.0):
    """SSH is the claim; the console is what explains a claim that never arrives.

    Reading the console first cost 240 s on every green run - serial_boot waits
    out its whole window for a marker that a healthy box may never print on the
    wire (measured 2026-11-18: 271.7 s for a boot that took 40 s). So poll SSH
    first and spend the console only when SSH is still missing: a boot that
    answers for itself needs no narration.
    """
    t0 = time.time()
    bounced = False
    while time.time() - t0 < timeout_s:
        q = ssh("echo SSH_OK", log, 20)
        if "SSH_OK" in q.stdout:
            return "SSH after %.0fs%s" % (time.time() - t0,
                                          " (eth0 bounced)" if bounced else "")
        if not bounced and time.time() - t0 > 45:
            # The box can come back healthy and quiet on the wire: br-lan holds
            # 192.168.9.1, dropbear runs, and the port still reports carrier 0, so
            # ARP goes nowhere. One down/up on the bridge port re-negotiates it
            # (measured 2026-11-18, twice - a flash reboot and a manual reboot).
            # Bounce once, say so, and keep the wait bounded.
            carried = console("cat /sys/class/net/eth0/carrier 2>/dev/null || echo ?", log)
            if re.search(r"(?m)^0\s*$", carried):
                print("  eth0 has no carrier; bouncing the bridge port once", flush=True)
                console("ip link set eth0 down; sleep 2; ip link set eth0 up", log)
                bounced = True
        time.sleep(4)
    # SSH never came: now the console is worth its window, as diagnosis.
    p = sh([sys.executable, "tools/devkit/serial_boot.py", PORT], log, 240.0)
    seen = "boot marker seen: True" in p.stdout
    raise RuntimeError("SSH did not come back after %.0fs (console marker %s%s)"
                       % (time.time() - t0, "seen" if seen else "absent",
                          ", eth0 bounced" if bounced else ""))


def boot_step(log, repin=False, timeout_s=150.0, known_hosts=None):
    """Drop the pin the replaced image wrote, then wait for the box to answer.

    A flash replaces the image that owns the box's dropbear identity: V6 and V5
    present different host keys (measured 2026-12-12 - the flash said `ALL OK`,
    the box came back on 5.0.0-beta.1, and the boot step spent its window on
    `Host key for 192.168.9.1 has changed` while the box was already up).
    sshopts pins trust-on-first-use, so a changed identity stays a refusal; what
    changes here is that this session knows the identity changed, because it
    wrote the image. Dropping the entry immediately before the first SSH makes
    that connection record the new key - the step stocktrip takes by hand before
    its Hop 1.

    `repin` is false when this session wrote nothing (--skip-flash, or a slot
    already holding both images): the pin then still describes the running
    image, and clearing it would trade a real check for a fresh one.
    """
    if repin:
        clear_known_host(HOST, known_hosts if known_hosts is not None
                         else sshopts.KNOWN_HOSTS)
        log.write("host key: dropped the stale pin for %s; the first SSH after "
                  "the reboot records the new image's key\n" % HOST)
        log.flush()
    return wait_boot(log, timeout_s)


def accept(boot_ok, root_ok, log, settle_s=600.0, skip_rows=()):
    """Five checks and, when the plane is the miss, the rows that are not ok.

    The judgement itself is boot_audit.audit at the `health` bar - the same five
    checks the update chain's deploy path asks, at a bar that changes with the
    caller instead of with the tool. The window is generous on purpose: the last
    rows are honestly slow (each owes its dwell - 120 s for uplink.login and
    time.sync - *after* its fact lands, and time.sync's fact waits for the
    bearer). Measured over eleven drills on 2026-11-19: accept 267-448 s, with
    the two one-shot claims committing at +180 s and +240 s after the plane's
    start; one boot lost the uplink verdict and took 420 s for that row alone.
    The bound stayed a convergence above the worst of those; the latency was
    fixed in the plane's sampling (v5_health_sample_gap_ms) and in v5timed's
    pre-sync retry, not by shortening this.

    skip_rows is the venue's exemption (--skip-rows): rows it cannot satisfy
    tonight are passed to the audit, which leaves them out of the verdict and
    prints them in its own line. The drill records the list in the report, so
    a pass with an exemption never reads as a clean one.
    """
    result = boot_audit.audit(root_ok, boot_ok, log, bar="health",
                              deadline_s=settle_s, hold_s=1e9,
                              skip_rows=skip_rows)
    return result["checks"], result["rows"]


def write_state(outdir, state):
    """state.json is the resume anchor: what the session was flashing, and how
    far it got. It records; it never decides - a resumed run re-reads the slot
    and /data, so the device stays the authority."""
    (outdir / "state.json").write_text(json.dumps(state, indent=2) + "\n",
                                       encoding="utf-8")


def newest_resumable(evidence_root):
    """The newest drill session whose state.json still wants work."""
    for d in sorted(evidence_root.glob("*-drill"), reverse=True):
        f = d / "state.json"
        if not f.is_file():
            continue
        try:
            state = json.loads(f.read_text(encoding="utf-8"))
        except (json.JSONDecodeError, OSError):
            continue
        if state.get("result") in ("failed", "plane-pending"):
            return d
    return None


def main():
    global PORT
    ap = argparse.ArgumentParser(description="the whole flash loop as one command")
    ap.add_argument("--rootfs", help="the p26 image to flash (default: the current release)")
    ap.add_argument("--boot", help="the p25 image to flash (default: the newest signed one)")
    ap.add_argument("--dry-run", action="store_true", help="print the plan and touch nothing")
    ap.add_argument("--keep-lock", action="store_true")
    ap.add_argument("--skip-flash", action="store_true",
                    help="do not stage or flash: prove the tail (boot, accept, report) "
                         "against whatever the box is running now")
    ap.add_argument("--force-flash", action="store_true",
                    help="write both partitions even when the slot already holds them "
                         "(suspected bit rot, a damaged partition)")
    ap.add_argument("--resume", nargs="?", const="auto", default=None, metavar="DIR",
                    help="continue the newest failed session (or DIR): refuses to run "
                         "toward images other than the ones it recorded. A plain "
                         "rerun of the same command resumes too - the steps "
                         "re-verify; this adds the guard and the paper trail")
    ap.add_argument("--port", default=PORT,
                    help="serial console (default LG_SERIAL or COM6; Linux: /dev/ttyUSB0)")
    ap.add_argument("--purpose", default="drill")
    ap.add_argument("--trap-timeout", type=float, default=600.0)
    ap.add_argument("--settle", type=float, default=600.0,
                    help="how long acceptance waits for the health plane to publish "
                         "a verdict (time.sync and uplink.login are the slow rows; "
                         "a measured slow boot took ~7 min)")
    ap.add_argument("--skip-rows", default="",
                    help="comma-separated health rows this venue cannot satisfy tonight "
                         "(e.g. uplink.login,uplink.wire); they are left out of the "
                         "verdict and recorded in the report as an exemption")
    ap.add_argument("--flash-timeout", type=float, default=420.0,
                    help="bound on the whole flash step; a stalled LK upload holds the console")
    args = ap.parse_args()
    PORT = args.port
    skip_rows = [row.strip() for row in args.skip_rows.split(",") if row.strip()]

    version = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
    rootfs = pathlib.Path(args.rootfs) if args.rootfs else \
        ROOT / "out/release" / ("rootfs-%s.squashfs" % version)
    # What was flashed, not what is being released: an intermediate image has its
    # own name (alpha.31.dev.1) and the box is expected to report exactly that.
    version = image_version(rootfs)
    if args.boot:
        boot = pathlib.Path(args.boot)
    else:
        boots = sorted((ROOT / "_local/build").glob("p1-g*/boot-g*.img"),
                       key=lambda p: p.stat().st_mtime)
        boot = boots[-1] if boots else ROOT / "_local/build/p1/boot-v5-signed.img"
    if not args.dry_run:
        for p in (rootfs, boot):
            if not p.is_file():
                print("missing image: %s" % p, file=sys.stderr)
                return 2

    stamp = datetime.datetime.now().strftime("%Y-%m-%d-%H%M")
    outdir = ROOT / "_local" / "evidence" / ("%s-drill" % stamp)
    plan = [
        ("preflight", "device lock, SSH, what slot A holds now (both partition hashes)"),
        ("decision", "flash or skip, from the slot's own hashes vs the local images"),
        ("stage", "make %s, then push.py %s + %s to %s (a file already there is not "
         "sent again)" % (" and ".join(STAGING_DIRS), rootfs.name, boot.name, REMOTE_DIR)),
        ("flash", "lk_flash: p26, p25, bootctrl a, reboot (behind its own gates; a "
         "partition that already matches is skipped after its pre-read)"),
        ("boot", "drop the replaced image's host-key pin, then SSH first, the "
         "console only if SSH never arrives"),
        ("accept", "health overall, release identity, p25/p26 hashes vs the local files"
         + ("; exempted rows: %s" % ", ".join(skip_rows) if skip_rows else "")),
        ("report", str(outdir / "report.md")),
    ]
    if args.dry_run:
        print("drill (dry run) - %s" % version)
        print("  rootfs  %s (%s)" % (rootfs, rootfs.stat().st_size if rootfs.is_file() else "missing"))
        print("  boot    %s (%s)" % (boot, boot.stat().st_size if boot.is_file() else "missing"))
        for i, (name, detail) in enumerate(plan, 1):
            print("  %d. %-9s %s" % (i, name, detail))
        print("nothing was touched.")
        return 0

    local = {"p25": sha256_file(boot), "p26": sha256_file(rootfs)}
    state = {
        "version": version,
        "stamp": stamp,
        "images": {
            "rootfs": {"path": str(rootfs), "sha256": local["p26"],
                       "size": rootfs.stat().st_size},
            "boot": {"path": str(boot), "sha256": local["p25"],
                     "size": boot.stat().st_size},
        },
        "steps": {},
        "result": None,
    }
    if skip_rows:
        state["skipped_rows"] = skip_rows

    resume_dir = None
    resume_note = ""
    if args.resume is not None:
        rd = pathlib.Path(args.resume) if args.resume != "auto" else \
            newest_resumable(ROOT / "_local" / "evidence")
        if rd is not None and not rd.is_absolute():
            rd = ROOT / rd
        if rd is None or not (rd / "state.json").is_file():
            print("no resumable session found (a drill dir whose state.json "
                  "still says failed or plane-pending)", file=sys.stderr)
            return 2
        prior = json.loads((rd / "state.json").read_text(encoding="utf-8"))
        for key, img in (("rootfs", rootfs), ("boot", boot)):
            rec = prior.get("images", {}).get(key, {})
            if rec.get("sha256") != state["images"][key]["sha256"] \
                    or rec.get("size") != img.stat().st_size:
                print("refusing to resume %s toward different images: it was "
                      "flashing %s (%s B), this run names %s (%d B)"
                      % (rd.name, rec.get("path", "?"), rec.get("size", "?"),
                         img, img.stat().st_size), file=sys.stderr)
                return 2
        resume_dir = rd
        resume_note = "Continued from `%s` (prior result: %s)." % (
            rd.name, prior.get("result", "?"))
        print("resuming %s (prior result: %s)" % (rd.name, prior.get("result")),
              flush=True)

    outdir.mkdir(parents=True, exist_ok=True)
    logpath = outdir / "drill.log"
    steps = []
    failure = None
    verdict = None
    decision = None
    plane_rows = []
    started = time.time()

    def mark(name, verdict_, secs, detail):
        steps.append((name, verdict_, secs, detail))
        state["steps"][name] = {"status": verdict_, "seconds": round(secs, 1),
                                "detail": str(detail)}
        write_state(outdir, state)

    with logpath.open("w", encoding="utf-8", errors="replace") as log:
        log.write("# drill %s at %s\n" % (version, stamp))
        current = "preflight"
        heartbeat = None
        try:
            t0 = time.time()
            p = sh([sys.executable, "tools/devkit/device_lock.py", "acquire",
                    "--owner", "drill", "--purpose", args.purpose], log, 60)
            if p.returncode != 0:
                raise RuntimeError("the device lock is held by someone else")
            # A drill outlives the lock's 900 s staleness window (measured 981 s
            # end to end), so the lock is touched while the run continues -
            # without this, a second session may take the lock over mid-flash
            # believing the holder is dead (2026-11-21 audit).
            heartbeat = device_lock.Heartbeat("drill").__enter__()
            before = pre_state(log, rootfs.stat().st_size)
            mark("preflight", "ok", time.time() - t0, json.dumps(before))

            action, why = plan_decision(before, local, args.force_flash)
            decision = "%s (%s)" % (action, why)
            state["decision"] = decision
            write_state(outdir, state)
            print("  decision: %s" % decision, flush=True)

            current = "stage"
            flashed = False
            if args.skip_flash:
                mark("stage", "skipped", 0.0, "--skip-flash")
                mark("flash", "skipped", 0.0, "--skip-flash")
            elif action == "skip":
                mark("stage", "skipped", 0.0, decision)
                mark("flash", "skipped", 0.0, decision)
            else:
                t0 = time.time()
                prepare_staging(log)
                remotes = {}
                carried = []
                for img in (rootfs, boot):
                    remotes[img.name], was_there = stage(img, log)
                    if was_there:
                        carried.append(img.name)
                note = " + ".join(remotes[i.name] for i in (rootfs, boot))
                if carried:
                    note += " (already staged: %s)" % ", ".join(carried)
                mark("stage", "ok", time.time() - t0, note)

                current = "flash"
                t0 = time.time()
                flash(remotes[boot.name], remotes[rootfs.name], local["p25"],
                      local["p26"], rootfs.stat().st_size, log,
                      args.trap_timeout, args.flash_timeout)
                flashed = True
                mark("flash", "ok", time.time() - t0,
                     "p26 + p25 + bootctrl a (per-partition skip-if-match)")

            current = "boot"
            t0 = time.time()
            how = boot_step(log, repin=flashed)
            mark("boot", "ok", time.time() - t0, how)

            current = "accept"
            t0 = time.time()
            checks, plane_rows = accept(boot, rootfs, log, args.settle, skip_rows)
            verdict = judge_accept(checks)
            detail = "; ".join("%s %s" % (c[0], "==" if c[1] == c[2] else "!=")
                               for c in checks)
            mark("accept", "ok" if verdict == "ok" else verdict,
                 time.time() - t0, detail)
            if verdict == "failed":
                raise RuntimeError("acceptance failed (identity): "
                                   + ", ".join(c[0] for c in checks if c[1] != c[2]))
            after = pre_state(log)
            log.write("## after\n\n" + json.dumps(after, indent=2) + "\n")
            state["result"] = verdict
            write_state(outdir, state)
            mark("report", "ok", 0.0, "written")
        except Exception as exc:  # noqa: BLE001 - the report must survive any failure
            failure = str(exc)
            mark(current, "FAIL", 0.0, failure)
            state["result"] = "failed"
            write_state(outdir, state)
        finally:
            if heartbeat is not None:
                heartbeat.__exit__(None, None, None)
            if not args.keep_lock:
                sh([sys.executable, "tools/devkit/device_lock.py", "release",
                    "--owner", "drill"], log, 60)

    total = time.time() - started
    lines = ["# Drill %s - %s" % (version, stamp), ""]
    if resume_note:
        lines += [resume_note, ""]
    lines += ["Images: `%s` (%d B) and `%s` (%d B)."
              % (rootfs.name, rootfs.stat().st_size, boot.name, boot.stat().st_size),
              ""]
    if decision:
        lines += ["Decision: %s." % decision, ""]
    if skip_rows:
        lines += ["Exempted rows: %s - the venue could not satisfy them tonight, so "
                  "this pass is not a clean one." % ", ".join(skip_rows), ""]
    lines += ["", "| step | verdict | seconds | detail |", "|---|---|---|---|"]
    for name, verdict_, secs, detail in steps:
        lines.append("| %s | %s | %.1f | %s |"
                     % (name, verdict_, secs, str(detail).replace("|", "\\|")))
    lines += ["", "Total **%.0f s** (%.1f min)." % (total, total / 60.0), ""]
    if plane_rows:
        lines += ["Plane rows not ok:", ""]
        lines += ["- %s" % r for r in plane_rows]
        lines += ["", "The flash identity held (version, dirty, both hashes); this "
                       "is a tail to re-judge - rerun the same command, or "
                       "--resume - not a flash to redo.", ""]
    if failure:
        lines += ["**Failed:** %s" % failure, ""]
    lines += ["Raw log: `drill.log`; the LK plan's own output: `drill.log.lk`.", ""]
    (outdir / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines[-8:]))
    if failure:
        return 1
    if verdict == "plane-pending":
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())