"""Host-only checks for the device-side 5G bring-up script.

The script is **run**, not read. A test builds a venue under `mkdtemp` and
executes the script's own text in it: the five absolute roots a host must not
have (`/data`, `/run`, `/sys/class/net`, the CCCI boot node and `/dev/block`)
are re-rooted into the temporary tree - and nothing else is touched, which
`test_the_venue_runs_the_scripts_own_text` checks byte for byte - while shell
functions answer the host tools the script reaches for (`ip`, `ping`, `pidof`,
`mount`, `date`, `sleep`, ...), recording every argv into one event file. A
test then judges what the script did: the exit code, the log it wrote, the
commands it issued and the files it left behind.

A whole run costs about eighty milliseconds, so the properties that live in one
section of the script are run against that section alone, sliced out by anchor
and handed to the same venue: the APN ladder and the dial, the bearer
resolution, the log budget, the file service's argument list, the cell guard's
counter, and the uplink window. Each slice is the artifact's own lines; only
the roots are re-pointed.

The exit codes are the script's contract: 0 up, 1 no APN (the auto dial was
refused and nothing named one), 2 the modem never reached md1:4, 3 the dial
failed, 4 the modem answered without a bearer netdev, 5 the window proved no
gateway.
"""
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "src/lg6151m-modem/lg6151m-modem-up.sh"
SH = shutil.which("sh")

# The device has these; the host must not be asked to. Each pair is re-rooted
# into the venue before the script is run - the longest first, so `/sys/kernel
# /ccci/boot` is not partially eaten by nothing else in the list.
VENUE_ROOTS = (
    ("/sys/kernel/ccci/boot", "sys/kernel/ccci/boot"),
    ("/sys/class/net", "sys/class/net"),
    ("/dev/block", "dev/block"),
    ("/data/", "data/"),
    ("/run/", "run/"),
)

# The plan one 0x0201 answer carries: a /30 bearer (the shape that made the
# gateway rule necessary), a name the modem creates, and the APN it chose for
# itself. Synthetic values; no device address is copied here.
HAPPY_PLAN = (
    "dial.ifname=ccmni0\n"
    "dial.v4_addr=10.9.8.2\n"
    "dial.v4_prefix=30\n"
    "dial.v4_gw=10.9.8.3\n"
    "dial.v4_alt=10.9.8.1\n"
    "dial.mtu=1500\n"
    "dial.v4_dns1=10.9.8.4\n"
    "dial.apn=synthetic.op\n"
)

PRELUDE = r'''
# --- the venue's host tools ------------------------------------------------
# Every stub answers the call shape the script uses and records the argv it
# was handed, so a test judges what was asked for.
rec() { printf '%s\n' "$*" >> "$V5T_EV"; }

# The clock is a file: `date` reads it, `sleep` advances it, so no test waits
# a real second and the script's own window arithmetic still adds up.
date() { cat "$V5T_CLOCK"; }
sleep() {
    c=$(cat "$V5T_CLOCK")
    printf '%s\n' "$((c + ${1:-0}))" > "$V5T_CLOCK"
    # A device daemon outlives the line that started it; the venue's daemons
    # are one-shot recorders, so the next settle point collects them and the
    # event file is complete before the script reads the process table.
    #
    # The log guard is the one loop that never returns, and nothing on the box
    # waits for it either: the venue stops it here (the script has just
    # published its pid) instead of hanging an `wait` on it forever.
    g=$(cat "$V5T_GUARD_PID" 2>/dev/null)
    if [ -n "$g" ]; then
        command kill -9 "$g" 2>/dev/null
        command rm -f "$V5T_GUARD_PID" 2>/dev/null
    fi
    wait
    return 0
}

# tee is what say() pipes into: builtins only, so a log line costs no exec.
tee() {
    f=
    for a in "$@"; do f=$a; done
    while IFS= read -r l; do
        printf '%s\n' "$l"
        printf '%s\n' "$l" >> "$f"
    done
}

# The process table: a daemon stub registers here when it is started, and a
# test seeds the file to model "already running". A daemon that dies without
# registering is the E13 case the liveness fallback exists for.
pidof() {
    rec "pidof $1"
    while IFS= read -r n; do
        if [ "$n" = "$1" ]; then printf '%s\n' "$$"; return 0; fi
    done < "$V5T_RUNNING" 2>/dev/null
    return 1
}
# The guard's pid is the one process a boot chain asks about; the venue has no
# such process, so the answer is "gone" and a boot starts its own guard.
kill() { rec "kill $*"; return 1; }

ip() { rec "ip $*"; return 0; }
# The window proves the bearer on the box; in the venue the first probe
# answers, which is the path a healthy boot takes.
ping() { rec "ping $*"; return 0; }

mount() {
    a=
    for x in "$@"; do a="$a[$x]"; done
    rec "mount$a"
    return 0
}
mountpoint() { rec "mountpoint $*"; case "$*" in *" /mnt") return 0 ;; esac; return 1; }
# p39 is released as soon as the operator data is bound from it; the venue
# has nothing to release and must not try the host's mounts.
umount() { rec "umount $*"; return 0; }
# mkdir outside the venue is recorded and not done: the proving venue runs as
# root, and /dev/block or /mnt/vendor must not appear on the host.
mkdir() {
    case "$*" in
        *"$V5T_ROOT"*) command mkdir "$@" ;;
        *) rec "mkdir $*" ;;
    esac
}
# grep answers the mount counts the device's /proc/mounts would: the four
# NVRAM views plus the modem configuration databases this boot mounted
# (V5T_MCF_MOUNTED, two unless a test takes one away); everything else (the
# CGDCONT capture's `grep -v '^$'`) is the real thing.
grep() {
    case "$*" in
        *"/mnt/vendor/mdota"*"/proc/mounts"*) printf '%s\n' "${V5T_MCF_MOUNTED:-2}"; return 0 ;;
        *"/proc/mounts"*) printf '%s\n' "$((4 + ${V5T_MCF_MOUNTED:-2}))"; return 0 ;;
    esac
    command grep "$@"
}
# The real guard is an endless loop the script defines after this prelude; the
# settle point above is what stops it in a venue.
'''

MODEMD_STUB = r'''#!/bin/sh
# lg6151m-modemd, in the only form a host can have: record the argv, answer the one
# question asked. The dial fails while the counter is under V5T_DIAL_FAILS.
a=
for x in "$@"; do a="$a[$x]"; done
printf '%s\n' "modemd $a" >> "$V5T_EV"
case " $* " in
    *" --query at "*)
        case " $* " in
            *AT+CGDCONT*) printf '%s\n' "$V5T_CGDCONT" | sed -n 's/^/at.rsp=/p' ;;
            *AT+CSQ*) printf 'at.rsp=+CSQ: 20,99\n' ;;
            *) printf 'at.rsp=OK\n' ;;
        esac
        ;;
    *" --dial "*)
        n=$(cat "$V5T_DIALS" 2>/dev/null || echo 0)
        n=$((n + 1))
        printf '%s\n' "$n" > "$V5T_DIALS"
        if [ "$n" -le "$V5T_DIAL_FAILS" ]; then
            printf 'dial.error=refused\n'
            exit 3
        fi
        printf '%s\n' "$V5T_PLAN"
        ;;
esac
exit 0
'''

DAEMON_STUB = r'''#!/bin/sh
# One device daemon. It records the argv the boot path started it with and
# registers in the venue's process table - unless the fixture is the E13 one,
# where the binary starts and dies without ever announcing itself.
a=
for x in "$@"; do a="$a[$x]"; done
printf '%s\n' "started @@NAME@@$a" >> "$V5T_EV"
printf '%s\n' "@@NAME@@" >> "$V5T_RUNNING"
exit 0
'''

CRASHED_STUB = r'''#!/bin/sh
# Started, recorded, dead: it never registers, which is what a role that
# cannot keep its daemon alive looks like to the boot path.
a=
for x in "$@"; do a="$a[$x]"; done
printf '%s\n' "started @@NAME@@$a" >> "$V5T_EV"
exit 0
'''

NVRAM_STUB = r'''#!/bin/sh
a=
for x in "$@"; do a="$a[$x]"; done
printf '%s\n' "nvram$a" >> "$V5T_EV"
exit "$V5T_NVRAM_RC"
'''

MDBOOT_STUB = r'''#!/bin/sh
a=
for x in "$@"; do a="$a[$x]"; done
printf '%s\n' "mdboot$a" >> "$V5T_EV"
printf 'lg6151m-mdboot\n' >> "$V5T_RUNNING"
exit 0
'''


def tokens(line):
    """The bracketed argv one stub recorded, as a list."""
    return re.findall(r"\[([^\]]*)\]", line)


def re_root(text, absolute, replacement):
    """Point one absolute device root at the venue, at a path boundary.

    The boundary matters twice: `/data/v5/run` is a directory of the data
    partition and must not be read as the `/run` tmpfs, and a replacement must
    never be re-matched by the next one.
    """
    return re.sub(r"(?<![\w./])" + re.escape(absolute),
                  lambda _m: replacement, text)


def between(text, start, end):
    """The script's own text from `start` to the end of the line holding `end`.

    Used by the tests that run one section on its own: the slice is the
    artifact's own lines, never a re-typed copy of them.
    """
    first = text.index(start)
    last = text.index(end, first) + len(end)
    return text[first:text.index("\n", last)]


class Venue:
    """A device root, the tools it calls, and a copy of the script to run."""

    def __init__(self, tmp):
        self.root = tmp
        self.data = tmp / "data/v5"
        self.run_dir = tmp / "run/v5"
        self.sysfs = tmp / "sys"
        self.bin = tmp / "bin"
        self.modem = tmp / "vendor"
        self.ev = tmp / "events"
        self.clock = tmp / "clock"
        self.running_path = tmp / "running"
        self.dials_path = tmp / "dials"
        for d in (self.data / "etc", self.data / "logs", self.data / "run",
                  self.run_dir, self.sysfs / "class/net",
                  self.sysfs / "kernel/ccci", self.bin, self.modem,
                  tmp / "dev/block"):
            d.mkdir(parents=True)
        self.ev.write_text("", encoding="utf-8")
        self.clock.write_text("1000", encoding="utf-8")
        self.running_path.write_text("", encoding="utf-8")
        self.md1("4")
        self.tool(self.bin / "lg6151m-modemd", MODEMD_STUB)
        self.tool(self.bin / "lg6151m-modem-nvram", NVRAM_STUB)
        self.tool(self.bin / "lg6151m-mdboot", MDBOOT_STUB)
        self.daemon("lg6151m-rpcd", self.bin / "lg6151m-rpcd")
        self.daemon("lg6151m-mdfs", self.bin / "lg6151m-mdfs")
        for name in ("ccci_rpcd_com", "ccci_fsd", "ccci_mdinit", "nvram_daemon"):
            self.daemon(name, self.modem / name)
        # The copy of the script and its harness are written on first use: a
        # slice venue needs the roots and the tools, not a whole second script,
        # and the module's budget is a wall-clock one.
        self.copy = tmp / "lg6151m-modem-up.sh"
        self.harness = tmp / "harness.sh"

    def write_copy(self):
        """The script's own text, with the five device roots pointed at the
        venue. Nothing else is rewritten: `test_the_venue_runs_the_scripts_own
        _text` proves it byte for byte."""
        self.copy.write_text(self.rooted(SCRIPT.read_text(encoding="utf-8")),
                             encoding="utf-8")
        self.harness.write_text("#!/bin/sh\n" + PRELUDE + '\n. "' +
                                self.copy.as_posix() + '"\n', encoding="utf-8")
        return self.copy

    # -- fixtures ----------------------------------------------------------
    def rooted(self, text):
        """A slice of the script with the device roots pointed at the venue."""
        for absolute, relative in VENUE_ROOTS:
            text = re_root(text, absolute, self.venue_path(absolute, relative))
        return text

    def venue_path(self, absolute, relative):
        """The venue path one device root becomes, trailing slash and all.

        `/data/` has to keep its slash: without it `/data/v5/logs` would
        become `<venue>/datav5/logs`, and the run would be judged on a path
        the script never writes.
        """
        path = (self.root / relative).as_posix()
        return path + "/" if absolute.endswith("/") else path

    def tool(self, path, body, mode=0o755):
        path.write_text(body, encoding="utf-8")
        path.chmod(mode)
        return path

    def daemon(self, name, path, crashed=False):
        """One daemon binary. `crashed` is the role that dies unregistered.

        The argv comes from the script's own call, so the venue never has to
        model what the boot path passes: it records what it was handed.
        """
        body = (CRASHED_STUB if crashed else DAEMON_STUB).replace("@@NAME@@", name)
        return self.tool(path, body)

    def conf(self, text):
        """The device's modem.conf, at the path the script defaults to."""
        (self.data / "etc/modem.conf").write_text(text, encoding="utf-8")

    def md1(self, state):
        """The CCCI boot node: md1:<state> plus the other modems, as the
        driver prints it. The script's own awk pipeline parses this."""
        (self.sysfs / "kernel/ccci/boot").write_text(
            "md1:%s | md2:n/a | md3:n/a | md4:n/a | md5:n/a\n" % state,
            encoding="utf-8")

    def netdev(self, name):
        (self.sysfs / "class/net" / name).mkdir(parents=True, exist_ok=True)

    def map_file(self, text):
        (self.run_dir / "wan.map").write_text(text, encoding="utf-8")

    # -- running it --------------------------------------------------------
    def environ(self, env=None, plan=HAPPY_PLAN, dial_fails=0, cgdcnt="",
                wait=120, block=True, guard=False):
        """The device's environment and the venue's, with the knobs this test
        varies; V5_* from the caller's shell is dropped so a workstation's
        setting cannot decide a verdict."""
        full = {k: v for k, v in os.environ.items() if not k.startswith("V5")}
        full.update({
            "V5T_EV": self.ev.as_posix(),
            "V5T_CLOCK": self.clock.as_posix(),
            "V5T_RUNNING": self.running_path.as_posix(),
            "V5T_DIALS": self.dials_path.as_posix(),
            "V5T_ROOT": self.root.as_posix(),
            "V5T_GUARD_PID": (self.run_dir / "modem.logguard.pid").as_posix(),
            "V5T_PLAN": plan,
            "V5T_DIAL_FAILS": str(dial_fails),
            "V5T_CGDCONT": cgdcnt,
            "V5T_NVRAM_RC": "0",
            "LG_MODEM_DIR": self.modem.as_posix(),
            "LG_MODEMD": (self.bin / "lg6151m-modemd").as_posix(),
            "LG_MDBOOT": (self.bin / "lg6151m-mdboot").as_posix(),
            "LG_NVRAM_SHIM": (self.bin / "lg6151m-modem-nvram").as_posix(),
            "LG_IMAGE_BIN": self.bin.as_posix(),
            "LG_MODEM_WAIT": str(wait),
            "LG_MODEM_BLOCK": "1" if block else "0",
            "LG_LOG_GUARD": "1" if guard else "0",
        })
        if not block:
            del full["LG_MODEM_BLOCK"]
        full.update(env or {})
        return full

    def run(self, **knobs):
        self.write_copy()
        return subprocess.run([SH, self.harness.as_posix()],
                              env=self.environ(**knobs), capture_output=True,
                              text=True, timeout=120, cwd=str(self.root))

    def sh(self, program, **knobs):
        """One slice of the script, under the same environment and tools.

        The prelude goes in front so a slice sees the same `ip`, `ping`,
        `mkdir` and `sleep` the full run does, and records them the same way.
        """
        return subprocess.run([SH, "-c", PRELUDE + "\n" + program],
                              env=self.environ(**knobs), capture_output=True,
                              text=True, timeout=120, cwd=str(self.root))

    # -- what it left ------------------------------------------------------
    def events(self):
        return [l for l in self.ev.read_text(encoding="utf-8").splitlines() if l]

    def started(self):
        return [e for e in self.events() if e.startswith("started ")]

    def calls(self, tool):
        """The events one tool wrote: `tool ...` or `tool[...]`."""
        return [e for e in self.events()
                if e == tool or e.startswith(tool + " ") or e.startswith(tool + "[")]

    def modemd(self):
        return self.calls("modemd")

    def dials(self):
        return [e for e in self.modemd() if "[--dial]" in e]

    def log(self):
        path = self.data / "logs/modem-up.log"
        return path.read_text(encoding="utf-8").splitlines() if path.is_file() else []

    def says(self):
        """The log's lines without the clock word say() prefixes."""
        return [l.split(" ", 1)[1] for l in self.log() if " " in l]

    def said(self, needle):
        return any(needle in line for line in self.says())

    def counter(self):
        path = self.data / "run/cell-attempts"
        return path.read_text(encoding="utf-8").strip() if path.is_file() else None

    def map_text(self):
        path = self.run_dir / "wan.map"
        return path.read_text(encoding="utf-8").strip() if path.is_file() else None

    def keep_marker(self):
        return (self.run_dir / "modem.keep").is_file()


class VenueTest(unittest.TestCase):
    """One temporary directory per test, removed after it (R7)."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="modem-up-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def venue(self):
        """A fresh venue: a test with several visits gets a directory each."""
        return Venue(Path(tempfile.mkdtemp(prefix="visit-", dir=str(self.tmp))))


class ModemUpScriptTest(VenueTest):
    """What the boot path does, judged on full runs of the script.

    The happy visit is one run shared by the tests below: it is deterministic,
    each test judges a different effect of it, and a full run costs enough that
    repeating it per property would spend the module's budget (R9). The
    scenarios that need different state get a visit of their own.
    """

    HAPPY = None

    @classmethod
    def setUpClass(cls):
        tmp = Path(tempfile.mkdtemp(prefix="modem-happy-"))
        cls.happy_root = tmp
        venue = Venue(Path(tempfile.mkdtemp(prefix="visit-", dir=str(tmp))))
        venue.conf("apn=synthetic.op\n")
        venue.netdev("ccmni0")
        cls.HAPPY = (venue, venue.run(guard=True))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.happy_root, True)

    def happy(self):
        return self.HAPPY

    def test_shell_syntax(self):
        result = subprocess.run(["sh", "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_venue_runs_the_scripts_own_text(self):
        """The re-rooting is the venue, not a rewrite of the thing judged.

        Substituting the venue prefix back has to reproduce the script byte for
        byte: if a test ever edits a line to make it pass, this fails.
        """
        v = self.venue()
        v.write_copy()
        copy = v.copy.read_text(encoding="utf-8")
        original = SCRIPT.read_text(encoding="utf-8")
        for absolute, relative in VENUE_ROOTS:
            copy = re_root(copy, v.venue_path(absolute, relative), absolute)
        self.assertEqual(copy, original)

    def test_git_carries_no_apn_literal(self):
        # AGENTS invariant 4: a private term lives on the device or in the
        # environment, never in git. The APN is read from modem.conf.
        self.assertNotRegex(SCRIPT.read_text(encoding="utf-8"), r"apn=\w")

    def test_the_dial_uses_the_vendor_accepted_apn_type(self):
        """The 0x0201 field value the modem forwards on, decoded from the
        message builder rather than matched as spelling.

        The 2026-11-23 vendor capture carries APN type 1 (default bearer);
        0x10 is an IA/initial-attach type - the modem answers result 0 and the
        context does not forward.
        """
        source = (REPO / "src/lg6151m-modemd/lg6151m-modemd.c").read_text(encoding="utf-8")
        values = [int(raw.rstrip("uU"), 0) for raw in
                  re.findall(r"\.apn_type\s*=\s*([^;]+);", source)]
        self.assertTrue(values, "the dial message builder sets no apn_type")
        self.assertTrue(all(field == 1 for field in values),
                        "apn_type must be the accepted default-bearer value 1: %r" % values)

    def test_the_boot_path_mounts_the_nvram_views_and_the_modem_databases_read_only(self):
        """p39 stays read-only (ADR-0003, AGENTS invariant 1).

        Stated positively: the boot path mounts its four vendor NVRAM views
        read-write from /dev/block, then the modem's two configuration
        databases (the vendor fstab's mcf1 and mcf2) read-only and no other
        partition, and the device nodes it links are exactly the vendor set.
        The databases are where MD1 looks for its operator customisation at
        every start; a V5 image that mounted only the four left the modem
        running on built-in defaults (2026-11-29). The one other mount is
        p39, squashfs and read-only, taken for the operator data and released
        at once (ADR-0049) - never a writable filesystem.
        """
        v, _ = self.happy()
        mounts = [e for e in v.calls("mount") if "[ext4]" in e]
        b = lambda name: (v.root / "dev/block" / name).as_posix()
        self.assertEqual(
            [tokens(m)[-2:] for m in mounts],
            [[b("nvcfg"), "/mnt/vendor/nvcfg"],
             [b("nvdata"), "/mnt/vendor/nvdata"],
             [b("protect1"), "/mnt/vendor/protect_f"],
             [b("protect2"), "/mnt/vendor/protect_s"],
             [b("mcf1_a"), "/mnt/vendor/mdota"],
             [b("mcf2_a"), "/mnt/vendor/mdota2"]])
        for m in mounts:
            options = tokens(m)[tokens(m).index("-o") + 1]
            if "mdota" in m:
                self.assertEqual(options, "ro,noload", m)
            else:
                self.assertEqual(options, "rw", m)
        # No partition outside the six is mounted as ext4: not a vendor rootfs
        # read-write, not p25/p26/p27.
        devices = {tokens(m)[-2] for m in mounts}
        self.assertFalse(any(d.endswith(("p39", "p27", "p26", "p25")) for d in devices), devices)
        # The operator data (ADR-0049) is not a boot gate: with nowhere to
        # bind it - the venue has no /vendor/etc/md - p39 is not touched at
        # all, the lack is said, and the boot is the happy one.
        self.assertFalse([m for m in v.calls("mount") if "p39" in m], v.calls("mount"))
        self.assertEqual(v.calls("umount"), [], v.events())
        self.assertTrue(v.said("operator data (R:) absent"), v.says())
        linked = sorted(p.name for p in (v.root / "dev/block").iterdir())
        self.assertEqual(linked, ["mcf1_a", "mcf2_a", "md1dsp", "md1dsp_a",
                                  "md1img", "md1img_a", "nvcfg", "nvdata",
                                  "nvram", "para", "proinfo", "protect1",
                                  "protect2", "qraw"])
        self.assertTrue(v.said("views=6 mcf=2"), v.says())

    def test_the_operator_data_is_bound_from_the_vendor_rootfs_and_nothing_else(self):
        """R: is the vendor rootfs's vendor/etc/md (ADR-0049).

        The modem reads its per-PLMN APN table there at SIM ready; no V5
        image served it before 2026-11-30. The boot path takes p39 read-only,
        binds that one directory onto the image's empty mount point and
        releases p39 again - one bind, of that directory alone, and the boot
        is the happy one either way.
        """
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.netdev("ccmni0")
        p39 = v.root / "p39"
        md = v.root / "vendor-etc-md"
        (p39 / "vendor/etc/md").mkdir(parents=True)
        md.mkdir()
        result = v.run(env={"LG_P39_MNT": p39.as_posix(), "LG_MD_DIR": md.as_posix()})
        self.assertEqual(result.returncode, self.happy()[1].returncode, result.stderr)
        self.assertTrue(v.said("operator data (R:) served"), v.says())
        mounts = v.calls("mount")
        take = [i for i, m in enumerate(mounts) if "/dev/mmcblk0p39" in m]
        self.assertEqual(len(take), 1, mounts)
        self.assertEqual(tokens(mounts[take[0]])[-4:],
                         ["-o", "ro", "/dev/mmcblk0p39", p39.as_posix()], mounts)
        bind = "mount[-n][-o][bind][%s/vendor/etc/md][%s]" % (p39.as_posix(), md.as_posix())
        self.assertEqual(mounts[take[0] + 1], bind, mounts)
        self.assertEqual(v.calls("umount"), ["umount %s" % p39.as_posix()], v.events())
        self.assertTrue(v.dials(), "the dial still ran")

    def test_a_vendor_rootfs_without_the_tree_is_released_and_the_boot_goes_on(self):
        """A p39 that holds no vendor/etc/md is the modem without its operator
        data - said, released, and not a boot killer: the bearer still comes
        up and the exit is the happy one."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.netdev("ccmni0")
        p39 = v.root / "p39"
        md = v.root / "vendor-etc-md"
        p39.mkdir()
        md.mkdir()
        result = v.run(env={"LG_P39_MNT": p39.as_posix(), "LG_MD_DIR": md.as_posix()})
        self.assertEqual(result.returncode, self.happy()[1].returncode, result.stderr)
        self.assertTrue(v.said("operator data (R:) absent"), v.says())
        self.assertFalse([m for m in v.calls("mount") if "[bind]" in m], v.calls("mount"))
        self.assertEqual(v.calls("umount"), ["umount %s" % p39.as_posix()], v.events())
        self.assertTrue(v.dials(), "the dial still ran")

    def test_operator_data_prefers_decoupled_squashfs_over_p39(self):
        """ADR-0050: when /data/v5/firmware/vendor-md.sq exists, mount it
        read-only via loop onto /vendor/etc/md and never touch p39."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.netdev("ccmni0")
        sq = v.root / "vendor-md.sq"
        sq.write_bytes(b"hsqs" + b"\x00" * 64)
        md = v.root / "vendor-etc-md"
        md.mkdir()
        result = v.run(env={"LG_MD_SQ": sq.as_posix(), "LG_MD_DIR": md.as_posix()})
        self.assertEqual(result.returncode, self.happy()[1].returncode, result.stderr)
        self.assertTrue(v.said("operator data (R:) served"), v.says())
        mounts = v.calls("mount")
        self.assertFalse([m for m in mounts if "p39" in m], mounts)
        self.assertTrue(
            any(md.as_posix() in m and (sq.as_posix() in m or "/dev/loop" in m) for m in mounts),
            mounts,
        )

    def test_operator_data_prefers_builtin_tree_without_touching_p39(self):
        """Built-in open-source /vendor/etc/md serves R: directly with no loop mount or p39 bind."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.netdev("ccmni0")
        md = v.root / "vendor-etc-md"
        (md / "apncfg").mkdir(parents=True)
        result = v.run(env={"LG_MD_DIR": md.as_posix()})
        self.assertEqual(result.returncode, self.happy()[1].returncode, result.stderr)
        self.assertTrue(v.said("operator data (R:) served"), v.says())
        mounts = v.calls("mount")
        self.assertFalse([m for m in mounts if "p39" in m or md.as_posix() in m], mounts)

    def test_slot_b_boot_uses_slot_b_modem_partitions(self):
        """ADR-0050: bootslot=b symlinks md1img_b/md1dsp_b and mounts mcf1_b/mcf2_b."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.netdev("ccmni0")
        cmdline = v.root / "cmdline"
        cmdline.write_text("console=ttyS0 bootslot=b root=/dev/mmcblk0p39\n", encoding="utf-8")
        result = v.run(env={"LG_CMDLINE": cmdline.as_posix()})
        self.assertEqual(result.returncode, self.happy()[1].returncode, result.stderr)
        linked = sorted(p.name for p in (v.root / "dev/block").iterdir())
        self.assertIn("md1img_b", linked)
        self.assertIn("md1dsp_b", linked)
        self.assertIn("mcf1_b", linked)
        self.assertIn("mcf2_b", linked)
        self.assertNotIn("md1img_a", linked)
        self.assertTrue(v.said("slot=b"), v.says())

    def test_a_missing_database_is_said_and_is_not_a_boot_killer(self):
        """The modem boots without its databases (every earlier image did), so
        a mount that did not happen is said in the log and is not a failure:
        the bearer still comes up and the exit is the happy one."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.netdev("ccmni0")
        result = v.run(env={"V5T_MCF_MOUNTED": "1"})
        self.assertEqual(result.returncode, self.happy()[1].returncode, result.stderr)
        self.assertTrue(v.said("views=5 mcf=1"), v.says())
        self.assertTrue(v.said("configuration databases (mcf1, mcf2) not mounted"), v.says())
        self.assertTrue(v.dials(), "the dial still ran")

    def test_the_dial_runs_on_the_vendor_data_call_port(self):
        """0x0201 goes out on ttyCMIPC6; the AT oneshots keep the wwan port.

        A dial on the wwan/AT port returns result 0 and the context does not
        forward (measured 2026-11-23), so the port is part of the contract.
        """
        v, _ = self.happy()
        dial = tokens(v.dials()[0])
        self.assertEqual(dial[:6], ["--port", "mipc_wan_cli", "--register",
                                    "mipc_wan_cli", "--vendor-shape", "--dial"])
        self.assertEqual(dial[dial.index("--ip-type") + 1], "1",
                         "no ip_type key means the vendor IPv4 default")
        self.assertEqual(dial[dial.index("--apn") + 1], "synthetic.op")
        for query in (e for e in v.modemd() if "[--query]" in e):
            args = tokens(query)
            self.assertEqual(args[args.index("--port") + 1], "wwan", query)
            self.assertNotIn("--register", args, query)

    def test_the_boot_path_applies_no_cellular_document(self):
        """A second MIPC channel after the bearer killed a working call.

        Measured 2026-11-23: `doc apply` opens one for its read-back. The
        control plane applies the document and runs `lg6151m-modemd reattach`; the
        boot path only has to dial. So every MIPC call here is a query or a
        dial, and there is exactly one dial on a healthy bearer.
        """
        v, _ = self.happy()
        for event in v.modemd():
            args = tokens(event)
            self.assertTrue("--query" in args or "--dial" in args, event)
        self.assertEqual(len(v.dials()), 1)

    def test_the_bearer_comes_up_and_the_chain_ends(self):
        """The whole path: address, resolv.conf, wan.map, gateway, marker."""
        v, proc = self.happy()
        self.assertEqual(proc.returncode, 0, v.says())
        self.assertIn("ip addr replace 10.9.8.2/30 dev wwan0", v.events())
        self.assertIn("ip link set wwan0 mtu 1500 up", v.events())
        self.assertEqual(v.map_text(), "ccmni0 wwan0")
        self.assertEqual((v.root / "run/resolv.conf").read_text(encoding="utf-8"),
                         "nameserver 10.9.8.4\n")
        self.assertTrue(v.said("internet ok via 10.9.8.3"), v.says())
        self.assertTrue(v.keep_marker(),
                        "the bring-up hands the MIPC channel back on exit")

    def test_identity_is_read_from_proc_not_from_a_log(self):
        """The record names the binary that took the role, from /proc/PID/exe."""
        v, _ = self.happy()
        idents = [l for l in v.says() if l.startswith("ident lg6151m-rpcd ")]
        self.assertEqual(len(idents), 1, v.says())
        self.assertRegex(idents[0], r"^ident lg6151m-rpcd pid=\d+ exe=/")

    def test_the_guard_starts_before_any_daemon_does(self):
        """The log budget exists before the first daemon can write past it."""
        v, _ = self.happy()
        says = v.says()
        guard = next(i for i, l in enumerate(says) if l.startswith("log guard up"))
        rpcd = next(i for i, l in enumerate(says) if l.startswith("started lg6151m-rpcd"))
        mdfs = next(i for i, l in enumerate(says) if l.startswith("started lg6151m-mdfs"))
        self.assertLess(guard, rpcd)
        self.assertLess(guard, mdfs)

    def test_the_dial_happens_only_after_md1_reaches_four(self):
        v, _ = self.happy()
        says = v.says()
        ready = next(i for i, l in enumerate(says) if "md1=4 after" in l)
        dial = next(i for i, l in enumerate(says) if "dial rc=" in l)
        self.assertLess(ready, dial)

    def test_fails_when_the_modem_never_reaches_md_ready(self):
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.md1("5")
        proc = v.run()
        self.assertEqual(proc.returncode, 2, v.says())
        self.assertTrue(v.said("FAIL modem stuck at md1=5"), v.says())
        self.assertEqual(v.dials(), [], "no dial before the modem is ready")
        self.assertTrue(v.keep_marker(),
                        "the EXIT trap hands the channel back on a failed boot")

    def test_a_dead_rpc_daemon_falls_back_to_the_vendor_one(self):
        """E13: a role that dies falls back in the same boot, and says so."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.daemon("lg6151m-rpcd", v.bin / "lg6151m-rpcd", crashed=True)
        v.run()
        says = v.says()
        dead = next(i for i, l in enumerate(says) if "FAIL lg6151m-rpcd did not stay up" in l)
        started = next(i for i, l in enumerate(says)
                       if l.startswith("started ccci_rpcd_com"))
        self.assertLess(dead, started, "the vendor binary takes the role in this boot")
        self.assertFalse([l for l in says if l.startswith("ident lg6151m-rpcd")],
                         "a daemon that died has no identity to record")
        self.assertTrue(any(e.startswith("started ccci_rpcd_com[0]")
                            for e in v.started()), v.started())
        self.assertTrue(v.said("the shipped pair spends no attempt"), v.says())

    def test_a_dead_file_daemon_falls_back_to_the_vendor_one(self):
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.daemon("lg6151m-mdfs", v.bin / "lg6151m-mdfs", crashed=True)
        v.run()
        says = v.says()
        dead = next(i for i, l in enumerate(says) if "FAIL lg6151m-mdfs did not stay up" in l)
        started = next(i for i, l in enumerate(says)
                       if l.startswith("started ccci_fsd"))
        self.assertLess(dead, started, "the vendor binary takes the role in this boot")
        self.assertTrue(any(e.startswith("started ccci_fsd[0][0][100]")
                            for e in v.started()), v.started())

    def test_a_cell_that_fell_back_keeps_its_counter(self):
        """Clearing it there would retry the same broken cell every reboot."""
        v = self.venue()
        v.conf("apn=synthetic.op\n")
        v.daemon("lg6151m-rpcd", v.bin / "lg6151m-rpcd", crashed=True)
        v.run(env={"LG_MDFS_IMPL": "vendor"})
        self.assertEqual(v.counter(), "1")
        self.assertTrue(v.said("cell fell back to vendor; attempt counter kept"),
                        v.says())


class DialLadderTest(unittest.TestCase):
    """The APN ladder and the dial, run out of the script's own section 3-4.

    The section is sliced by anchor and handed to a shell with `say` (the log
    is not what this judges), `sleep` and a `lg6151m-modemd` that records its argv
    and answers the one question asked. A case costs one shell and no boot, so
    every branch of the ladder gets its own.
    """

    DEFAULTS_START = "M=${LG_MODEM_DIR:-"
    AT_LINE = 'at() { "$MODEMD" --port wwan'
    LADDER_START = 'at "AT+CFUN=1"'
    LADDER_END = "# --- 5. configure it"

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="dial-ladder-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.defaults = between(SCRIPT.read_text(encoding="utf-8"),
                                self.DEFAULTS_START, self.AT_LINE)
        self.ladder = between(SCRIPT.read_text(encoding="utf-8"),
                              self.LADDER_START, self.LADDER_END)

    def dial(self, conf, cell=False, fallback=False, **knobs):
        v = self.venue()
        v.conf(conf)
        counter = v.data / "run/cell-attempts"
        if cell:
            counter.write_text("1", encoding="utf-8")
        program = "\n".join([
            v.rooted(self.defaults),
            'say() { printf "%s\\n" "$*"; }\n',
            "sleep() { :; }\n",
            "CELL=%d" % (1 if cell else 0),
            "CELL_FALLBACK=%d" % (1 if fallback else 0),
            'ATT="%s"' % counter.as_posix(),
            v.rooted(self.ladder),
        ])
        done = v.sh(program, **knobs)
        return v, done

    def venue(self):
        return Venue(Path(tempfile.mkdtemp(prefix="visit-", dir=str(self.tmp))))

    def test_the_apn_comes_from_the_device_config(self):
        """Nothing sets LG_MODEM_CONF: the script has to find modem.conf at its
        own default path and dial what that file says."""
        v, done = self.dial("apn=synthetic.op\nip_type=1\n")
        args = tokens(v.dials()[0])
        self.assertEqual(args[args.index("--apn") + 1], "synthetic.op")
        self.assertNotEqual(done.returncode, 1, done.stdout)

    def test_the_config_path_can_be_redirected_for_a_bench(self):
        other = self.tmp / "bench.conf"
        other.write_text("apn=bench.op\n", encoding="utf-8")
        v, done = self.dial("apn=default.op\n",
                            env={"LG_MODEM_CONF": other.as_posix()})
        args = tokens(v.dials()[0])
        self.assertEqual(args[args.index("--apn") + 1], "bench.op")

    def test_no_apn_key_is_the_auto_dial_not_a_refusal(self):
        """An absent, empty or auto-valued key dials the vendor shape with an
        empty APN field.

        The modem then picks the default bearer APN itself and names it in the
        answer; the old behaviour - exit before the modem was ever asked - is
        gone.
        """
        for conf in ("ip_type=1\n", "apn=\n", "apn=auto\n"):
            with self.subTest(conf=conf):
                v, done = self.dial(conf)
                self.assertNotEqual(done.returncode, 1, done.stdout)
                args = tokens(v.dials()[0])
                self.assertEqual(args[args.index("--apn") + 1], "", done.stdout)
                self.assertEqual(args[args.index("--ip-type") + 1], "1")
                self.assertIn("auto dial", done.stdout)

    def test_the_ip_type_key_reaches_the_dial(self):
        """modem.conf's ip_type is the field the dial carries, not a local."""
        v, done = self.dial("apn=synthetic.op\nip_type=2\n")
        args = tokens(v.dials()[0])
        self.assertEqual(args[args.index("--ip-type") + 1], "2", done.stdout)

    def test_the_modem_choice_is_read_from_the_answer(self):
        """dial.apn is the modem's own answer, recorded in the log only."""
        _, done = self.dial("ip_type=1\n")
        self.assertTrue(any("auto APN: the modem chose synthetic.op" in l
                            for l in done.stdout.splitlines()), done.stdout)

    def test_a_bearer_the_modem_does_not_name_says_so(self):
        plan = HAPPY_PLAN.replace("dial.apn=synthetic.op\n", "")
        _, done = self.dial("ip_type=1\n", plan=plan)
        self.assertTrue(any("did not name one" in l
                            for l in done.stdout.splitlines()), done.stdout)

    def test_a_refused_auto_dial_asks_the_modem_once_and_dials_what_it_named(self):
        """Fallback ladder: dial, one AT+CGDCONT? read, one dial with it."""
        v, done = self.dial("ip_type=1\n", dial_fails=1, cgdcnt="\n".join([
            '+CGDCONT: 1,"IP","",0,0,0,0,0,,,0,0,0,0,0',
            '+CGDCONT: 2,"IPV4V6","first.ctx.op","",0,0,0,0,0',
            "OK"]))
        self.assertEqual(len(v.dials()), 2, done.stdout)
        args = tokens(v.dials()[1])
        self.assertEqual(args[args.index("--apn") + 1], "first.ctx.op")
        events = v.events()
        calls = [(i, "dial" if "[--dial]" in e else
                  "cgn" if "CGDCONT" in e else "other")
                 for i, e in enumerate(events) if e.startswith("modemd ")]
        first = next(i for i, kind in calls if kind == "dial")
        read = next(i for i, kind in calls if kind == "cgn")
        second = next(i for i, kind in calls if kind == "dial" and i > first)
        self.assertLess(first, read, "the read comes after the refusal")
        self.assertLess(read, second, "the answer is what the second dial uses")
        self.assertEqual(len([i for i, kind in calls if kind == "cgn"]), 1,
                         "one read, not a poll")

    def test_a_refused_auto_dial_with_no_named_context_fails_closed(self):
        _, done = self.dial("ip_type=1\n", dial_fails=1,
                            cgdcnt='+CGDCONT: 1,"IP","",0,0,0,0,0')
        self.assertEqual(done.returncode, 1, done.stdout)
        self.assertIn("FAIL no apn", done.stdout)

    def test_a_manual_key_is_never_retried(self):
        """The operator's override is dialled as written; a failure is exit 3."""
        v, done = self.dial("apn=manual.op\n", dial_fails=99)
        self.assertEqual(done.returncode, 3, done.stdout)
        self.assertEqual(len(v.dials()), 1)
        self.assertFalse([e for e in v.modemd() if "CGDCONT" in e],
                         "a manual APN asks the modem for nothing")

    def test_a_bearer_clears_the_counter(self):
        v, done = self.dial("apn=synthetic.op\n", cell=True)
        self.assertFalse((v.data / "run/cell-attempts").exists(),
                         "a cell that produced a bearer is forgotten: " + done.stdout)

    def test_a_fallback_keeps_the_counter(self):
        v, done = self.dial("apn=synthetic.op\n", cell=True, fallback=True)
        self.assertEqual((v.data / "run/cell-attempts").read_text(encoding="utf-8"), "1")
        self.assertIn("attempt counter kept", done.stdout)


class BearerResolutionTest(unittest.TestCase):
    """The bearer is resolved by what exists, never by the answer's name.

    A later data call answers "ccmniN" while the call is on the renamed wwan0
    (measured 2026-11-23: ping died while the modem was online), so the script
    reads wan.map, reuses a live renamed device, and only then renames. The
    section runs on its own, with the sysfs root and /run re-rooted into the
    venue it reads.
    """

    START = "MAP=/run/v5/wan.map"
    END = "# --- 6. prove it"

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="bearer-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.section = between(SCRIPT.read_text(encoding="utf-8"),
                               self.START, self.END)

    def resolve(self, ifname="ccmni0", netdevs=(), map_text=None):
        v = Venue(Path(tempfile.mkdtemp(prefix="visit-", dir=str(self.tmp))))
        for name in netdevs:
            v.netdev(name)
        if map_text is not None:
            v.map_file(map_text)
        program = "\n".join([
            'say() { printf "%s\\n" "$*"; }\n',
            "sleep() { :; }\n",
            'IF="%s"' % ifname,
            "ADDR=10.9.8.2", "PREFIX=30", "GW=10.9.8.3", "ALT=10.9.8.1",
            "MTU=1500", "DNS1=10.9.8.4",
            v.rooted(self.section),
        ])
        return v, v.sh(program)

    def test_a_stale_ccmni_route_and_address_are_flushed(self):
        v, _ = self.resolve(netdevs=("ccmni0",))
        self.assertIn("ip route flush dev ccmni0", v.events())
        self.assertIn("ip addr flush dev ccmni0", v.events())

    def test_a_ccmni_that_does_not_exist_is_not_touched(self):
        v, _ = self.resolve(netdevs=("ccmni0",))
        self.assertFalse([e for e in v.calls("ip") if "ccmni7" in e])

    def test_the_wan_map_records_the_pair_actually_configured(self):
        v, _ = self.resolve(netdevs=("ccmni0",))
        self.assertEqual(v.map_text(), "ccmni0 wwan0")

    def test_the_renamed_bearer_is_used_when_the_answer_names_no_netdev(self):
        v, done = self.resolve(ifname="ccmni9", netdevs=("wwan0",))
        self.assertIn("ccmni9 has no netdev; using the renamed bearer wwan0",
                      done.stdout)
        self.assertNotEqual(done.returncode, 4, done.stdout)

    def test_the_map_names_the_device_a_second_dial_reuses(self):
        v, done = self.resolve(ifname="ccmni9", netdevs=("wwan-old",),
                               map_text="ccmni3 wwan-old\n")
        self.assertIn("ccmni9 has no netdev; using wwan-old from wan.map",
                      done.stdout)

    def test_the_stale_address_goes_before_the_move(self):
        """Two wwan* addresses make the one-wwan fallback call it ambiguous."""
        v, _ = self.resolve(netdevs=("ccmni0", "wwan0"))
        events = v.calls("ip")
        flush = next(i for i, e in enumerate(events) if e == "ip addr flush dev wwan0")
        move = next(i for i, e in enumerate(events)
                    if e.startswith("ip link set wwan0 name"))
        self.assertLess(flush, move)

    def test_stale_wwan0_restores_previous_ccmni_name_before_wwan_old(self):
        """Re-dial moving from ccmni1->ccmni0 restores wwan0->ccmni1 first."""
        v, done = self.resolve(ifname="ccmni0", netdevs=("ccmni0", "wwan0"),
                               map_text="ccmni1 wwan0\n")
        events = v.calls("ip")
        self.assertIn("ip link set wwan0 name ccmni1", events)
        self.assertIn("moved stale wwan0 -> ccmni1", done.stdout)
        self.assertEqual(v.map_text(), "ccmni0 wwan0")

    def test_no_bearer_netdev_anywhere_is_exit_four(self):
        v, done = self.resolve(ifname="ccmni0")
        self.assertEqual(done.returncode, 4, done.stdout)
        self.assertIn("no bearer netdev exists", done.stdout)


class DaemonSelectionTest(VenueTest):
    """Each role is selectable on its own; anything but "v5" is the vendor.

    The substitution protocol proves one component at a time
    (docs/archive/reference/substitution-protocol.md section 5), and a typo in
    modem.env may never start an unproved replacement on the boot path.
    """

    SELECTION_START = "DAEMONS=${LG_DAEMONS:-}"
    SELECTION_END = '[ "$MDFS_IMPL" = v5 ] || MDFS_IMPL=vendor'

    def _resolution(self, extra):
        """Run the script's own selection lines and read the answer."""
        program = "\n".join([
            "IMAGE_BIN=${LG_IMAGE_BIN:-/usr/sbin}",
            between(SCRIPT.read_text(encoding="utf-8"),
                    self.SELECTION_START, self.SELECTION_END),
            'echo "rpcd=$RPCD_IMPL mdfs=$MDFS_IMPL"',
        ])
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env.update(extra)
        result = subprocess.run(["sh", "-c", program], capture_output=True,
                                text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout.strip()

    def test_the_roles_resolve_from_one_pair_and_two_knobs(self):
        """Both roles are proved, so the image ships v5/v5 (2026-11-15).

        The responder was promoted in round forty-seven and the file service in
        round sixty, whose third part - an in-situ boot that holds - is the cold
        boot to `md1:4` with 2,602 requests and none failed
        (docs/investigations/ccci-rpcd-fsd.md). Each role still carries its own
        default and LG_DAEMONS still overrides both, because a bench tests one
        component at a time.
        """
        cases = [
            ({}, "rpcd=v5 mdfs=v5"),
            ({"LG_DAEMONS": "v5"}, "rpcd=v5 mdfs=v5"),
            ({"LG_DAEMONS": "vendor"}, "rpcd=vendor mdfs=vendor"),
            ({"LG_MDFS_IMPL": "vendor"}, "rpcd=v5 mdfs=vendor"),
            ({"LG_RPCD_IMPL": "vendor"}, "rpcd=vendor mdfs=v5"),
            ({"LG_DAEMONS": "v5", "LG_MDFS_IMPL": "vendor"}, "rpcd=v5 mdfs=vendor"),
            ({"LG_RPCD_IMPL": "yes"}, "rpcd=vendor mdfs=v5"),
            ({"LG_MDFS_IMPL": "V5"}, "rpcd=v5 mdfs=vendor"),
        ]
        for extra, want in cases:
            with self.subTest(env=extra):
                self.assertEqual(self._resolution(extra), want)

    def test_the_resolved_role_starts_its_own_binary(self):
        """The role's resolution reaches the process table, not just a string.

        `start_v5` runs the daemon as the command itself, so what the venue's
        daemon records is its own name plus the flags it was handed.
        """
        cases = [
            ({"LG_DAEMONS": "vendor"}, ["ccci_rpcd_com", "ccci_fsd"]),
            ({"LG_MDFS_IMPL": "vendor"}, ["lg6151m-rpcd", "ccci_fsd"]),
        ]
        for extra, want in cases:
            with self.subTest(env=extra):
                v = self.venue()
                v.conf("apn=synthetic.op\n")
                v.run(env=extra)
                names = [e.split("[")[0].replace("started ", "")
                         for e in v.started()]
                self.assertEqual(names, want, v.started())


class CellGuardTest(unittest.TestCase):
    """A cell that panics the kernel must not be repeated forever.

    A cell that merely fails costs nothing: the script returns, rcS finishes
    and S98 clears LK's TRY_A. A cell that panics never reaches the end of the
    script, so a file is the only memory of the attempt - and four slot-A
    boots that never complete cost the slot, because the vendor side then
    restores p25 and p26 (docs/reference/board-facts.md section 2). The guard
    makes a risky cell a bounded experiment: two attempts, then the measured
    vendor pair. The selection lines and the guard are sliced out of the
    script by anchor and run, with a counter in a temporary directory.
    """

    GUARD_START = "ATT=${LG_CELL_ATTEMPTS:-/data/v5/run/cell-attempts}"
    GUARD_END = "\nCELL_FALLBACK=0"

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="cell-guard-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.text = SCRIPT.read_text(encoding="utf-8")

    def _block(self):
        body = self.text.split(self.GUARD_START, 1)[1].split(self.GUARD_END, 1)[0]
        return "\n".join([
            "DAEMONS=${LG_DAEMONS:-}",
            "SHIPPED_RPCD=v5",
            "SHIPPED_MDFS=v5",
            "RPCD_DEFAULT=${DAEMONS:-$SHIPPED_RPCD}",
            "MDFS_DEFAULT=${DAEMONS:-$SHIPPED_MDFS}",
            "IMAGE_BIN=${LG_IMAGE_BIN:-/usr/sbin}",
            # The script's own test, not an emulation of it: _run_full gives
            # the venue's image copies mode 0755, so Linux reads the bit that
            # MSYS would grant every regular file and both hosts take the same
            # branch. Emulating this with -f is what let the revert's Linux
            # failure through.
            "RPCD=${LG_RPCD:-$IMAGE_BIN/lg6151m-rpcd}",
            '[ -x "$RPCD" ] || RPCD=/data/v5/bin/lg6151m-rpcd',
            "MDFS=${LG_MDFS:-$IMAGE_BIN/lg6151m-mdfs}",
            '[ -x "$MDFS" ] || MDFS=/data/v5/bin/lg6151m-mdfs',
            "RPCD_IMPL=${LG_RPCD_IMPL:-$RPCD_DEFAULT}",
            "MDFS_IMPL=${LG_MDFS_IMPL:-$MDFS_DEFAULT}",
            '[ "$RPCD_IMPL" = v5 ] || RPCD_IMPL=vendor',
            '[ "$MDFS_IMPL" = v5 ] || MDFS_IMPL=vendor',
            'say() { echo "$*"; }',
            self.GUARD_START,
            body.strip(),
            'echo "bin rpcd=$RPCD mdfs=$MDFS"',
            'echo "rpcd=$RPCD_IMPL mdfs=$MDFS_IMPL tries=$(cat "$ATT" 2>/dev/null || echo -)"',
        ])

    def _run_full(self, extra, seeded=None, image_bin=False):
        """Run the guard block and return every line it printed.

        ``image_bin`` builds the venue an image would have: the directory the
        script installs its own daemons in. Without it the roles resolve to the
        /data copies, which is what a bench stages - and the guard must count
        that as an experiment even when the role name still says "v5".
        """
        att = self.tmp / "cell-attempts"
        if seeded is not None:
            att.write_text(str(seeded), encoding="utf-8")
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env.update(extra)
        # A POSIX path: the shell here is MSYS on one host and dash on the
        # other, and a Windows path with backslashes is an escape to both.
        env["LG_CELL_ATTEMPTS"] = att.as_posix()
        if image_bin:
            img = self.tmp / "image"
            img.mkdir(exist_ok=True)
            for name in ("lg6151m-rpcd", "lg6151m-mdfs"):
                copy = img / name
                copy.write_text("#!/bin/sh\n", encoding="utf-8")
                copy.chmod(0o755)
            env["LG_IMAGE_BIN"] = img.as_posix()
        done = subprocess.run(["sh", "-c", self._block()], capture_output=True,
                              text=True, env=env, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip().splitlines()

    def _run(self, extra, seeded=None, image_bin=False):
        return self._run_full(extra, seeded=seeded, image_bin=image_bin)[-1]

    def test_the_release_default_is_not_a_cell(self):
        """The pair alpha.21 ships is not an experiment (2026-11-15).

        Both roles are proved, so a boot that never gets a bearer on this pair
        is a SIM, antenna or APN question. Counting it would spend the budget
        and, on the second boot, revert a proved daemon without anyone asking.
        """
        self.assertEqual(self._run({}), "rpcd=v5 mdfs=v5 tries=-")

    def test_the_vendor_pair_is_not_a_cell_either(self):
        self.assertEqual(self._run({"LG_DAEMONS": "vendor"}),
                         "rpcd=vendor mdfs=vendor tries=-")

    def test_the_shipped_pair_is_not_a_cell_with_its_own_binaries(self):
        """The configuration the image actually boots: its own binaries."""
        self.assertEqual(self._run({}, image_bin=True), "rpcd=v5 mdfs=v5 tries=-")

    def test_a_cell_counts_its_attempt_with_its_own_binaries(self):
        """A role swapped away from the shipped pair, on the image's binaries."""
        self.assertEqual(self._run({"LG_MDFS_IMPL": "vendor"}, image_bin=True),
                         "rpcd=v5 mdfs=vendor tries=1")

    def test_an_rpcd_only_cell_counts_too(self):
        """The role that is shipped as v5 can still be the experiment.

        A guard that only looked at the file service would let it run
        unbounded: `rpcd=vendor mdfs=v5` is the mirror image of the shipped
        pair, and a cell by the same rule.
        """
        self.assertEqual(
            self._run({"LG_RPCD_IMPL": "vendor", "LG_MDFS_IMPL": "v5"},
                      image_bin=True),
            "rpcd=vendor mdfs=v5 tries=1")

    def test_a_staged_binary_is_a_cell_even_under_the_v5_name(self):
        """A name is not an identity (AGENTS section 7).

        The promotion runbook stages its build under /data and leaves the role
        at "v5", so a boot that runs that copy is an experiment the old rule
        could not see - and the one the guard exists for.
        """
        lines = self._run_full({"LG_RPCD": "/data/v5/bin/lg6151m-rpcd"}, image_bin=True)
        self.assertEqual(lines[-1], "rpcd=v5 mdfs=v5 tries=1")
        self.assertIn("rpcd=/data/v5/bin/lg6151m-rpcd", lines[-2])

    def test_a_spent_staged_cell_runs_the_image_copy(self):
        """The revert restores the binary, not only the role name.

        Reverting the name while the staged path stays in RPCD would re-run
        the same experiment forever. The revert names the image's paths rather
        than falling back, so a copy that will not start goes to the alive
        check instead (this is the assertion that first ran on Linux and
        failed there: MSYS reports every regular file executable).
        """
        lines = self._run_full({"LG_RPCD": "/data/v5/bin/lg6151m-rpcd"}, seeded=2,
                               image_bin=True)
        self.assertEqual(lines[-1], "rpcd=v5 mdfs=v5 tries=2")
        self.assertIn("bin rpcd=", lines[-2])
        self.assertNotIn("/data/v5/bin/lg6151m-rpcd", lines[-2],
                         "the revert must run the image's copy, not the staged one")

    def test_the_second_attempt_is_still_the_cell(self):
        """One attempt spent, one left: the boundary the budget is made of."""
        self.assertEqual(self._run({"LG_MDFS_IMPL": "vendor"}, seeded=1),
                         "rpcd=v5 mdfs=vendor tries=2")

    def test_a_cell_counts_its_attempt(self):
        self.assertEqual(self._run({"LG_MDFS_IMPL": "vendor"}),
                         "rpcd=v5 mdfs=vendor tries=1")

    def test_a_spent_cell_reverts_to_the_shipped_pair(self):
        """Two attempts is the budget: the third boot runs the proved pair."""
        self.assertEqual(self._run({"LG_MDFS_IMPL": "vendor"}, seeded=2),
                         "rpcd=v5 mdfs=v5 tries=2",
                         "the cell role returns to the pair the image ships")

    def test_a_counter_that_is_not_a_number_starts_from_zero(self):
        self.assertEqual(self._run({"LG_MDFS_IMPL": "vendor"}, seeded="junk"),
                         "rpcd=v5 mdfs=vendor tries=1")

    def test_the_counter_defaults_to_the_data_partition(self):
        """`/run` does not survive a panic; `/data` does, so the default is there.

        No LG_CELL_ATTEMPTS here: the block's own default is what is judged,
        with /data re-rooted into the venue it writes to.
        """
        root = self.tmp / "venue"
        (root / "data/v5/run").mkdir(parents=True)
        program = self._block().replace("/data/", (root / "data").as_posix() + "/")
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env["LG_MDFS_IMPL"] = "vendor"
        done = subprocess.run(["sh", "-c", program], capture_output=True, text=True,
                              env=env, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        counter = root / "data/v5/run/cell-attempts"
        self.assertTrue(counter.is_file(), done.stdout)
        self.assertEqual(counter.read_text(encoding="utf-8").strip(), "1")


class FileServiceArgsTest(unittest.TestCase):
    """The file service answers only with --serve.

    Without it the daemon is alive, healthy and silent - measured on the
    2026-11-14 cold cell: serve=0, 0 requests served, modem md1:5. Warning
    about it was not enough, so the boot script passes it, and passing it
    twice would be a different argument list than the one measured.
    """

    START = 'case " ${LG_MDFS_ARGS:-} " in'
    END = 'start_v5 lg6151m-mdfs "$MDFS" $MDFS_ARGS'

    def _start(self, args):
        program = "\n".join([
            'start_v5() { a=; for x in "$@"; do a="$a[$x]"; done;'
            ' printf "started %s%s\\n" "$1" "$a"; }',
            "MDFS=/usr/sbin/lg6151m-mdfs",
            between(SCRIPT.read_text(encoding="utf-8"), self.START, self.END),
        ])
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env["LG_MDFS_ARGS"] = args
        result = subprocess.run(["sh", "-c", program], capture_output=True,
                                text=True, env=env, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        return tokens(result.stdout)

    def test_the_file_service_always_gets_serve(self):
        cases = [
            ("", ["lg6151m-mdfs", "/usr/sbin/lg6151m-mdfs", "--serve"]),
            ("--debug", ["lg6151m-mdfs", "/usr/sbin/lg6151m-mdfs", "--serve", "--debug"]),
            ("--serve --debug", ["lg6151m-mdfs", "/usr/sbin/lg6151m-mdfs", "--serve", "--debug"]),
        ]
        for args, want in cases:
            with self.subTest(args=args):
                self.assertEqual(self._start(args), want)


class ApnLadderRunTest(unittest.TestCase):
    """The auto-APN selection and the CGDCONT capture, run not read.

    The pipeline that turns one AT+CGDCONT? answer into the first named APN is
    a busybox-sed capture; a spelling that reads fine and matches nothing would
    leave the fallback dead on the box. The blocks are sliced out of the script
    by anchors and handed to a shell - `at` and `$CONF` stubbed - and the
    answers compared. The APN strings below are synthetic.
    """

    SEL_START = 'APN=$(sed -n \'s/^apn=//p\' "$CONF"'
    SEL_END = "\nesac\n"

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="apn-ladder-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.text = SCRIPT.read_text(encoding="utf-8")

    def _selection_block(self):
        start = self.text.index(self.SEL_START)
        end = self.text.index(self.SEL_END, start) + len(self.SEL_END)
        type_start = self.text.index("IP_TYPE=$(sed -n", end)
        type_end = self.text.index("\nesac\n", type_start) + len("\nesac\n")
        return "\n".join([
            self.text[start:end],
            self.text[type_start:type_end],
            'echo "auto=$AUTO apn=[$APN] ip=$IP_TYPE"',
        ])

    def _selection(self, conf):
        path = self.tmp / "modem.conf"
        path.write_text(conf, encoding="utf-8")
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env["CONF"] = path.as_posix()
        done = subprocess.run(["sh", "-c", self._selection_block()],
                              capture_output=True, text=True, env=env, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip()

    def test_a_missing_key_selects_the_auto_dial(self):
        self.assertEqual(self._selection("ip_type=1\n"), "auto=1 apn=[] ip=1")

    def test_an_empty_value_selects_the_auto_dial(self):
        self.assertEqual(self._selection("apn=\nip_type=1\n"), "auto=1 apn=[] ip=1")

    def test_the_word_auto_selects_the_auto_dial(self):
        self.assertEqual(self._selection("apn=auto\n"), "auto=1 apn=[] ip=1")

    def test_a_real_value_is_the_operator_override(self):
        self.assertEqual(self._selection("apn=op.example.apn\nip_type=1\n"),
                         "auto=0 apn=[op.example.apn] ip=1")

    def test_ip_type_defaults_to_ipv4_and_takes_two_or_three(self):
        self.assertEqual(self._selection("apn=x\n"), "auto=0 apn=[x] ip=1")
        self.assertEqual(self._selection("apn=x\nip_type=2\n"), "auto=0 apn=[x] ip=2")
        self.assertEqual(self._selection("apn=x\nip_type=3\n"), "auto=0 apn=[x] ip=3")
        self.assertEqual(self._selection("apn=x\nip_type=9\n"), "auto=0 apn=[x] ip=1")

    GUESS_START = "GUESS=$(at 'AT+CGDCONT?'"
    GUESS_END = "| head -1)"

    def _guess_block(self):
        start = self.text.index(self.GUESS_START)
        end = self.text.index(self.GUESS_END, start) + len(self.GUESS_END)
        return "\n".join([
            'at() { printf \'%s\\n\' "$AT_RSP"; }',
            self.text[start:end],
            'echo "guess=[$GUESS]"',
        ])

    def _guess(self, rsp):
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env["AT_RSP"] = rsp
        done = subprocess.run(["sh", "-c", self._guess_block()],
                              capture_output=True, text=True, env=env, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip()

    def test_the_first_named_context_wins(self):
        rsp = "\r\n".join([
            '+CGDCONT: 1,"IP","",0,0,0,0,0,,,0,0,0,0,0',
            '+CGDCONT: 2,"IPV4V6","first.ctx.apn","",0,0,0,0,0',
            '+CGDCONT: 3,"IP","later.ctx.apn","",0,0,0,0,0',
            'OK',
        ])
        self.assertEqual(self._guess(rsp), "guess=[first.ctx.apn]")

    def test_contexts_without_an_apn_guess_nothing(self):
        rsp = "\r\n".join([
            '+CGDCONT: 1,"IP","",0,0,0,0,0,,,0,0,0,0,0',
            'OK',
        ])
        self.assertEqual(self._guess(rsp), "guess=[]")

    def test_an_error_answer_guesses_nothing(self):
        self.assertEqual(self._guess("+CME ERROR: 10"), "guess=[]")


class LogBudgetTest(unittest.TestCase):
    """A daemon log must stay inside a budget the /data partition can carry.

    lg6151m-mdfs writes one line per request while the modem runs its NVRAM pass;
    measured 2026-11-16, one boot's share was 18 MB in six minutes, and an
    unbounded log had already filled /data once. The guard truncates in place,
    so the daemon's own O_APPEND descriptor keeps working and nothing restarts.
    The script's log section is sliced out by anchor and run in the venue: the
    three guarded logs are real files there.
    """

    SECTION_START = "LOG_MAX=${LG_LOG_MAX:-8388608}"
    SECTION_END = "trim_log /data/v5/logs/lg6151m-mdboot.log"
    GUARD_START = "if [ \"${LG_LOG_GUARD:-1}\" != \"0\" ]; then"

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="log-budget-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.logs = self.tmp / "logs"
        self.logs.mkdir()

    def _seed(self):
        for name in ("lg6151m-mdfs.log", "lg6151m-rpcd.log", "lg6151m-mdboot.log"):
            (self.logs / name).write_bytes(b"x" * (200 * 1024) + b"TAIL\n")

    def _section(self):
        """The script's log budget: the knobs, trim_log, log_guard, and the
        three one-shot trims at boot.

        The end anchor appears inside log_guard's body too, so the slice ends
        at its last occurrence before the guard-start block - the one-shot
        trims, not the loop's own line.
        """
        text = SCRIPT.read_text(encoding="utf-8")
        first = text.index(self.SECTION_START)
        last = text.rindex(self.SECTION_END, first, text.index(self.GUARD_START))
        return text[first:last + len(self.SECTION_END)]

    def _guard(self):
        """The block that starts the guard once per boot chain."""
        text = SCRIPT.read_text(encoding="utf-8")
        first = text.index(self.GUARD_START)
        return text[first:text.index("\nfi\n", first) + len("\nfi\n")]

    def _run(self, program, extra=None):
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env["V5T_EV"] = (self.tmp / "events").as_posix()
        env.update(extra or {})
        return subprocess.run(["sh", "-c", program], capture_output=True, text=True,
                              env=env, check=False)

    def test_the_budget_has_one_owner_and_two_knobs(self):
        """One default cap, one keep size; both honour their knob."""
        says = []
        for extra, trimmed in (({}, False), ({"LG_LOG_MAX": "65536",
                                              "LG_LOG_KEEP": "8192"}, True)):
            self._seed()
            done = self._run(
                'say() { echo "$*"; }\n' +
                self._section().replace("/data/v5/logs/",
                                        self.logs.as_posix() + "/"),
                extra)
            self.assertEqual(done.returncode, 0, done.stderr)
            says.append(done.stdout)
            size = (self.logs / "lg6151m-mdfs.log").stat().st_size
            kept = self.logs / "lg6151m-mdfs.log.1"
            self.assertEqual(kept.is_file(), trimmed, extra)
            self.assertEqual(size, 0 if trimmed else 200 * 1024 + 5, extra)
        self.assertEqual(says[0].strip(), "",
                         "a log inside the cap is left alone")

    def test_the_guard_covers_every_guarded_log_once(self):
        """The loop names the three daemon logs, one iteration at a time."""
        program = "\n".join([
            self._section(),
            'trim_log() { printf \'trim %s\\n\' "$1" >> "$V5T_EV"; }',
            'sleep() { n=$(cat "$V5T_N" 2>/dev/null || echo 0); n=$((n + 1));'
            ' printf \'%s\\n\' "$n" > "$V5T_N"; [ "$n" -gt 1 ] && exit 0; return 0; }',
            "( log_guard )",
            "echo done",
        ])
        done = self._run(program, {"V5T_N": (self.tmp / "n").as_posix()})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("done", done.stdout)
        guarded = [l.split(" ", 1)[1] for l in
                   (self.tmp / "events").read_text(encoding="utf-8").splitlines()
                   if l.startswith("trim ")]
        self.assertEqual(guarded, ["/data/v5/logs/lg6151m-mdfs.log",
                                   "/data/v5/logs/lg6151m-rpcd.log",
                                   "/data/v5/logs/lg6151m-mdboot.log"])

    def test_a_second_boot_does_not_start_a_second_guard(self):
        """The pid file is the whole memory: one guard per boot chain.

        A second S30modem in the same boot chain must find the first guard and
        leave it alone, and the message it announces carries the interval the
        knob asked for.
        """
        pid_file = self.tmp / "run/v5/modem.logguard.pid"
        pid_file.parent.mkdir(parents=True)
        program = "\n".join([
            "say() { echo \"$*\"; }",
            # The venue's process table: V5T_ALIVE says the recorded pid is a
            # live process, which is what the second boot has to notice.
            'kill() { [ -n "${V5T_ALIVE:-}" ] && return 0; return 1; }',
            self._section(),
            'log_guard() { printf \'guard\\n\' >> "$V5T_EV"; }',
            self._guard().replace("/run/", (self.tmp / "run").as_posix() + "/"),
        ])
        done = self._run(program, {"LG_LOG_EVERY": "7"})
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("log guard up", done.stdout)
        self.assertIn("check every 7s", done.stdout)
        pid = pid_file.read_text(encoding="utf-8").strip()
        self.assertRegex(pid, r"^\d+$", "the boot chain publishes the guard's pid")
        second = self._run(program, {"V5T_ALIVE": "1", "LG_LOG_EVERY": "7"})
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("log guard already up pid %s" % pid, second.stdout)


class BootCheckWindowTest(unittest.TestCase):
    """The boot check waits for the bearer instead of guessing once.

    Measured on the alpha.22 release, 2026-11-16: four boots in a row logged
    "internet FAILED" eighteen seconds after the dial and carried traffic a
    minute later. A log line that says FAILED on a boot that then works is
    worse than no line, so the check runs a window and names what it waited
    for. The block is run: the script's own section 6 goes to a shell with a
    stub ping, ip, sleep and clock, and the exit code and the lines it printed
    are compared.
    """

    WINDOW_START = "WAIT=${LG_MODEM_WAIT"
    # The detached window's real-time bound, in seconds. Every run here ends
    # in well under a second; the bound is for the harness a killed test
    # leaves.
    BOUND = 10

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="modem-window-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.text = SCRIPT.read_text(encoding="utf-8")

    def _block(self, ip_stub=None, ping_stub=None):
        tail = self.text.split(self.WINDOW_START, 1)[1]
        if ip_stub is None:
            ip_stub = 'ip() { printf \'ip %s\\n\' "$*" >> "$V5T_EV"; return 0; }'
        if ping_stub is None:
            ping_stub = ('ping() { printf \'ping %s\\n\' "$*" >> "$V5T_EV";'
                         ' P=$(cat "$PINGFILE"); P=$((P + 1)); echo "$P" > "$PINGFILE";'
                         ' [ "$P" -gt "$PING_OK_AFTER" ]; }')
        return "\n".join([
            "IF=wwan0",
            "ADDR=10.0.0.3",
            "PREFIX=30",
            "GW=10.0.0.1",
            "ALT=10.0.0.2",
            'say() { echo "$*"; }',
            ip_stub,
            'date() { cat "$CLOCKFILE"; }',
            # Two statements, not `$(( $(cat ...) + n ))`: bash 5.3.20 (the
            # workstation's) expands the substitution but leaves the arithmetic
            # literal, and the window then never advances. The scale lets one
            # test reach the end of the default window in one round; the
            # script's arithmetic (`left = end - now`) is unchanged either way.
            'sleep() { C=$(cat "$CLOCKFILE");'
            ' C=$((C + ${1:-0} * ${V5T_CLOCK_SCALE:-1})); echo "$C" > "$CLOCKFILE"; }',
            ping_stub,
            'echo 1000 > "$CLOCKFILE"; echo 0 > "$PINGFILE"',
            # The window detaches, so the shell that forked it is gone before
            # the window is; the venue's clock is a file, and a stubbed sleep
            # cannot advance one the cleanup removed. A real-time bound is the
            # only thing that ends a harness whose test is gone, and it has to
            # be the whole group: `command` reaches the host's sleep and kill,
            # not the stubs, and `$$` is the group the harness was started in.
            '( command sleep "$V5T_BOUND"; command kill -9 -$$ )'
            ' >/dev/null 2>&1 &',
            self.WINDOW_START + tail,
        ])

    def _run(self, wait, ok_after, ip_stub=None, ping_stub=None,
             extra_env=None, default_wait=False, block=True, scale=1):
        env = {k: v for k, v in dict(os.environ).items() if not k.startswith("V5_")}
        env.update({
            "PING_OK_AFTER": str(ok_after),
            "CLOCKFILE": (self.tmp / "clock").as_posix(),
            "PINGFILE": (self.tmp / "pings").as_posix(),
            "V5T_EV": (self.tmp / "events").as_posix(),
            "V5T_CLOCK_SCALE": str(scale),
            "V5T_BOUND": str(self.BOUND),
        })
        if block:
            env["LG_MODEM_BLOCK"] = "1"
        if not default_wait:
            env["LG_MODEM_WAIT"] = str(wait)
        env.update(extra_env or {})
        # A detached window outlives the shell that forked it, so the run is
        # started in a group of its own: `communicate` returns when that
        # shell does, and the group is the handle on whatever it left behind.
        # A test killed outright cannot run a cleanup at all; the block's own
        # bound is what ends that harness.
        proc = subprocess.Popen(
            ["sh", "-c", self._block(ip_stub, ping_stub)], env=env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            start_new_session=True)
        self.group = proc.pid
        self.addCleanup(self._reap, proc.pid)
        try:
            out, _err = proc.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            self._reap(proc.pid)
            out, _err = proc.communicate()
        return proc.returncode, out.strip().splitlines()

    def _reap(self, pgid):
        """Everything the run started, not just the shell that forked it.

        The cleanups are LIFO, so this runs before the venue is removed: the
        window's clock file has to exist until the window is gone, because a
        stubbed sleep cannot advance a clock that no longer does. SIGKILL is
        delivered to a group, not reaped by it, so the wait is what makes the
        cleanup finished rather than merely issued.
        """
        try:
            os.killpg(pgid, signal.SIGKILL)
        except ProcessLookupError:
            return
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            try:
                os.killpg(pgid, 0)
            except ProcessLookupError:
                return
            time.sleep(0.01)

    def _alive(self, pgid):
        try:
            os.killpg(pgid, 0)
        except ProcessLookupError:
            return False
        return True

    def events(self):
        path = self.tmp / "events"
        return path.read_text(encoding="utf-8").splitlines() if path.is_file() else []

    def wait_events(self, prefix, timeout=3.0):
        """The detached window writes its own event file; a slow runner can
        return from the parent before the child has written the first probe."""
        deadline = time.monotonic() + timeout
        while True:
            events = self.events()
            if any(e.startswith(prefix) for e in events) or time.monotonic() >= deadline:
                return events
            time.sleep(0.02)

    def test_the_window_defaults_to_two_minutes(self):
        """LG_MODEM_WAIT unset: the window the box runs is the documented 120 s.

        The clock runs fast so one round exhausts it; what is judged is the
        window the block computed, which is the number it reports on failure.
        """
        rc, lines = self._run(wait=0, ok_after=10 ** 6, default_wait=True, scale=30)
        self.assertEqual(rc, 5, lines)
        self.assertIn("internet FAILED after 120s via 10.0.0.1 10.0.0.2", lines)

    def test_it_keeps_trying_until_the_bearer_forwards(self):
        # One round is both gateways, three pings each: the seventh ping is the
        # first of the second round, so the stopwatch reads 11 s (six probes at
        # a second each, then the five-second pause between rounds).
        rc, lines = self._run(wait=60, ok_after=6)
        self.assertEqual(rc, 0, lines)
        self.assertIn("no traffic yet via 10.0.0.1 10.0.0.2 (round 1, 54s left)",
                      lines)
        self.assertIn("internet ok via 10.0.0.1 after 11s", lines)

    def test_a_dead_bearer_names_the_seconds_it_waited(self):
        rc, lines = self._run(wait=20, ok_after=10 ** 6)
        self.assertEqual(rc, 5, lines)
        self.assertIn("internet FAILED after 20s via 10.0.0.1 10.0.0.2", lines)
        self.assertFalse(any(l.startswith("internet ok") for l in lines), lines)

    def test_a_zero_window_is_one_round_and_says_so(self):
        rc, lines = self._run(wait=0, ok_after=10 ** 6)
        self.assertEqual(rc, 5, lines)
        self.assertFalse(any(l.startswith("no traffic yet") for l in lines), lines)
        self.assertIn("internet FAILED after 0s via 10.0.0.1 10.0.0.2", lines)

    def test_every_probe_names_the_bearer(self):
        """The bound form is what the box sends: -I <if> on every probe.

        An unbound probe answers for a bearer that has no route (2026-11-25):
        the soak boot's dial named the /30's broadcast address, the route was
        never installed, the probe left by the wire's default route and
        answered, and the log said "internet ok" over a bearer with no default
        route for 6 h 25 min.
        """
        self._run(wait=0, ok_after=0)
        probes = [e for e in self.events() if e.startswith("ping ")]
        self.assertTrue(probes, "no probe was issued")
        for probe in probes:
            self.assertTrue(probe.startswith("ping -I wwan0 "), probe)

    def test_only_a_bound_probe_counts(self):
        """Every unbound ping answers and no bound one ever does: not ok."""
        unbound_only = ('ping() { case "$1" in -I) return 1 ;; esac; return 0; }')
        rc, lines = self._run(wait=12, ok_after=0, ping_stub=unbound_only)
        self.assertEqual(rc, 5, lines)
        self.assertFalse(any(l.startswith("internet ok") for l in lines), lines)
        self.assertIn("internet FAILED after 12s via 10.0.0.1 10.0.0.2", lines)

    def test_a_gateway_the_kernel_refuses_gives_way_to_the_next_one(self):
        """The refusal is seen and said, and the subnet-side gateway is next."""
        # `ip route replace default via <gw> dev <if> onlink`: the gateway is
        # the fifth word, and the stub refuses exactly the soak boot's shape.
        refuses_first = ('ip() { printf \'ip %s\\n\' "$*" >> "$V5T_EV";'
                         ' [ "$5" != "$REFUSE" ]; }')
        rc, lines = self._run(wait=60, ok_after=0, ip_stub=refuses_first,
                              extra_env={"REFUSE": "10.0.0.1"})
        self.assertEqual(rc, 0, lines)
        self.assertIn("internet ok via 10.0.0.2 after 0s", lines)
        self.assertNotIn("internet ok via 10.0.0.1 after 0s", lines)
        # said at install time, and again in the window
        self.assertIn("the kernel refused 10.0.0.1 as a gateway for 10.0.0.3/30; "
                      "installing the subnet-side one", lines)
        self.assertIn("the kernel refused 10.0.0.1 as a gateway for 10.0.0.3/30; "
                      "next candidate", lines)

    def test_a_detached_window_never_gates_the_boot_chain(self):
        """`S30modem` runs the script under `timeout`, and the window is longer.

        The first hardware boot of the window (alpha.23.dev.1, 2026-11-16)
        printed four rounds and was killed before naming its conclusion. So
        the route goes in before the first probe - the LAN can forward the
        moment rcS reaches it - and the proving runs detached: rcS reports the
        route, not a bearer nobody has proved yet.
        """
        rc, lines = self._run(wait=0, ok_after=10 ** 6, block=False)
        self.assertEqual(rc, 0, "a bearer nobody proved is not rcS's failure")
        self.assertFalse([l for l in lines if "internet" in l],
                         "the conclusion belongs to the log, not to rcS")
        events = self.wait_events("ping ")
        route = next(i for i, e in enumerate(events)
                     if e.startswith("ip route replace"))
        probe = next(i for i, e in enumerate(events) if e.startswith("ping "))
        self.assertLess(route, probe, "the LAN can forward before the proof runs")

    def test_a_detached_window_dies_with_the_venue(self):
        """What the cleanup removes must not be what the window waits on.

        The window's clock is a file under the venue; once the module's
        cleanup has removed it, a stubbed sleep can never advance it again
        and the window loops on the same arithmetic forever (measured
        2026-12-12: one such shell per run, about 20% CPU, hours old).
        `doCleanups` is what unittest runs after the test body, so this
        asserts the cleanup that ships, not a second one written here.
        """
        rc, lines = self._run(wait=0, ok_after=10 ** 6, block=False)
        self.assertEqual(rc, 0, lines)
        pgid = self.group
        self.doCleanups()
        self.assertFalse(self._alive(pgid),
                         "the detached window outlived the venue")


if __name__ == "__main__":
    unittest.main()
