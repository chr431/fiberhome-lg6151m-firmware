"""The LAN stack, run: S35lan, its WiFi half, and the boot that starts them.

Every claim here is a behaviour: a script that ran under `sh` in a venue built
from `mkdtemp`, a command a recording stub saw, a file the script wrote, a line
it logged. Nothing is asserted by reading a script.

The venue moves the device's absolute roots - `/sys`, `/proc`, `/data`,
`/run`, `/etc`, `/usr/sbin` - under the venue prefix, because those are the
kernel and filesystem interfaces a device script reaches directly (`[` is a
shell builtin and a function may not carry its name, so the roots move rather
than the calls). The tools are recording stubs, on `PATH` or at the image path
the script names; the real runtime-config renderer and `wifi-ap.sh` are staged
where the image puts them, so the hostapd configs judged below are the ones the
shipped scripts render from the shipped templates.

Covered: the five bridge facts S35lan verifies and repairs (and that a verified
box takes no write), the carrier repair after an unclean reset, the one-shot
DHCP renderer with its two resolvers and the udhcpd fallback, the one-shot
nftables apply and its overlay fallback, the AP netdevs and the MLO/dual-BSS
choice, the guest BSS (its own hostapd, address, bridge and secret), the verdict
lines a boot log is read for, rcS's deferral to S35lan and its service loop, and
the build's removal of a retired boot script.
"""
from __future__ import annotations

import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _shell_venue import exec_runs_scripts, path_stub_shadows, why_not  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S35lan"
WIFI = REPO / "rootfs" / "usr" / "sbin" / "v5wifi-bringup.sh"
RCS = REPO / "rootfs" / "etc" / "init.d" / "rcS"
NETD = REPO / "rootfs" / "etc" / "rc.d" / "S16netd"
RC = REPO / "rootfs" / "etc" / "rc.d"
AP_SH = REPO / "src" / "v5wifi" / "wifi-ap.sh"
CONFGEN = REPO / "src" / "v5wifi" / "wifi-runtime-conf.sh"
TEMPLATES = REPO / "configs" / "wifi"
SH = shutil.which("sh")

# A device path this script reaches directly. The lookbehind keeps a fragment
# (`/sys` inside `/proc/sys`, `/run` inside `/data/v5/run`) from matching, and
# `-` is not excluded because it precedes a path in `${X:-/usr/sbin/...}`.
ROOTED = re.compile(r"(?<![\w/.])/(?:usr/sbin|etc|sys|proc|run|data)(?=/|$)"
                    r"|(?<![\w/.])/dev/(?:urandom|console)")

# One recording stub body per tool. Each appends `name<TAB>argv` to $V5_EVENTS,
# so a test judges which tool the script called, with which arguments, in which
# order. The ones that model kernel state (ip, brctl), the netdev tool and
# hostapd also write the venue's sysfs, so the script's own
# `[ -d /sys/class/net/... ]` checks answer truthfully.
IP_STUB = r'''#!/bin/sh
printf 'ip\t%s\n' "$*" >> "$V5_EVENTS"
sys=$V5_SYS
case "$1" in
    -4)
        if [ "$3" = show ] && [ -s "$sys/class/net/$4/inet" ]; then
            printf '    inet %s scope global %s\n' "$(cat "$sys/class/net/$4/inet")" "$4"
        fi
        ;;
    link)
        shift 2
        dev=$1; shift
        while [ $# -gt 0 ]; do
            case "$1" in
                up)   printf 'up\n' > "$sys/class/net/$dev/operstate" 2>/dev/null ;;
                down) printf 'down\n' > "$sys/class/net/$dev/operstate" 2>/dev/null ;;
                address) printf '%s\n' "$2" > "$sys/class/net/$dev/address" 2>/dev/null; shift ;;
            esac
            shift
        done
        ;;
    addr)
        case "$2" in
            flush) : > "$sys/class/net/$4/inet" 2>/dev/null ;;
            replace|add) printf '%s\n' "$3" > "$sys/class/net/$5/inet" 2>/dev/null ;;
        esac
        ;;
esac
exit 0
'''

BRCTL_STUB = r'''#!/bin/sh
printf 'brctl\t%s\n' "$*" >> "$V5_EVENTS"
sys=$V5_SYS
case "$1" in
    addbr) mkdir -p "$sys/class/net/$2/brif" ;;
    delbr) rm -rf "$sys/class/net/$2" ;;
    addif) mkdir -p "$sys/class/net/$2/brif"; : > "$sys/class/net/$2/brif/$3" ;;
    delif) rm -f "$sys/class/net/$2/brif/$3" ;;
    show)
        br=${2:-br-lan}
        printf 'bridge name\tbridge id\t\tSTP enabled\tinterfaces\n'
        printf '%s\t\t8000.000000000000\tno\t\t' "$br"
        for f in "$sys/class/net/$br/brif"/*; do
            [ -e "$f" ] && printf '%s ' "${f##*/}"
        done
        printf '\n'
        ;;
esac
exit 0
'''

# flock(1) serialises kernel-network writers on the device (ADR-0035 rule 2);
# the venue keeps the call shape and the child, so the stubs still see the
# write. Only the lock file and the tool are recorded, not a multi-line body.
FLOCK_STUB = r'''#!/bin/sh
lock=$1
shift
printf 'flock\t%s\t%s\n' "$lock" "$1" >> "$V5_EVENTS"
[ $# -gt 0 ] || exit 0
"$@"
'''

SLEEP_STUB = r'''#!/bin/sh
printf 'sleep\t%s\n' "$*" >> "$V5_EVENTS"
exit 0
'''

# A start under `timeout` is the promise that a hung daemon cannot hold the
# boot; the venue records the bound and runs the rest.
TIMEOUT_STUB = r'''#!/bin/sh
printf 'timeout\t%s\n' "$*" >> "$V5_EVENTS"
shift
"$@"
'''

# The wait loops ask the kernel whether a pid is alive; a stub daemon that
# exits at once would make every bounded wait look like a failure. These two
# sleep a few real seconds *in the background* - nothing in the test waits on
# them, the venue stops them at teardown, and one that escapes still expires by
# itself.
DAEMON_SLEEP = 'PATH=/usr/bin:/bin exec sleep 3'
UDHCPD_STUB = '#!/bin/sh\nprintf \'udhcpd\\t%s\\n\' "$*" >> "$V5_EVENTS"\n' + DAEMON_SLEEP + '\n'

NETDEV_STUB = r'''#!/bin/sh
printf 'v5wifid\t%s\n' "$*" >> "$V5_EVENTS"
sys=$V5_SYS
if [ "$1" = phy ] && [ "$3" = interface ] && [ "$4" = add ]; then
    name=$5
    mac=
    prev=
    for a in "$@"; do
        [ "$prev" = addr ] && mac=$a
        prev=$a
    done
    mkdir -p "$sys/class/net/$name"
    [ -n "$mac" ] && printf '%s\n' "$mac" > "$sys/class/net/$name/address"
    printf '1\n' > "$sys/class/net/$name/carrier"
    printf 'down\n' > "$sys/class/net/$name/operstate"
    exit 0
fi
if [ "$1" = dev ] && [ "$3" = del ]; then
    rm -rf "$sys/class/net/$2"
fi
exit 0
'''

# A conf's `interface=` and `bridge=` are what hostapd enslists on start. The
# read is shell builtins only: the wrapper publishes the pidfile after this
# loop, so every fork here is a poll iteration in the caller.
JOIN_BRIDGE = r'''    [ -r "$c" ] || continue
    iface=
    br=
    while IFS= read -r _line; do
        case "$_line" in
            interface=*) iface=${_line#interface=} ;;
            bridge=*) br=${_line#bridge=} ;;
        esac
    done < "$c"
    if [ -n "$iface" ] && [ -n "$br" ] && [ "$iface" != "${V5_STUB_NO_JOIN:-}" ]; then
        mkdir -p "$V5_SYS/class/net/$br/brif"
        : > "$V5_SYS/class/net/$br/brif/$iface"
    fi
'''

HOSTAPD_STUB = r'''#!/bin/sh
printf 'hostapd\t%s\n' "$*" >> "$V5_EVENTS"
pidfile=
confs=
_bg=no
while [ $# -gt 0 ]; do
    case "$1" in
        -B) _bg=yes ;;
        -P) pidfile=$2; shift ;;
        *) confs="$confs $1" ;;
    esac
    shift
done
for c in $confs; do
    case "$c" in *.conf) ;; *) continue ;; esac
''' + JOIN_BRIDGE + r'''done
if [ "$_bg" = yes ]; then
    ( ''' + DAEMON_SLEEP + r''' ) &
    [ -n "$pidfile" ] && printf '%s\n' "$!" > "$pidfile"
    exit 0
fi
[ -n "$pidfile" ] && printf '%s\n' "$$" > "$pidfile"
''' + DAEMON_SLEEP + r'''
'''

# v5hostapd.sh owns hostapd's pidfile and forwards its output to v5logd; the
# BSS joins its bridge before the pidfile is published, which is what makes the
# "a BSS that started but never joined" case a deliberate venue setting
# (V5_STUB_NO_JOIN) rather than a race.
WRAPPER_STUB = r'''#!/bin/sh
printf 'v5hostapd\t%s\n' "$*" >> "$V5_EVENTS"
pidfile=
while [ $# -gt 0 ]; do
    case "$1" in
        --pidfile) pidfile=$2; shift ;;
        --src) shift ;;
        --) shift; break ;;
    esac
    shift
done
"$@" &
child=$!
for c in "$@"; do
    case "$c" in *.conf) ;; *) continue ;; esac
''' + JOIN_BRIDGE + r'''done
[ -n "$pidfile" ] && printf '%s\n' "$child" > "$pidfile"
exit 0
'''

DHCP_STUB = r'''#!/bin/sh
printf 'v5dhcp\t%s\n' "$*" >> "$V5_EVENTS"
action=$1; shift
out=
prev=
for a in "$@"; do
    [ "$prev" = --out ] && out=$a
    prev=$a
done
case "$action" in
    apply)
        [ -n "$out" ] && printf '# rendered by the venue\n' > "$out" 2>/dev/null
        ;;
    test)
        printf '{"conformant":true}\n'
        ;;
esac
exit 0
'''

NFT_STUB = r'''#!/bin/sh
printf 'v5nft\t%s\n' "$*" >> "$V5_EVENTS"
[ "${V5_STUB_NFT_REFUSE_OVERLAY:-0}" = 1 ] || exit 0
case " $* " in
    *" --portmap "*) exit 0 ;;
esac
exit 1
'''


# The venue's entropy source: a known stream, so a test can say what the box's
# own RNG yields without a passphrase literal in the tree.
URANDOM = b"abcdefghijklmnopqrstuvwxyz0123456789" * 32


def mac(last: str = "01") -> str:
    """A locally-administered address, assembled so the tree holds no literal.

    tools/check/leak_check.py reads a six-octet literal as a committed MAC.
    """
    return ":".join(["02"] + ["00"] * 4 + [last])


def bumped(base: str, delta: int) -> str:
    """`base` with its last octet moved by `delta` - what the scripts derive."""
    prefix, _, last = base.rpartition(":")
    return "%s:%02x" % (prefix, (int(last, 16) + delta) % 256)


def reading(path: Path) -> dict[str, list[str]]:
    """A hostapd config as key -> values in file order (hostapd's own shape)."""
    values: dict[str, list[str]] = {}
    if not path.is_file():
        return values
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        values.setdefault(key, []).append(value)
    return values


def leases(path: Path) -> dict[str, str]:
    """A udhcpd config: `option dns a b` and `start 192.0.2.10` alike."""
    fields: dict[str, str] = {}
    if not path.is_file():
        return fields
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key, _, value = line.partition(" ")
        if key == "option":
            word, _, rest = value.partition(" ")
            key, value = "option " + word, rest
        fields[key] = value.strip()
    return fields


def verdict(log: str) -> dict[str, str]:
    """The `lan: verified|deviations` line, as the facts an operator reads."""
    for line in log.splitlines():
        start = line.find("br-lan=")
        if start < 0 or not ("lan: verified" in line or "lan: deviations" in line):
            continue
        facts = dict(pair.split("=", 1) for pair in line[start:].split())
        facts["verdict"] = "verified" if "lan: verified" in line else "deviations"
        return facts
    return {}


class Venue:
    """A device filesystem under mkdtemp, with stubs where the tools are.

    `stage()` is the one place a device path is moved: it rewrites the leading
    roots on the way in and refuses a script that still names one outside a
    comment, so a new hard-coded path in a boot script fails this module's
    venue instead of touching the host it runs on.
    """

    def __init__(self, tag: str) -> None:
        if not (exec_runs_scripts() and path_stub_shadows()):
            raise unittest.SkipTest(why_not() + ": the LAN scripts exec their tools")
        self.root = Path(tempfile.mkdtemp(prefix="v5lan-%s-" % tag))
        self.event_log = self.root / "events"
        self.log = self.root / "boot.log"
        self.event_log.write_text("", encoding="utf-8")
        for rel in ("bin", "sys/class/net", "proc/sys/net/ipv4", "run/v5",
                    "data/v5/run", "data/v5/logs", "data/v5/secrets", "etc/v5/net",
                    "etc/v5/wifi", "etc/rc.d", "etc/init.d", "dev", "usr/sbin"):
            (self.root / rel).mkdir(parents=True, exist_ok=True)
        (self.root / "proc/modules").write_text("mt7996e 1 0 - Live 0x0\n", encoding="utf-8")
        # The device's entropy source and console, as files: /dev/null stays
        # the host's, because every log line redirects into it.
        (self.root / "dev/urandom").write_bytes(URANDOM)
        (self.root / "dev/console").write_text("", encoding="utf-8")
        self._stubs()

    # -- building the venue --------------------------------------------------

    def device(self, path: str) -> Path:
        """Where a device path lives in the venue."""
        return self.root / path.lstrip("/")

    def stub(self, name: str, body: str, where: str = "bin") -> Path:
        path = self.device(where) / name
        path.write_text(body, encoding="utf-8", newline="\n")
        path.chmod(0o755)
        return path

    def recorder(self, name: str, where: str = "bin") -> Path:
        """A tool that only records that it was called - and must not be."""
        return self.stub(name, "#!/bin/sh\nprintf '%s\\t%s\\n' '" + name +
                         "' \"$*\" >> \"$V5_EVENTS\"\nexit 0\n", where)

    def _stubs(self) -> None:
        self.stub("ip", IP_STUB)
        self.stub("brctl", BRCTL_STUB)
        self.stub("flock", FLOCK_STUB)
        self.stub("sleep", SLEEP_STUB)
        self.stub("timeout", TIMEOUT_STUB)
        self.stub("udhcpd", UDHCPD_STUB)
        self.stub("date", "#!/bin/sh\nprintf '00:00:00\\n'\n")
        for name in ("modprobe", "pgrep", "pidof", "iptables", "nft", "iw",
                     "mount", "hostname", "uname", "mdev"):
            self.recorder(name)

    def stage(self, source: Path, device_path: str, mode: int = 0o755) -> Path:
        text = source.read_text(encoding="utf-8")
        marked = ROOTED.sub(lambda match: "\x01" + match.group(0), text)
        staged = marked.replace("\x01", str(self.root))
        left = [line for line in staged.splitlines()
                if not line.lstrip().startswith("#")
                and ROOTED.search(line.replace(str(self.root), "@v5"))]
        if left:
            raise AssertionError(
                "the venue does not know the device roots in %s: %s - name it in "
                "ROOTED, or the script reads and writes the host" % (source.name, left[0]))
        target = self.device(device_path)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(staged, encoding="utf-8", newline="\n")
        target.chmod(mode)
        return target

    def env(self, **extra: str | None) -> dict[str, str]:
        env = dict(os.environ)
        env["PATH"] = str(self.device("bin")) + os.pathsep + env.get("PATH", "/usr/bin:/bin")
        env["V5_EVENTS"] = str(self.event_log)
        env["V5_SYS"] = str(self.device("sys"))
        env["V5_LOG"] = str(self.log)
        for key, value in extra.items():
            if value is not None:
                env[key] = value
        return env

    def run(self, script: Path, **extra: str | None) -> subprocess.CompletedProcess:
        return subprocess.run([SH, str(script)], env=self.env(**extra),
                              capture_output=True, text=True, cwd=str(self.root), timeout=60)

    # -- reading what happened ----------------------------------------------

    def events(self) -> list[tuple[str, str]]:
        """(tool, argv) per recorded call, in order."""
        out = []
        for line in (self.event_log.read_text(encoding="utf-8")
                     if self.event_log.is_file() else "").splitlines():
            name, _, argv = line.partition("\t")
            out.append((name, argv))
        return out

    def calls(self, tool: str) -> list[str]:
        return [argv for name, argv in self.events() if name == tool]

    def called(self, tool: str, fragment: str = "") -> bool:
        return any(fragment in argv for argv in self.calls(tool))

    def log_text(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.is_file() else ""

    def conf(self, name: str) -> dict[str, list[str]]:
        return reading(self.device("data/v5/run") / name)

    def close(self) -> None:
        """Stop the stub daemons this venue started, then drop the tree."""
        for pidfile in list(self.root.glob("data/v5/run/*.pid")) + list(
                self.root.glob("run/v5/*.pid")):
            try:
                pid = int(pidfile.read_text(encoding="utf-8").split()[0])
            except (OSError, ValueError, IndexError):
                continue
            if pid <= 1:
                continue
            try:
                # Only our own stand-in daemon: a pid the kernel re-used must
                # not be signalled.
                with open("/proc/%d/cmdline" % pid, "rb") as handle:
                    if b"sleep" not in handle.read():
                        continue
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        shutil.rmtree(self.root, ignore_errors=True)


def netdir(venue: Venue, name: str) -> Path:
    path = venue.device("sys/class/net/%s" % name)
    path.mkdir(parents=True, exist_ok=True)
    return path


def lan_layout(venue: Venue, *, bridge: bool = True, bridge_mac: str | None = None,
              member: bool = True, port_addr: str = "", br_addr: str = "192.168.9.1/24",
              netid: bool = True, netid_mac: str | None = None, carrier: str = "1",
              data_root: bool = True, resolv: str | None = None,
              bearer_dns: str | None = None, dhcp: bool = True) -> None:
    """S35lan's box: a verified LAN by default, one deviation per keyword."""
    netid_mac = netid_mac or mac("01")
    if bridge:
        br = netdir(venue, "br-lan")
        (br / "address").write_text((bridge_mac or netid_mac) + "\n", encoding="utf-8")
        (br / "inet").write_text((br_addr + "\n") if br_addr else "", encoding="utf-8")
        (br / "brif").mkdir(exist_ok=True)
        if member:
            (br / "brif/eth0").write_text("", encoding="utf-8")
    if netid:
        venue.device("run/v5/netid.env").write_text("LAN_MAC=" + netid_mac + "\n",
                                                   encoding="utf-8")
    port = netdir(venue, "eth0")
    (port / "address").write_text(mac("0a") + "\n", encoding="utf-8")
    (port / "carrier").write_text(carrier + "\n", encoding="utf-8")
    (port / "inet").write_text(port_addr + ("\n" if port_addr else ""), encoding="utf-8")
    wan = netdir(venue, "eth1")
    (wan / "carrier").write_text("0\n", encoding="utf-8")
    if not data_root:
        shutil.rmtree(venue.device("data/v5"))
        venue.device("data/v5").write_text("", encoding="utf-8")
    if resolv is not None:
        venue.device("etc/resolv.conf").write_text(resolv, encoding="utf-8")
    if bearer_dns:
        venue.device("data/v5/logs/modem-up.log").write_text(
            "modem: up dns=" + bearer_dns + "\n", encoding="utf-8")
    venue.device("etc/v5/net/nft.json").write_text("{}\n", encoding="utf-8")
    venue.device("etc/v5/net/dhcp.json").write_text("{}\n", encoding="utf-8")
    for template in TEMPLATES.glob("*.conf"):
        shutil.copyfile(template, venue.device("etc/v5/wifi") / template.name)
    venue.stub("v5nft", NFT_STUB, "usr/sbin")
    venue.recorder("nft", "usr/sbin")
    if dhcp:
        venue.stub("v5dhcp", DHCP_STUB, "usr/sbin")
        venue.recorder("dnsmasq", "usr/sbin")
    venue.recorder("v5wifi-bringup.sh", "usr/sbin")


def wifi_layout(venue: Venue, *, ap: bool = True, mlo: bool = True, netdev: bool = True,
                guest_bridge: bool = True, wrapper: bool = True) -> None:
    """v5wifi-bringup's box: both radios, the guest bridge, the image's tools."""
    if ap:
        wlan0 = netdir(venue, "wlan0")
        (wlan0 / "address").write_text(mac("10") + "\n", encoding="utf-8")
        (wlan0 / "carrier").write_text("1\n", encoding="utf-8")
    br = netdir(venue, "br-lan")
    (br / "address").write_text(mac("01") + "\n", encoding="utf-8")
    (br / "brif").mkdir(exist_ok=True)
    if guest_bridge:
        guest = netdir(venue, "br-guest")
        (guest / "address").write_text(mac("02") + "\n", encoding="utf-8")
        (guest / "brif").mkdir(exist_ok=True)
    for template in TEMPLATES.glob("*.conf"):
        shutil.copyfile(template, venue.device("etc/v5/wifi") / template.name)
    if netdev:
        venue.stub("v5wifid", NETDEV_STUB, "usr/sbin")
    venue.recorder("iw", "usr/sbin")
    venue.stub("hostapd", HOSTAPD_STUB, "usr/sbin")
    if mlo:
        venue.stub("hostapd.mlo", HOSTAPD_STUB, "usr/sbin")
    if wrapper:
        venue.stub("v5hostapd.sh", WRAPPER_STUB, "usr/sbin")
    venue.stage(AP_SH, "/usr/sbin/wifi-ap.sh")
    venue.stage(CONFGEN, "/usr/sbin/wifi-runtime-conf.sh")


class VenueTest(unittest.TestCase):
    def lan(self, **kwargs) -> Venue:
        venue = Venue("lan")
        self.addCleanup(venue.close)
        lan_layout(venue, **kwargs)
        return venue

    def wifi(self, **kwargs) -> Venue:
        venue = Venue("wifi")
        self.addCleanup(venue.close)
        wifi_layout(venue, **kwargs)
        return venue

    def run_lan(self, venue: Venue, **extra) -> subprocess.CompletedProcess:
        script = venue.stage(SCRIPT, "/etc/rc.d/S35lan")
        return venue.run(script, **extra)

    def run_wifi(self, venue: Venue, **extra) -> subprocess.CompletedProcess:
        script = venue.stage(WIFI, "/usr/sbin/v5wifi-bringup.sh")
        return venue.run(script, **extra)

    def assertLog(self, venue: Venue, fragment: str) -> None:
        self.assertIn(fragment, venue.log_text())

    def assert_one_loud_failure(self, venue: Venue, fragment: str) -> None:
        """Exactly one FAIL line, and it is the one naming `fragment`."""
        fails = [line for line in venue.log_text().splitlines() if "lan: FAIL" in line]
        self.assertEqual(len(fails), 1, fails)
        self.assertIn(fragment, fails[0])

    def repairs(self, venue: Venue) -> list[str]:
        """The commands that change one of the five bridge facts."""
        out = []
        for tool, argv in venue.events():
            if tool == "brctl" and argv.split()[:1] in (["addbr"], ["addif"]):
                out.append(argv)
            elif tool == "ip" and ("addr flush" in argv or "addr replace" in argv
                                  or "addr add" in argv or "link set eth0 down" in argv
                                  or " address " in " %s " % argv):
                out.append(argv)
        return out


@unittest.skipIf(SH is None, "no POSIX sh on this host")
class S35LanTest(VenueTest):
    """The wired side: five facts to verify, five repairs to make loudly."""

    def test_both_boot_scripts_parse(self) -> None:
        for path in (SCRIPT, WIFI):
            with self.subTest(script=path.name):
                done = subprocess.run([SH, "-n", str(path)], capture_output=True, text=True)
                self.assertEqual(done.returncode, 0, done.stderr)

    def test_a_verified_box_repairs_nothing(self) -> None:
        venue = self.lan()
        done = self.run_lan(venue)
        self.assertEqual(done.returncode, 0, done.stderr)
        facts = verdict(venue.log_text())
        self.assertEqual(facts.get("verdict"), "verified", venue.log_text())
        self.assertEqual(facts.get("netd"), "yes")
        self.assertEqual(self.repairs(venue), [], "a verified box must take no write")

    def test_a_missing_bridge_is_created_before_the_wifi_half_runs(self) -> None:
        venue = self.lan(bridge=False)
        done = self.run_lan(venue)
        self.assertEqual(done.returncode, 0, done.stderr)
        facts = verdict(venue.log_text())
        self.assertEqual(facts.get("br-lan"), "missing")
        self.assertEqual(facts.get("netd"), "no")
        self.assertEqual(venue.calls("brctl")[0], "addbr br-lan")
        # hostapd's bridge= names br-lan, so the bridge has to exist first; and
        # the DHCP renderer names the pool's interface, so the AP comes before it.
        order = [tool for tool, _ in venue.events()]
        self.assertLess(order.index("brctl"), order.index("v5wifi-bringup.sh"))
        self.assertLess(order.index("v5wifi-bringup.sh"), order.index("v5dhcp"))
        # A lost bridge is four deviations, and each one is its own line: a
        # repair nobody can see is a second writer with no log line, and a
        # verdict that says netd=no without naming why cannot be read.
        wrong = [name for name in ("br-lan", "mac", "member", "portaddr", "addr")
                 if facts.get(name) != "ok"]
        self.assertEqual(wrong, ["br-lan", "mac", "member", "addr"], facts)
        fails = [line for line in venue.log_text().splitlines() if "lan: FAIL" in line]
        self.assertEqual(len(fails), len(wrong), fails)
        self.assertTrue(all("(fallback)" in line for line in fails), fails)

    def test_a_wrong_bridge_mac_is_rewritten_to_the_netid_identity(self) -> None:
        venue = self.lan(bridge_mac=mac("7e"))
        self.run_lan(venue)
        facts = verdict(venue.log_text())
        self.assertEqual(facts.get("mac"), "wrong")
        self.assertEqual(facts.get("netd"), "no")
        # The identity S15netid derived is the one the peer cached; a MAC write
        # needs the link down, and both land in one locked window.
        calls = venue.calls("ip")
        self.assertIn("link set br-lan address " + mac("01"), calls)
        self.assertLess(calls.index("link set br-lan down"),
                        calls.index("link set br-lan address " + mac("01")))
        self.assert_one_loud_failure(venue, "is not the netid identity")

    def test_a_missing_netid_identity_is_reported_and_not_invented(self) -> None:
        venue = self.lan(netid=False, bridge_mac=mac("7e"))
        self.run_lan(venue)
        facts = verdict(venue.log_text())
        self.assertEqual(facts.get("mac"), "missing")
        self.assert_one_loud_failure(venue, "carries no LAN_MAC")
        # A MAC taken from a member port is a *new* identity: report, never write.
        self.assertFalse([argv for argv in venue.calls("ip") if " address " in " %s " % argv],
                         "no address may be written without the netid identity")

    def test_a_member_port_holding_an_address_is_flushed_and_never_addressed(self) -> None:
        venue = self.lan(port_addr="192.168.9.1/24")
        self.run_lan(venue)
        facts = verdict(venue.log_text())
        self.assertEqual(facts.get("portaddr"), "wrong")
        self.assertEqual(facts.get("addr"), "ok", "the bridge keeps the LAN address")
        self.assertIn("addr flush dev eth0", venue.calls("ip"))
        self.assert_one_loud_failure(venue, "holds an address")
        self.assertFalse([argv for argv in venue.calls("ip")
                          if argv.startswith("addr add") and argv.endswith("eth0")])

    def test_only_the_lan_port_is_bridged(self) -> None:
        venue = self.lan(member=False)
        self.run_lan(venue)
        self.assertEqual(verdict(venue.log_text()).get("member"), "wrong")
        self.assertEqual(venue.calls("brctl"), ["addif br-lan eth0"])
        self.assert_one_loud_failure(venue, "is not a member")
        self.assertFalse([argv for argv in venue.calls("brctl") if "eth1" in argv],
                         "eth1 is the WAN port and must never join the LAN bridge")
        self.assertIn("eth0:carrier=1", venue.log_text())
        self.assertNotIn("eth1:", venue.log_text(), "the verdict counts the LAN ports only")

    def test_the_lan_address_is_placed_on_the_bridge_only(self) -> None:
        venue = self.lan(br_addr="")
        self.run_lan(venue)
        self.assertEqual(verdict(venue.log_text()).get("addr"), "wrong")
        self.assertIn("addr replace 192.168.9.1/24 dev br-lan", venue.calls("ip"))
        self.assertFalse([argv for argv in venue.calls("ip")
                          if argv.startswith("addr replace") and "br-lan" not in argv])
        self.assert_one_loud_failure(venue, "carries no address, not")

    def test_a_carrier_that_does_not_return_is_repaired_once(self) -> None:
        venue = self.lan(carrier="0")
        done = self.run_lan(venue)
        self.assertEqual(done.returncode, 0, "a LAN fault must not abort the boot")
        self.assertLog(venue, "eth0 carrier 0 after 10s; one reset (fallback)")
        calls = venue.calls("ip")
        self.assertEqual(calls.count("link set eth0 down"), 1, "one reset, not a loop")
        self.assertEqual(calls[calls.index("link set eth0 down") + 1], "link set eth0 up")
        self.assertLog(venue, "eth0 carrier 0 after reset")
        self.assertLog(venue, "lan: FAIL eth0 still has no carrier")

    def test_the_dhcp_renderer_runs_once_and_adds_the_public_resolver(self) -> None:
        bare = self.lan()  # no modem-up.log and no resolv.conf
        self.run_lan(bare)
        fallback = [line.split("=", 1)[1] for line in
                    bare.device("data/v5/dnsmasq.d/upstream.conf").read_text(
                        encoding="utf-8").splitlines() if line.startswith("server=")]
        self.assertEqual(len(fallback), 1, "with no resolver known one server is configured")

        # The bearer's log wins over the system resolver; either way the second
        # server is the one that answers when the bearer is down - the same one
        # a box that knows no resolver at all is given.
        for source, options, first in (
                ("bearer", {"bearer_dns": "203.0.113.53"}, "203.0.113.53"),
                ("resolv.conf", {"resolv": "nameserver 198.51.100.53\n"}, "198.51.100.53")):
            with self.subTest(source=source):
                venue = self.lan(**options)
                done = self.run_lan(venue)
                self.assertEqual(done.returncode, 0, done.stderr)
                servers = [line.split("=", 1)[1] for line in
                           venue.device("data/v5/dnsmasq.d/upstream.conf").read_text(
                               encoding="utf-8").splitlines() if line.startswith("server=")]
                self.assertEqual(servers, [first] + fallback)
                self.assertEqual(
                    len([call for call in venue.calls("v5dhcp") if call.startswith("apply")]),
                    1)
                self.assertEqual(venue.calls("udhcpd"), [], "one DHCP server, never two")
                self.assertLog(venue, "lan: dhcp+dns v4+v6 rendered")

    def test_the_fallback_dhcp_server_lives_on_the_writable_data_root(self) -> None:
        venue = self.lan(dhcp=False, bearer_dns="203.0.113.53")
        self.run_lan(venue)
        fields = leases(venue.device("run/v5/udhcpd.conf"))
        self.assertEqual(fields.get("interface"), "br-lan")
        self.assertTrue(fields.get("lease_file", "").startswith(
            str(venue.device("data/v5/run"))), "leases outlive a reboot")
        self.assertEqual(fields.get("option dns", "").split(), ["203.0.113.53", "223.5.5.5"])
        router = fields.get("option router", "")
        self.assertEqual(fields.get("start", "").rsplit(".", 1)[0], router.rsplit(".", 1)[0])
        self.assertEqual(fields.get("end", "").rsplit(".", 1)[0], router.rsplit(".", 1)[0])

        tight = self.lan(dhcp=False, data_root=False)
        self.run_lan(tight)
        self.assertLog(tight, "lan: /data not writable, leases stay in")
        self.assertIn("lease_file " + str(tight.device("run/v5")),
                      tight.device("run/v5/udhcpd.conf").read_text(encoding="utf-8"))

    def test_the_fallback_dhcp_server_is_stopped_by_the_pid_it_wrote(self) -> None:
        venue = self.lan(dhcp=False)
        self.run_lan(venue)
        pidfile = venue.device("run/v5/udhcpd.pid")
        self.assertTrue(pidfile.is_file(), "the child's pid is recorded")
        pid = pidfile.read_text(encoding="utf-8").strip()
        self.assertLog(venue, "(pid %s)" % pid)
        # A re-run must stop the server it started, and nothing else: BusyBox
        # udhcpd's pidfile path is compile-time, so -f plus $! is the identity.
        self.assertFalse(venue.called("pgrep"), "process identity is the child we started")
        self.assertFalse(venue.called("pidof"), "process identity is the child we started")
        previous = subprocess.Popen([shutil.which("sleep") or "/bin/sleep", "30"])
        self.addCleanup(previous.kill)
        pidfile.write_text("%d\n" % previous.pid, encoding="utf-8")
        self.run_lan(venue)
        self.assertEqual(previous.wait(timeout=10), -signal.SIGTERM,
                         "the pid in the pidfile is the one that is stopped")
        self.assertEqual(len(venue.calls("udhcpd")), 2, "the re-run starts its own server")
        self.assertLog(venue, "lan: dhcp fallback udhcpd on br-lan")

    def test_the_ruleset_is_one_renderer_run_and_no_raw_rule(self) -> None:
        venue = self.lan()
        self.run_lan(venue)
        applies = [argv for argv in venue.calls("v5nft") if argv.startswith("apply")]
        self.assertEqual(len(applies), 1)
        self.assertIn("--nft " + str(venue.device("usr/sbin/nft")), applies[0])
        self.assertEqual(venue.calls("nft"), [], "the renderer installs; nothing adds a rule")
        self.assertEqual(venue.calls("iptables"), [])
        self.assertLog(venue, "nft applied")

    def test_a_refused_operator_overlay_still_applies_the_tracked_model(self) -> None:
        venue = self.lan()
        done = self.run_lan(venue, V5_STUB_NFT_REFUSE_OVERLAY="1")
        self.assertEqual(done.returncode, 0, done.stderr)
        applies = [argv for argv in venue.calls("v5nft") if argv.startswith("apply")]
        self.assertEqual(len(applies), 2, "a refused overlay is retried without it")
        self.assertEqual(applies[1].split()[-1], "--portmap")
        self.assertLog(venue, "lan: FAIL operator overlay refused")
        # A failed apply installs nothing and an absent table is an open box.
        self.assertLog(venue, "applied the tracked model without it")


@unittest.skipIf(SH is None, "no POSIX sh on this host")
class WifiBringupTest(VenueTest):
    """The WiFi half: netdevs from the source tool, the MLD, and the guest BSS.

    The healthy box is booted once, in `setUpClass`, and read by every test that
    asks what a good boot leaves behind; a test that needs a different box
    builds its own, so each deviation still starts from a fresh venue.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.box = Venue("wifi")
        cls.addClassCleanup(cls.box.close)
        wifi_layout(cls.box)
        cls.boot = cls.box.run(cls.box.stage(WIFI, "/usr/sbin/v5wifi-bringup.sh"))

    def test_the_healthy_box_brings_up_both_bands_and_the_guest(self) -> None:
        self.assertEqual(self.boot.returncode, 0, self.boot.stderr)
        self.assertLog(self.box, "wifi: MLD up")
        self.assertLog(self.box, "wifi: guest BSS up on ap-guest")
        self.assertLog(self.box, "wifi: done ap=ap-mld0 guest=yes")

    def test_every_netdev_is_created_by_the_source_tool(self) -> None:
        venue = self.box
        creates = [argv for argv in venue.calls("v5wifid") if "interface add" in argv]
        self.assertEqual([argv.split()[4] for argv in creates], ["ap-mld0", "ap-guest"])
        self.assertEqual(venue.calls("iw"), [], "no vendor tool may be callable")
        # The image's own hostapd and runtime-config generator, not a staged tree.
        starts = venue.calls("v5hostapd")
        self.assertEqual(len(starts), 2, starts)
        self.assertIn(str(venue.device("usr/sbin/hostapd")), starts[0])
        self.assertNotIn("/stage", venue.event_log.read_text(encoding="utf-8"),
                         "nothing may be read from the /data staging tree")
        self.assert_verdict_names_a_member(venue, "ap-mld0")

    def assert_verdict_names_a_member(self, venue: Venue, expected: str) -> None:
        """The verdict names a netdev that exists *and* joined the LAN bridge."""
        line = [row for row in venue.log_text().splitlines() if "wifi: done ap=" in row][-1]
        named = line.split("ap=", 1)[1].split()[0]
        self.assertEqual(named, expected)
        self.assertTrue(venue.device("sys/class/net/%s" % named).is_dir())
        self.assertTrue(venue.device("sys/class/net/br-lan/brif/%s" % named).exists())

    def test_a_missing_source_tool_leaves_the_ap_down(self) -> None:
        venue = self.wifi(ap=False, netdev=False)
        done = self.run_wifi(venue)
        self.assertEqual(done.returncode, 0, "a WiFi fault must not cost the boot")
        self.assertLog(venue, "the AP cannot be created")
        self.assertLog(venue, "did not appear after 20s; AP stays down")
        self.assertLog(venue, "guest: FAIL")
        self.assertEqual([argv for argv in venue.events() if "interface add" in argv[1]], [])
        self.assertEqual(venue.calls("iw"), [], "the vendor tool is not a fallback")
        self.assertLog(venue, "wifi: done ap=down guest=no")

    def test_the_second_band_gets_its_own_address_and_a_bounded_start(self) -> None:
        venue = self.wifi(mlo=False)
        done = self.run_wifi(venue)
        self.assertEqual(done.returncode, 0, done.stderr)
        creates = [argv for argv in venue.calls("v5wifid") if "interface add" in argv]
        self.assertEqual([argv.split()[4] for argv in creates], ["wlan1", "ap-guest"])
        self.assertLog(venue, "wlan1 address " + bumped(mac("10"), 1) + " (locked window)")
        # mac80211 refuses two AP interfaces with one address (-ENOTUNIQ).
        self.assertIn("link set wlan1 address " + bumped(mac("10"), 1), venue.calls("ip"))
        # Every external start carries a finite timeout, so a hung hostapd
        # cannot hold the boot.
        bounds = [argv.split()[0] for argv in venue.calls("timeout")]
        self.assertTrue(bounds, "the AP start runs under a timeout")
        for bound in bounds:
            self.assertTrue(bound.isdigit() and 0 < int(bound) <= 60, bound)
        self.assertLog(venue, "ap up on wlan1 (5 GHz)")
        self.assert_verdict_names_a_member(venue, "wlan0")

    def test_both_bands_share_one_ssid_and_the_guest_has_its_own(self) -> None:
        venue = self.box
        two = venue.conf("hostapd-2g.conf")
        five = venue.conf("hostapd-5g.conf")
        guest = venue.conf("hostapd-guest.conf")
        self.assertTrue(two.get("ssid") and five.get("ssid"), "both bands beacon")
        self.assertEqual(two["ssid"], five["ssid"], "one network, two bands")
        self.assertNotEqual(guest.get("ssid"), two["ssid"])
        self.assertEqual(two.get("interface"), ["ap-mld0"])
        self.assertEqual(five.get("interface"), ["ap-mld0"])

    def test_the_passphrase_is_generated_on_data_and_read_from_the_file(self) -> None:
        venue = self.box
        # The venue's entropy source is a known stream, so the key is the one
        # this box's own source yields - not a value that could live in the
        # script or in a tracked template.
        want = "".join(chr(byte) for byte in URANDOM if chr(byte).isalnum())[:16]
        key_file = venue.device("data/v5/secrets/wifi_psk")
        key = key_file.read_text(encoding="utf-8").strip()
        self.assertEqual(key, want)
        self.assertEqual(key_file.stat().st_mode & 0o777, 0o600)
        rendered = venue.conf("hostapd-2g.conf")
        self.assertEqual(rendered.get("wpa_passphrase"), [key])
        self.assertEqual(venue.device("data/v5/run/hostapd-2g.conf").stat().st_mode & 0o777,
                         0o600)
        guest = venue.device("data/v5/secrets/wifi_guest_psk")
        self.assertEqual(guest.stat().st_mode & 0o777, 0o600)
        self.assertTrue(guest.read_text(encoding="utf-8").strip())


    def test_the_guest_bss_is_its_own_hostapd_on_its_own_bridge(self) -> None:
        venue = self.box
        starts = [argv for argv in venue.calls("v5hostapd") if "--src hostapd-guest" in argv]
        self.assertEqual(len(starts), 1, "one process, not a third link of the MLD")
        self.assertIn("hostapd-guest.pid", starts[0])
        self.assertIn(str(venue.device("data/v5/run/hostapd-guest.conf")), starts[0])
        guest = venue.conf("hostapd-guest.conf")
        self.assertEqual(guest.get("bridge"), ["br-guest"])
        self.assertEqual(guest.get("interface"), ["ap-guest"])
        # No MLD keys: guest traffic must not share the LAN AP's association state.
        self.assertFalse([key for key in guest if key.startswith("mld")])

    def test_the_lan_profile_stays_on_the_lan_bridge(self) -> None:
        venue = self.box
        for band in ("hostapd-2g.conf", "hostapd-5g.conf"):
            with self.subTest(band=band):
                self.assertEqual(venue.conf(band).get("bridge"), ["br-lan"],
                                 "one bridge= line, and it is the LAN's")

    def test_the_guest_vif_has_its_own_address(self) -> None:
        venue = self.box
        want = bumped(mac("10"), 2)
        self.assertLog(venue, "ap-guest (" + want)
        self.assertEqual(venue.device("sys/class/net/ap-guest/address").read_text(
            encoding="utf-8").strip(), want)
        self.assertEqual(venue.calls("v5wifid")[-1],
                         "phy phy0 interface add ap-guest type __ap addr " + want)

    def test_a_missing_guest_bridge_is_reported_and_not_created(self) -> None:
        venue = self.wifi(guest_bridge=False)
        self.run_wifi(venue)
        self.assertLog(venue, "guest: FAIL br-guest is missing")
        self.assertFalse([argv for argv in venue.calls("brctl") if "br-guest" in argv],
                         "the model owns br-guest; this script only watches it")
        self.assertFalse([argv for argv in venue.calls("v5hostapd") if "guest" in argv])
        self.assertLog(venue, "wifi: done ap=ap-mld0 guest=no")

    def test_a_bss_that_never_joins_its_bridge_is_reported(self) -> None:
        venue = self.wifi()
        self.run_wifi(venue, V5_STUB_NO_JOIN="ap-guest")
        self.assertLog(venue, "guest: FAIL ap-guest did not join br-guest")
        self.assertLog(venue, "wifi: done ap=ap-mld0 guest=no")

    def test_the_guest_vif_is_created_before_its_hostapd_starts(self) -> None:
        marks = [argv for name, argv in self.box.events()
                 if (name == "v5wifid" and " add ap-guest " in " %s " % argv)
                 or (name == "v5hostapd" and "hostapd-guest.pid" in argv)]
        self.assertEqual(len(marks), 2, marks)
        self.assertIn("interface add", marks[0])
        self.assertIn("hostapd-guest.pid", marks[1])


@unittest.skipIf(SH is None, "no POSIX sh on this host")
class BootChainTest(VenueTest):
    """The scripts the image boots, and the one it must not."""

    def test_the_script_set_and_order_are_what_the_wiring_needs(self) -> None:
        names = sorted(path.name for path in RC.glob("S*"))
        self.assertEqual(names, [
            "S05v5logd", "S06v5pmic", "S08v5reset", "S15netid", "S16netd", "S18usb", "S20wifi",
            "S30modem", "S35lan", "S36wan", "S40ssh", "S45v5irq", "S98v5boot",
        ])
        # S16netd owns br-lan and its address: after the identity it resolves
        # from netid.env, before the SSH that binds it, and ahead of S35lan,
        # whose repairs are the fallback.
        self.assertLess(names.index("S15netid"), names.index("S16netd"))
        self.assertLess(names.index("S16netd"), names.index("S40ssh"))
        self.assertLess(names.index("S16netd"), names.index("S35lan"))

    def test_netd_is_the_only_writer_of_the_wired_facts(self) -> None:
        venue = Venue("netd")
        self.addCleanup(venue.close)
        config = venue.device("etc/v5/net/net.json")
        config.write_text("{}\n", encoding="utf-8")
        netid = venue.device("run/v5/netid.env")
        netid.write_text("LAN_MAC=" + mac("01") + "\n", encoding="utf-8")
        br = netdir(venue, "br-lan")
        (br / "brif").mkdir(exist_ok=True)
        (br / "inet").write_text("192.168.9.1/24\n", encoding="utf-8")
        venue.stub("v5netd",
                   "#!/bin/sh\nprintf 'v5netd\\t%s\\n' \"$*\" >> \"$V5_EVENTS\"\n"
                   "printf '{\"converged\":true,\"residual_ops\":0,\"ops_last_ok\":6,"
                   "\"ops_last_attempted\":6,\"ops_last_failed\":0}\\n'\nexit 0\n", "usr/sbin")
        script = venue.stage(NETD, "/etc/rc.d/S16netd")
        done = venue.run(script,
                         V5_NETD=str(venue.device("usr/sbin/v5netd")),
                         V5_NETD_CONFIG=str(config), V5_NETID=str(netid))
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(venue.calls("v5netd"),
                         ["apply --config %s --netid %s" % (config, netid)])
        self.assertEqual(venue.calls("brctl"), [], "the netlink writer needs no shell-out")
        self.assertLog(venue, "netd: apply converged=true")

    def test_a_retired_boot_script_does_not_survive_the_image(self) -> None:
        sys.path.insert(0, str(REPO / "tools" / "build"))
        import rootfs_release  # noqa: PLC0415 - the build's own staging code

        venue = Venue("overlay")
        self.addCleanup(venue.close)
        # An older base image still carries them; the tracked tree does not.
        for stale in ("S06v5super", "S10network"):
            self.assertFalse((RC / stale).exists(), "%s is tracked again" % stale)
            (venue.device("etc/rc.d") / stale).write_text("#!/bin/sh\n", encoding="utf-8")
        rootfs_release.overlay_files(venue.device("/"), REPO)
        self.assertFalse((venue.device("etc/rc.d") / "S10network").exists())
        self.assertFalse((venue.device("etc/rc.d") / "S06v5super").exists())
        lan = venue.device("etc/rc.d/S35lan")
        self.assertTrue(lan.is_file(), "the wired side is staged")
        self.assertEqual(lan.stat().st_mode & 0o111, 0o111, "and it is executable")

    def test_every_script_is_executable_and_lf_only(self) -> None:
        for path in RC.glob("S*"):
            with self.subTest(script=path.name):
                self.assertEqual(path.stat().st_mode & 0o111, 0o111, "rcS execs S*")
                self.assertNotIn(b"\r\n", path.read_bytes(),
                                 "a CRLF script is a shebang the kernel cannot read")
                self.assertTrue(path.read_text(encoding="utf-8").startswith("#!/bin/sh"))


@unittest.skipIf(SH is None, "no POSIX sh on this host")
class RcsDefersToLanTest(VenueTest):
    """rcS: the fallback it skips, and the service loop it runs instead."""

    def rcs_venue(self, scripts: dict[str, str], modes: dict[str, int] | None = None) -> Venue:
        venue = Venue("rcs")
        self.addCleanup(venue.close)
        # rcS picks the log the boot will use; it is the one to read back.
        venue.log = venue.device("data/v5/logs/boot.log")
        venue.device("etc/v5/profile").write_text("v5-gateway\n", encoding="utf-8")
        venue.device("etc/hostname").write_text("v5-lg6151m\n", encoding="utf-8")
        for dev, carrier in (("eth0", "1"), ("eth1", "0")):
            (netdir(venue, dev) / "carrier").write_text(carrier + "\n", encoding="utf-8")
        for name, body in scripts.items():
            path = venue.device("etc/rc.d") / name
            path.write_text("#!/bin/sh\n" + body + "\n", encoding="utf-8", newline="\n")
            path.chmod((modes or {}).get(name, 0o755))
        return venue

    def test_the_fallback_is_skipped_when_the_lan_stack_exists(self) -> None:
        venue = self.rcs_venue({"S35lan": "printf 'S35lan\\trun\\n' >> \"$V5_EVENTS\""})
        done = venue.run(venue.stage(RCS, "/etc/init.d/rcS"))
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertLog(venue, "rcS: LAN address owned by S35lan, fallback skipped")
        self.assertFalse([argv for argv in venue.calls("ip") if "addr add" in argv],
                         "an address on a member port is the alpha.10 defect")
        self.assertIn("S35lan\trun", venue.event_log.read_text(encoding="utf-8"))

    def test_the_fallback_claims_the_address_on_a_carrying_port(self) -> None:
        venue = self.rcs_venue({})
        done = venue.run(venue.stage(RCS, "/etc/init.d/rcS"))
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("addr add 192.168.9.1/24 dev eth0", venue.calls("ip"))
        self.assertLog(venue, "rcS: claiming 192.168.9.1/24 on eth0")
        self.assertFalse([argv for argv in venue.calls("ip") if argv.endswith("eth1")],
                         "the dead port is never given the management address")

    def test_the_service_loop_runs_in_name_order_and_survives_a_failure(self) -> None:
        venue = self.rcs_venue(
            {
                "S10first": "printf 'S10first\\trun\\n' >> \"$V5_EVENTS\"",
                "S20second": "printf 'S20second\\trun\\n' >> \"$V5_EVENTS\"",
                "S30skip.disabled": "printf 'S30skip\\trun\\n' >> \"$V5_EVENTS\"",
                "S40fails": "exit 3",
                "S50last": "printf 'S50last\\trun\\n' >> \"$V5_EVENTS\"",
            },
            modes={"S20second": 0o644},
        )
        done = venue.run(venue.stage(RCS, "/etc/init.d/rcS"))
        self.assertEqual(done.returncode, 0, done.stderr)
        ran = [line.split("\t")[0] for line in
               venue.event_log.read_text(encoding="utf-8").splitlines()]
        ran = [name for name in ran if name.startswith("S")]
        self.assertEqual(ran, ["S10first", "S20second", "S50last"],
                         "name order; a .disabled script is skipped")
        self.assertLog(venue, "rcS: skip S30skip.disabled")
        self.assertLog(venue, "rcS: S40fails exited 3")
        self.assertLog(venue, "rcS: done")
        self.assertIn("V5_ROOTFS_READY", venue.device("dev/console").read_text(
            encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
