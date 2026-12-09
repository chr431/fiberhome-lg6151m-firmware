"""Behavioural tests for rootfs/etc/rc.d/S15netid (stable wired-link identity).

The script is run for real against a fake sysfs tree: ip and sha256sum are
shell functions defined before the script is sourced, so no device and no
privilege are involved. The digest itself is stubbed - this workstation has no
sha256sum - so these tests prove the plumbing, the six-octet formatting and the
refusal paths; the real derivation was measured on the board 2026-11-13 and its
values are in _local/evidence/2026-11-13-wired-lan-wan/03-rehearsal.md.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S15netid"
SH = shutil.which("sh")

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _shell_venue import path_stub_shadows, why_not  # noqa: E402

STUBS = r'''
# --- host stubs: no device, no privilege -----------------------------------
ip() {
    _all="$*"
    case "$1" in
        link)
            [ "$2" = set ] || { echo "unhandled: $_all" >> "$SYS/.ip.log"; return 1; }
            shift 2
            _dev=$1; shift
            while [ $# -gt 0 ]; do
                case "$1" in
                    down) echo down > "$SYS/class/net/$_dev/operstate" ;;
                    up)   echo up > "$SYS/class/net/$_dev/operstate" ;;
                    address) printf '%s\n' "$2" > "$SYS/class/net/$_dev/address"; shift ;;
                    mtu) printf '%s\n' "$2" > "$SYS/class/net/$_dev/mtu"; shift ;;
                esac
                shift
            done
            ;;
        addr)
            shift
            case "$1" in
                flush) echo "" > "$SYS/class/net/$3/inet" ;;
                replace) printf '%s\n' "$2" > "$SYS/class/net/$4/inet" ;;
            esac
            ;;
        route)
            shift
            printf '%s\n' "$*" >> "$SYS/.routes"
            ;;
        -4)
            if [ "$3" = show ] && [ -s "$SYS/class/net/$4/inet" ]; then
                printf '    inet %s scope global %s\n' "$(cat "$SYS/class/net/$4/inet")" "$4"
            fi
            ;;
    esac
    printf '%s\n' "$_all" >> "$SYS/.ip.log"
    return 0
}

brctl() {
    printf '%s\n' "$*" >> "$SYS/.brctl.log"
    if [ "$1" = show ]; then
        cat "$SYS/.brctl.show" 2>/dev/null
    fi
    return 0
}

udhcpc() {
    printf '%s\n' "$*" >> "$SYS/.udhcpc.log"
    return 1
}

# 40 deterministic hex chars derived from the input, standing in for sha256sum.
sha256sum() {
    awk '{
        s = 0
        for (i = 1; i <= length($0); i++) s = (s * 31 + index("0123456789abcdefxyz", substr($0, i, 1))) % 4294967296
        printf "%08x%08x%08x%08x%08x  -\n", s, s * 2 + 7, s * 3 + 11, s * 5 + 13, s * 7 + 17
    }'
}
'''

# The names a second writer or a vendor bring-up would use, first in PATH: a
# call - direct, or through the `timeout` a later line might wrap it in -
# executes the stub and leaves a line. ADR-0007 keeps the identity script to
# ip(8) only, and ADR-0012 keeps vendor userspace out of the image.
FORBIDDEN = r'''#!/bin/sh
printf '%s %s\n' "${0##*/}" "$*" >> "$SYS/.forbidden"
exit 0
'''


def mac(*octets: str) -> str:
    """Build an address at run time: a literal one would trip leak_check."""
    return ":".join(octets)


KERNEL = {"eth0": mac("0e", "20", "c1", "18", "37", "a2"),
          "eth1": mac("42", "8e", "7b", "60", "70", "55")}


def msys(path: Path) -> str:
    """Absolute forward-slash form: the sh that runs the script understands
    D:/a/b, and a backslash would be read as an escape."""
    return Path(path).resolve().as_posix()


class NetidHarness:
    def __init__(self, tmp: Path, serial=True, macs_conf=None, kernel_macs=None) -> None:
        self.root = tmp
        self.sys = tmp / "sys"
        net = self.sys / "class" / "net"
        if kernel_macs is None:
            kernel_macs = dict(KERNEL)
        for dev, mac in kernel_macs.items():
            (net / dev).mkdir(parents=True)
            (net / dev / "address").write_text(mac + "\n", encoding="utf-8")
            (net / dev / "operstate").write_text("down\n", encoding="utf-8")
        # "mmc0:0001" is illegal on Windows, so the serial file is named
        # directly instead of recreating the sysfs path.
        self.serial = tmp / "serial"
        if serial is not None and serial is not True:
            self.serial.write_text(serial + "\n", encoding="utf-8")
        elif serial is True:
            self.serial.write_text("0xc2f882b2\n", encoding="utf-8")
        self.data = tmp / "data"
        (self.data / "v5" / "etc").mkdir(parents=True)
        if macs_conf is not None:
            (self.data / "v5" / "etc" / "macs.conf").write_text(macs_conf, encoding="utf-8")
        self.run = tmp / "run"
        self.run.mkdir()
        self.log = tmp / "boot.log"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        for tool in ("iptables", "nft", "hostapd", "v5netd"):
            stub = self.bin / tool
            stub.write_text(FORBIDDEN, encoding="utf-8")
            stub.chmod(0o755)
        self.harness = tmp / "harness.sh"
        self.harness.write_text(
            "#!/bin/sh\n" + STUBS + '\n. "' + msys(SCRIPT) + '"\n', encoding="utf-8")

    def run_script(self, extra_env=None):
        env = dict(os.environ)
        env.update({
            "PATH": str(self.bin) + os.pathsep + env.get("PATH", ""),
            "V5_SYSFS": msys(self.sys),
            "V5_DATA": msys(self.data),
            "V5_RUN": msys(self.run),
            "V5_LOG": msys(self.log),
            "V5_SERIAL": msys(self.serial),
        })
        if extra_env:
            env.update(extra_env)
        # cwd stays a native path: Python launches the process, sh only reads
        # the MSYS-style values handed to it in the environment.
        return subprocess.run([SH, msys(self.harness)], capture_output=True,
                              text=True, env=env, cwd=str(self.root), timeout=120)

    def mac(self, dev: str) -> str:
        return (self.sys / "class" / "net" / dev / "address").read_text(encoding="utf-8").strip()

    def netid_env(self) -> dict:
        path = self.run / "netid.env"
        if not path.is_file():
            return {}
        out = {}
        for line in path.read_text(encoding="utf-8").splitlines():
            if "=" in line and not line.startswith("#"):
                k, v = line.split("=", 1)
                out[k] = v
        return out

    def log_text(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.is_file() else ""


@unittest.skipIf(SH is None, "no POSIX sh available")
class S15NetidTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="netid-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_shell_syntax(self) -> None:
        result = subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_derived_macs_are_locally_administered_and_six_octets(self) -> None:
        h = NetidHarness(self.tmp)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        for dev in ("eth0", "eth1"):
            mac = h.mac(dev)
            with self.subTest(dev=dev):
                self.assertRegex(
                    mac, r"^02:[0-9a-f]{2}:[0-9a-f]{2}:[0-9a-f]{2}:[0-9a-f]{2}:[0-9a-f]{2}$")
                self.assertEqual(int(mac[1], 16) % 2, 0, "not a unicast address")
        self.assertNotEqual(h.mac("eth0"), h.mac("eth1"), "the two ports must differ")
        env = h.netid_env()
        self.assertEqual(env["LAN_MAC"], h.mac("eth0"))
        self.assertEqual(env["WAN_MAC"], h.mac("eth1"))
        self.assertEqual(env["SRC"], "derive")
        self.assertIn("netid: eth0 ->", h.log_text())

    def test_guest_bridge_mac_is_derived_and_distinct(self) -> None:
        """The guest bridge's identity (ADR-0022) is derived like the ports' but
        programmed nowhere: br-guest has no interface of its own, so the value
        goes into netid.env for v5netd to resolve from "netid:GUEST_MAC". It
        must not collide with either port."""
        h = NetidHarness(self.tmp)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        env = h.netid_env()
        self.assertIn("GUEST_MAC", env)
        guest = env["GUEST_MAC"]
        self.assertRegex(guest, r"^02:[0-9a-f]{2}:[0-9a-f]{2}:[0-9a-f]{2}:[0-9a-f]{2}:[0-9a-f]{2}$")
        self.assertNotIn(guest, (env["LAN_MAC"], env["WAN_MAC"]))
        self.assertIn("guest=" + guest, h.log_text())

    def test_guest_mac_survives_a_serial_less_boot_as_absent(self) -> None:
        # No serial, no derivation: the bridge keeps the kernel's address and
        # the model's reference stays unresolved, which is a warning, never a
        # conflict (netmodel prints it). Inventing one would be a new identity.
        h = NetidHarness(self.tmp, serial=None)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("GUEST_MAC", h.netid_env())

    def test_same_serial_gives_the_same_macs(self) -> None:
        first = NetidHarness(self.tmp / "a")
        first.run_script()
        second = NetidHarness(self.tmp / "b")
        second.run_script()
        self.assertEqual(first.mac("eth0"), second.mac("eth0"))
        self.assertEqual(first.mac("eth1"), second.mac("eth1"))

    def test_different_serial_gives_different_macs(self) -> None:
        a = NetidHarness(self.tmp / "a", serial="0xc2f882b2")
        a.run_script()
        b = NetidHarness(self.tmp / "b", serial="0xdeadbeef")
        b.run_script()
        self.assertNotEqual(a.mac("eth0"), b.mac("eth0"))

    def test_missing_serial_leaves_the_kernel_macs(self) -> None:
        h = NetidHarness(self.tmp, serial=None)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(h.mac("eth0"), KERNEL["eth0"])
        self.assertEqual(h.mac("eth1"), KERNEL["eth1"])
        env = h.netid_env()
        self.assertEqual(env["SRC"], "none")
        # The file records what actually holds, so the kernel MAC is in it -
        # S35lan then puts that same value on the bridge, which is what the
        # pre-alpha.17 code did as its fallback.
        self.assertEqual(env["LAN_MAC"], KERNEL["eth0"])
        self.assertIn("no eMMC serial", h.log_text())

    def test_macs_conf_wins(self) -> None:
        lan = mac("02", "aa", "bb", "cc", "dd", "01")
        wan = mac("02", "aa", "bb", "cc", "dd", "02")
        h = NetidHarness(self.tmp, macs_conf="LAN_MAC=%s\nWAN_MAC=%s\n" % (lan, wan))
        h.run_script()
        self.assertEqual(h.mac("eth0"), lan)
        self.assertEqual(h.mac("eth1"), wan)
        self.assertEqual(h.netid_env()["SRC"], "conf")

    def test_short_override_is_refused(self) -> None:
        # Five octets is the mistake the first derivation made on 2026-11-13:
        # the tool refused it and the address never changed.
        h = NetidHarness(self.tmp, macs_conf="LAN_MAC=%s\n" % mac("02", "27", "38", "78", "64"))
        h.run_script()
        self.assertEqual(h.mac("eth0"), KERNEL["eth0"])
        self.assertIn("malformed MAC", h.log_text())

    def test_multicast_override_is_refused(self) -> None:
        h = NetidHarness(self.tmp, macs_conf="LAN_MAC=%s\n" % mac("03", "aa", "bb", "cc", "dd", "ee"))
        h.run_script()
        self.assertEqual(h.mac("eth0"), KERNEL["eth0"])
        self.assertIn("malformed MAC", h.log_text())

    def test_never_touches_a_missing_port(self) -> None:
        h = NetidHarness(self.tmp, kernel_macs={"eth0": KERNEL["eth0"]})
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("netid: FAIL eth1 absent", h.log_text())
        self.assertNotIn("WAN_MAC", h.netid_env())

    def test_the_serial_default_follows_the_sysfs_root(self) -> None:
        """The eMMC serial is looked for under $SYS, not at a fixed path.

        `/sys/class/mmc_host/mmc0/mmc0:0001/serial` cannot be recreated by a
        host (the colon), so the venue proves the half that can move: with no
        V5_SERIAL, the path the script reports is the one under the sysfs root
        it was given. On the box that root is /sys, and the file is the
        kernel's eMMC identity - the only stable per-unit value outside /data.
        """
        h = NetidHarness(self.tmp)
        proc = h.run_script({"V5_SERIAL": ""})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn(msys(h.sys) + "/class/mmc_host/mmc0/mmc0:0001/serial", h.log_text())
        self.assertNotIn("GUEST_MAC", h.netid_env(),
                         "no serial, no derived identity: the bridge keeps the kernel's")

    def test_writes_only_the_run_state_file(self) -> None:
        """The script's only writes are the MAC on each port and netid.env.

        macs.conf is the operator's - a registration already bound to an
        address - so appending to it would be a second writer of one file, and
        /data survives a reflash, so a stray write there outlives the image.
        Judged on the tree the run leaves: one file under /run, the operator's
        config byte for byte as it was.
        """
        conf = "LAN_MAC=%s\n" % mac("02", "aa", "bb", "cc", "dd", "01")
        h = NetidHarness(self.tmp, macs_conf=conf)
        before = {path.name: path.read_bytes()
                  for path in (h.data / "v5" / "etc").iterdir()}
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual({path.name for path in h.run.iterdir()}, {"netid.env"},
                         "the run left more than the one run-state file")
        after = {path.name: path.read_bytes()
                 for path in (h.data / "v5" / "etc").iterdir()}
        self.assertEqual(after, before, "the run wrote the operator's config")

    def test_no_second_writer_and_no_vendor_tool_is_run(self) -> None:
        """The only kernel write here is the MAC on the two ports.

        ADR-0007 keeps the identity script to ip(8): a firewall front-end, an
        access point or the netlink daemon started from here would be a second
        writer, and ADR-0012 keeps vendor userspace out of the image. Those
        names sit first in PATH as recording stubs, so a call - through
        `timeout` or direct - leaves a line and the run fails here.
        """
        if not path_stub_shadows():
            self.skipTest(why_not() + ": the venue cannot shadow a PATH tool")
        h = NetidHarness(self.tmp)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertFalse((h.sys / ".forbidden").exists(),
                         "the script ran a second writer or a vendor tool")


class S15NetidContractTest(unittest.TestCase):
    """What the boot chain needs from the script, independent of execution."""

    def setUp(self) -> None:
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_runs_before_the_bridge_and_the_wan_port(self) -> None:
        order = sorted(p.name for p in (REPO / "rootfs/etc/rc.d").glob("S*"))
        if "S15netid" not in order:
            self.fail("S15netid is not an S* script: nothing in the boot would run it")
        for reader in ("S35lan", "S36wan", "S20wifi"):
            with self.subTest(reads="netid.env in " + reader):
                self.assertLess(order.index("S15netid"), order.index(reader))

    def test_the_device_roots_are_the_defaults(self) -> None:
        """With no V5_* in the environment, rcS's box is what the script reads.

        Every case of S15NetidTest moves the three roots into a temp tree,
        which is the only venue a host can build. On the box there is no
        override: the kernel's sysfs, the overlay partition and the tmpfs run
        dir are the paths, and each is read by the next boot script as well -
        so a root that moved would be a boot with no identity at all.
        """
        self.assertIn("SYS=" + "${V5_SYSFS:-/sys}", self.text)  # v5t: text-ok rcS starts this script with no V5_SYSFS: the kernel's sysfs is the box's only root
        self.assertIn("DATA=" + "${V5_DATA:-/data}", self.text)  # v5t: text-ok the overlay partition: /data holds the operator's macs.conf outside the image and survives a reflash
        self.assertIn("RUN=" + "${V5_RUN:-/run/v5}", self.text)  # v5t: text-ok the tmpfs run dir S35lan, S36wan and v5netd read netid.env from


if __name__ == "__main__":
    unittest.main()
