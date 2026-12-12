"""Behavioural tests for rootfs/etc/rc.d/S36wan (the top 2.5G WAN port).

The script runs for real against a fake sysfs tree with shell-function stubs
for ip/brctl/udhcpc, so no device and no privilege are involved. What matters
here is what the script *refuses* to do: put eth1 back into the LAN bridge,
add an address that overlaps the LAN or the bearer, or leave half a
configuration behind when the operator file is missing.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "check"))
from _shell_venue import exec_runs_scripts, path_stub_shadows, why_not
from _common import openssl_flags  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "rootfs" / "etc" / "rc.d" / "S36wan"
LAN = REPO / "rootfs" / "etc" / "rc.d" / "S35lan"
SH = shutil.which("sh")

STUBS = r'''
ip() {
    _all="$*"
    case "$1" in
        link)
            shift 2
            _dev=$1; shift
            while [ $# -gt 0 ]; do
                case "$1" in
                    up)   echo up > "$SYS/class/net/$_dev/operstate" ;;
                    down) echo down > "$SYS/class/net/$_dev/operstate" ;;
                    mtu)  printf '%s\n' "$2" > "$SYS/class/net/$_dev/mtu"; shift ;;
                esac
                shift
            done
            ;;
        addr)
            shift
            case "$1" in
                flush) printf '' > "$SYS/class/net/$3/inet" ;;
                replace) printf '%s\n' "$2" > "$SYS/class/net/$4/inet" ;;
            esac
            ;;
        route)
            shift
            case "$1" in
                replace|add|del) printf '%s\n' "$*" >> "$SYS/.routes" ;;
            esac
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
    if [ "$1" = show ]; then cat "$SYS/.brctl.show" 2>/dev/null; fi
    return 0
}

flock() {
    # The device's flock(1) serialises kernel-network writers on one lock
    # file (ADR-0035 rule 2); the venue keeps the call shape without a
    # real lock, so the stubs still see every write.
    shift
    "$@"
}

udhcpc() {
    printf '%s\n' "$*" >> "$SYS/.udhcpc.log"
    return 1
}
'''

# The names a second writer or a vendor bring-up would use, first in PATH: a
# call to any of them - direct, or through the `timeout` the script wraps its
# tools in - executes the stub and leaves a line. ADR-0035 rule 3 keeps the
# firewall and the modem out of this script; ADR-0012 keeps vendor userspace
# out of the image.
FORBIDDEN = r'''#!/bin/sh
printf '%s %s\n' "${0##*/}" "$*" >> "$V5_SYSFS/.forbidden"
exit 0
'''

# The one-shot's venue stand-in: records its argv, then simulates the apply
# by reading the address plan and writing the same fake-sysfs files the
# function stubs above read. What the device proves with netlink, the venue
# proves with the plan's own content - the acquirer is judged by what it
# rendered, never by a kernel write it no longer makes (ADR-0035 rule 3).
NETD_STUB = r'''#!/bin/sh
echo "$@" >> "$V5_SYSFS/.netd.log"
plan=
prev=
for a in "$@"; do
    if [ "$prev" = "--addr-plan" ]; then plan=$a; fi
    prev=$a
done
[ -n "$plan" ] && [ -r "$plan" ] || { echo '{"converged":true}'; exit 0; }
j() { sed -n "s/.*\"$1\":\"\{0,1\}\([0-9.]*\).*/\1/p" "$plan" | head -1; }
dev=$(sed -n 's/.*"device":"\([a-z0-9]*\)".*/\1/p' "$plan" | head -1)
[ -z "$dev" ] && dev=eth1
addr=$(sed -n 's/.*"address":"\([0-9.]*\)".*/\1/p' "$plan" | head -1)
prefix=$(sed -n 's/.*"prefix":\([0-9]*\).*/\1/p' "$plan" | head -1)
gw=$(sed -n 's/.*"gateway":"\([0-9.]*\)".*/\1/p' "$plan" | head -1)
metric=$(sed -n 's/.*"metric":\([0-9]*\).*/\1/p' "$plan" | head -1)
mtu=$(sed -n 's/.*"mtu":\([0-9]*\).*/\1/p' "$plan" | head -1)
[ -n "$mtu" ] && printf '%s\n' "$mtu" > "$V5_SYSFS/class/net/$dev/mtu"
if [ -n "$addr" ]; then
    printf '%s/%s\n' "$addr" "${prefix:-24}" > "$V5_SYSFS/class/net/$dev/inet"
else
    printf '' > "$V5_SYSFS/class/net/$dev/inet"
fi
if [ -n "$gw" ]; then
    printf 'default via %s dev %s metric %s\n' "$gw" "$dev" "$metric" >> "$V5_SYSFS/.routes"
fi
echo '{"converged":true,"residual_ops":0}'
exit 0
'''


def sh_path(path: Path) -> str:
    """Absolute forward-slash form; a backslash would be read as an escape."""
    return Path(path).resolve().as_posix()


class WanHarness:
    def __init__(self, tmp: Path, wan_env: str | None = None,
                 bearer: str = "10.5.166.16/27", in_bridge: bool = False,
                 mtu_default: bool = True, args: str = "") -> None:
        # What the script is called with: nothing, as rcS calls it, or the
        # one flag a live apply gives it (ADR-0055).
        self.args = args
        # The venue is the shell, twice over: S36wan execs its tools through
        # `timeout` and this harness stubs them through PATH. A host that can do
        # neither renders an empty plan - and an empty plan is what a *refused*
        # address looks like, so some cases pass for the wrong reason instead of
        # failing. That is the hazard S36WanHookTest names at its setUp; it
        # applies to every case built on this harness, so it is raised here, at
        # the point the venue is actually needed (a skip, not a verdict: CI has
        # the shell - unit_run.py declares the hole).
        if not (exec_runs_scripts() and path_stub_shadows()):
            raise unittest.SkipTest(why_not() + ": S36wan execs its tools through timeout")
        self.root = tmp
        self.sys = tmp / "sys"
        net = self.sys / "class" / "net"
        for dev in ("eth1", "wwan0"):
            (net / dev).mkdir(parents=True)
            (net / dev / "address").write_text("wan-mac-stub\n", encoding="utf-8")
        (net / "eth1" / "operstate").write_text("down\n", encoding="utf-8")
        (net / "eth1" / "carrier").write_text("1\n", encoding="utf-8")
        if bearer:
            (net / "wwan0" / "inet").write_text(bearer + "\n", encoding="utf-8")
        if in_bridge:
            (self.sys / ".brctl.show").write_text(
                "bridge name\tbridge id\t\tSTP enabled\tinterfaces\n"
                "br-lan\t\t8000.0252dce41bcf\tno\t\teth0\n\t\t\t\t\t\teth1\n",
                encoding="utf-8")
        self.data = tmp / "data"
        (self.data / "v5" / "etc").mkdir(parents=True)
        if wan_env is not None:
            (self.data / "v5" / "etc" / "wan.env").write_text(wan_env, encoding="utf-8")
        self.run = tmp / "run"
        self.run.mkdir()
        self.log = tmp / "boot.log"
        self.bin = tmp / "bin"
        self.bin.mkdir()
        (self.bin / "v5netd").write_text(NETD_STUB, encoding="utf-8")
        (self.bin / "v5netd").chmod(0o755)
        for tool in ("iptables", "nft", "hostapd", "v5modem-up"):
            stub = self.bin / tool
            stub.write_text(FORBIDDEN, encoding="utf-8")
            stub.chmod(0o755)
        self.harness = tmp / "harness.sh"
        self.harness.write_text(
            "#!/bin/sh\n" + STUBS + '\nset -- ' + self.args + '\n. "' + sh_path(SCRIPT) + '"\n', encoding="utf-8")

    def run_script(self, extra_env: dict | None = None):
        env = dict(os.environ)
        env.update({
            "PATH": str(self.bin) + os.pathsep + env.get("PATH", ""),
            "V5_SYSFS": sh_path(self.sys),
            "V5_DATA": sh_path(self.data),
            "V5_RUN": sh_path(self.run),
            "V5_LOG": sh_path(self.log),
            "V5_NETD": sh_path(self.bin / "v5netd"),
        })
        if extra_env:
            env.update(extra_env)
        return subprocess.run([SH, sh_path(self.harness)], capture_output=True,
                              text=True, env=env, cwd=str(self.root), timeout=120)

    def log_text(self) -> str:
        return self.log.read_text(encoding="utf-8") if self.log.is_file() else ""

    def netd_log(self) -> str:
        p = self.sys / ".netd.log"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    def addr_plan(self) -> str:
        p = self.run / "wan.addr.json"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    def ip_log(self) -> str:
        p = self.sys / ".ip.log"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    def routes(self) -> str:
        p = self.sys / ".routes"
        return p.read_text(encoding="utf-8").strip() if p.is_file() else ""

    def brctl_log(self) -> str:
        p = self.sys / ".brctl.log"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    def inet(self, dev: str = "eth1") -> str:
        p = self.sys / "class" / "net" / dev / "inet"
        return p.read_text(encoding="utf-8").strip() if p.is_file() else ""

    def resolv(self) -> str:
        p = self.run / "uplink.d" / "wan.resolv"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    def tool_log(self) -> str:
        """What the stand-in v5uplink was called with, one line per call."""
        p = self.sys / ".v5uplink.log"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    def link_file(self, name: str) -> Path:
        return self.run / "uplink.d" / name


GOOD = """# uplink port
WAN_ENABLE=1
WAN_MODE=static
WAN_ADDR=203.0.113.10/24
WAN_GW=203.0.113.1
WAN_DNS="203.0.113.53 223.5.5.5"
WAN_METRIC=100
"""


@unittest.skipIf(SH is None, "no POSIX sh available")
class S36WanTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="wan-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_shell_syntax(self) -> None:
        result = subprocess.run([SH, "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_no_operator_file_leaves_the_port_up_and_empty(self) -> None:
        h = WanHarness(self.tmp)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        # The port's link facts are the model's; what this script renders is
        # the ownership-only plan, and the one-shot is what touched anything.
        self.assertIn("--addr-plan", h.netd_log())
        self.assertIn('"interfaces":["eth1"]', h.addr_plan())
        self.assertNotIn("address", h.addr_plan())
        self.assertEqual(h.inet(), "", "no address may be configured without wan.env")
        self.assertEqual(h.routes(), "", "no default route may be installed")
        self.assertIn("mode=none", h.log_text())

    def test_static_address_and_a_standby_route(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD)
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        # The whole kernel footprint is one plan plus one one-shot call
        # (ADR-0035 rule 3); the venue's one-shot simulates the apply.
        plan = h.addr_plan()
        self.assertIn('"schema":"v5.addr.v1"', plan)
        self.assertIn('"addresses":[{"interface":"eth1","address":"203.0.113.10","prefix":24}]', plan)
        self.assertIn('"gateway":"203.0.113.1"', plan)
        self.assertIn('"metric":100', plan)
        self.assertIn("apply --config", h.netd_log())
        self.assertIn("--addr-plan", h.netd_log())
        self.assertEqual(h.inet(), "203.0.113.10/24")
        self.assertIn("default via 203.0.113.1 dev eth1 metric 100", h.routes())
        self.assertIn("nameserver 203.0.113.53", h.resolv())
        self.assertIn("nameserver 223.5.5.5", h.resolv())
        self.assertIn("plan applied addr=203.0.113.10 gw=203.0.113.1", h.log_text())

    def test_address_that_overlaps_the_lan_is_refused(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD.replace("203.0.113.10/24", "192.168.9.10/24"))
        h.run_script()
        self.assertEqual(h.inet(), "")
        self.assertEqual(h.routes(), "")
        self.assertIn("overlaps the LAN", h.log_text())

    def test_address_that_overlaps_the_bearer_is_refused(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD.replace("203.0.113.10/24", "10.5.166.40/24"))
        h.run_script()
        self.assertEqual(h.inet(), "")
        self.assertIn("overlaps the bearer", h.log_text())

    def test_address_without_a_prefix_is_refused(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD.replace("203.0.113.10/24", "203.0.113.10"))
        h.run_script()
        self.assertEqual(h.inet(), "")
        self.assertIn("no prefix length", h.log_text())

    def test_empty_gateway_is_refused(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD.replace("WAN_GW=203.0.113.1", "WAN_GW="))
        h.run_script()
        self.assertEqual(h.inet(), "")
        self.assertIn("WAN_GW empty", h.log_text())

    def test_disabled_config_keeps_the_port_empty(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD.replace("WAN_ENABLE=1", "WAN_ENABLE=0"))
        h.run_script()
        self.assertEqual(h.inet(), "")
        self.assertIn("mode=none", h.log_text())

    def test_a_stale_resolver_list_does_not_survive_an_emptied_port(self) -> None:
        # A runtime knob change is not a reboot: /run survives it. The list is
        # only meaningful while eth1 holds an address, so both the disabled
        # path and a refused address have to clear it.
        h = WanHarness(self.tmp, wan_env=GOOD.replace("WAN_ENABLE=1", "WAN_ENABLE=0"))
        (h.run / "uplink.d").mkdir()
        (h.run / "uplink.d" / "wan.resolv").write_text("nameserver 203.0.113.53\n",
                                                       encoding="utf-8")
        h.run_script()
        self.assertFalse((h.run / "uplink.d" / "wan.resolv").exists())
        self.assertEqual(h.inet(), "")

        bad = WanHarness(self.tmp / "no-addr",
                         wan_env=GOOD.replace("WAN_GW=203.0.113.1", "WAN_GW="))
        (bad.run / "uplink.d").mkdir()
        (bad.run / "uplink.d" / "wan.resolv").write_text("nameserver 203.0.113.53\n",
                                                         encoding="utf-8")
        bad.run_script()
        self.assertFalse((bad.run / "uplink.d" / "wan.resolv").exists())
        self.assertIn("WAN_GW empty", bad.log_text())

    def test_a_bridge_member_is_removed_first(self) -> None:
        # An image from alpha.16 or earlier left eth1 in br-lan; the uplink
        # segment then floods into the LAN.
        h = WanHarness(self.tmp, wan_env=GOOD, in_bridge=True)
        h.run_script()
        self.assertIn("delif br-lan eth1", h.brctl_log())
        self.assertIn("removed eth1 from br-lan", h.log_text())

    def test_the_port_never_joins_the_lan_bridge(self) -> None:
        """The uplink jack is never a br-lan member (ADR-0035 rule 1).

        A member port floods the uplink segment into the LAN - measured
        2026-11-13, 19 foreign MACs learned on the top port and forwarded into
        the bottom one - so the only bridge change this script may make is
        `delif`. Judged on the bridge calls the two tempting runs make: no
        operator file, and an image that left eth1 in the bridge.
        """
        for case, setup in (("no operator file", {}), ("a stale member", {"in_bridge": True})):
            with self.subTest(case=case):
                h = WanHarness(self.tmp / case.replace(" ", "-"), **setup)
                proc = h.run_script()
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertNotIn("addif", h.brctl_log(), "eth1 must never join br-lan")

    def test_no_second_writer_and_no_vendor_tool_is_run(self) -> None:
        """The script's only kernel footprint is the plan the one-shot applies.

        ADR-0035 rule 3 gives the renderer the plan and v5netd the kernel, so
        a firewall front-end, a hostapd start or a vendor modem bring-up here
        would be a second writer (ADR-0007) and ADR-0012 forbids the last
        outright. The venue puts those names first in PATH as recording stubs:
        a call - direct, or through the `timeout` the script wraps tools in -
        leaves a line, and both address paths have to come out clean.
        """
        for mode in ("static", "dhcp"):
            with self.subTest(mode=mode):
                h = WanHarness(self.tmp / ("mode-" + mode),
                               wan_env=GOOD.replace("WAN_MODE=static", "WAN_MODE=" + mode))
                proc = h.run_script()
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertFalse((h.sys / ".forbidden").exists(),
                                 "the script ran a second writer or a vendor tool")

    def test_the_network_model_is_handed_on_and_never_read_here(self) -> None:
        """The model is the one-shot's; its content cannot change this script.

        ADR-0035 rule 3: this script renders the operator's plan and hands the
        model's path to v5netd, which is its only reader. So a file at that
        path that is not a model at all has to leave the plan, the route and
        the port's address exactly as they were without one.
        """
        plain = WanHarness(self.tmp / "no-model", wan_env=GOOD)
        baseline = plain.run_script()
        self.assertEqual(baseline.returncode, 0, baseline.stderr)
        garbage = self.tmp / "garbage.json"
        garbage.write_text("not a model {{{\n", encoding="utf-8")
        other = WanHarness(self.tmp / "bad-model", wan_env=GOOD)
        proc = other.run_script({"V5_NETD_CONFIG": sh_path(garbage)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(other.addr_plan(), plain.addr_plan())
        self.assertEqual(other.routes(), plain.routes())
        self.assertEqual(other.inet(), plain.inet())
        self.assertIn("apply --config", other.netd_log())

    def test_the_operators_files_are_never_written(self) -> None:
        """Runtime state goes to /run; /data is the operator's.

        wan.env is sourced by this script, so an appended line would be a
        command at the next boot, and a staging directory left under /data
        would be an image build's leak into the field. Judged on the tree the
        run leaves: same files, same bytes.
        """
        h = WanHarness(self.tmp, wan_env=GOOD)
        before = {path.relative_to(h.data): path.read_bytes()
                  for path in h.data.rglob("*") if path.is_file()}
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        after = {path.relative_to(h.data): path.read_bytes()
                 for path in h.data.rglob("*") if path.is_file()}
        self.assertEqual(sorted(after), sorted(before), "the run left a file under /data")
        for name, content in before.items():
            self.assertEqual(after[name], content, str(name) + ": the operator's file changed")

    def test_mtu_is_applied_only_in_range(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD + "WAN_MTU=9000\n")
        h.run_script()
        self.assertEqual((h.sys / "class/net/eth1/mtu").read_text().strip(), "9000")
        bad = WanHarness(self.tmp / "bad", wan_env=GOOD + "WAN_MTU=100\n")
        bad.run_script()
        self.assertFalse((bad.sys / "class/net/eth1/mtu").is_file())
        self.assertIn("out of range", bad.log_text())

    def test_non_numeric_metric_falls_back(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD.replace("WAN_METRIC=100", "WAN_METRIC=abc"))
        h.run_script()
        self.assertIn("metric 100", h.routes())

    def test_the_dhcp_handler_renders_the_lease_into_the_plan(self) -> None:
        # ADR-0035 rule 3's DHCP leg: the udhcpc event handler renders the
        # lease into the address plan and runs the one-shot - it never
        # writes the kernel. Proven by executing the generated handler
        # directly with udhcpc's environment, which the stubbed client
        # itself cannot supply (it returns 1: "no lease here").
        h = WanHarness(self.tmp, wan_env=GOOD.replace("WAN_MODE=static", "WAN_MODE=dhcp"))
        proc = h.run_script()
        self.assertEqual(proc.returncode, 0, proc.stderr)
        handler = h.run / "wan-dhcp.sh"
        self.assertTrue(handler.is_file(), "the handler is generated")
        env = dict(os.environ)
        env.update({"V5_SYSFS": sh_path(h.sys),
                    "V5_NETD": sh_path(h.bin / "v5netd"),
                    "ip": "198.51.100.42", "mask": "255.255.255.128",
                    "router": "198.51.100.1 198.51.100.2",
                    "dns": "203.0.113.53", "interface": "eth1"})
        bound = subprocess.run([SH, sh_path(handler), "bound"], capture_output=True,
                               text=True, env=env, cwd=str(h.root), timeout=60)
        self.assertEqual(bound.returncode, 0, bound.stderr)
        plan = h.addr_plan()
        self.assertIn('"address":"198.51.100.42"', plan)
        self.assertIn('"prefix":25', plan)          # 255.255.255.128 -> /25
        self.assertIn('"gateway":"198.51.100.1"', plan)  # the first router only
        self.assertIn('"metric":100', plan)
        self.assertEqual(h.inet(), "198.51.100.42/25")
        self.assertIn("nameserver 203.0.113.53", h.resolv())
        # deconfig renders the withdrawal: ownership stays, the address goes.
        deconfig = subprocess.run([SH, sh_path(handler), "deconfig"], capture_output=True,
                                  text=True, env=env, cwd=str(h.root), timeout=60)
        self.assertEqual(deconfig.returncode, 0, deconfig.stderr)
        self.assertIn('"interfaces":["eth1"]', h.addr_plan())
        self.assertNotIn("address", h.addr_plan())
        self.assertEqual(h.inet(), "")

    def test_the_default_path_policy_is_recorded(self) -> None:
        # ADR-0020: v5netd reads this file, not wan.env, so the decision has one
        # writer and one reader that cannot disagree about it.
        h = WanHarness(self.tmp, wan_env=GOOD + "WAN_PREFER=wire\n")
        h.run_script()
        policy = (h.run / "wan.policy").read_text(encoding="utf-8")
        # ADR-0032: the document's vocabulary is the mode; prefer= stays as the
        # two-mode alias the older reader knows.
        self.assertIn("mode=ethernet_preferred", policy)
        self.assertIn("prefer=wire", policy)
        self.assertIn("bearer=wwan0", policy)
        self.assertIn("egress mode=ethernet_preferred", h.log_text())

    def test_a_nonsense_policy_falls_back_to_the_bearer(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD + "WAN_PREFER=both\n")
        h.run_script()
        self.assertIn("prefer=bearer", (h.run / "wan.policy").read_text(encoding="utf-8"))
        self.assertIn("is not wire|bearer", h.log_text())

    def test_dhcp_mode_never_leaves_a_daemon(self) -> None:
        h = WanHarness(
            self.tmp,
            wan_env="WAN_ENABLE=1\nWAN_MODE=dhcp\n")
        h.run_script()
        udhcpc_log = h.sys / ".udhcpc.log"
        self.assertTrue(udhcpc_log.is_file(), "udhcpc was not attempted")
        args = udhcpc_log.read_text()
        self.assertIn("-i eth1", args)
        # -q: exit after the lease; -n: never fall back to a background retry.
        self.assertIn("-q", args)
        self.assertIn("-n", args)
        self.assertIn("no lease", h.log_text())


class S36WanContractTest(unittest.TestCase):
    """What the boot chain needs from the script, independent of execution."""

    def setUp(self) -> None:
        self.text = SCRIPT.read_text(encoding="utf-8")

    def test_runs_after_the_bridge_and_before_ssh(self) -> None:
        order = sorted(p.name for p in (REPO / "rootfs/etc/rc.d").glob("S*"))
        self.assertLess(order.index("S35lan"), order.index("S36wan"))
        self.assertLess(order.index("S36wan"), order.index("S40ssh"))

    def test_never_fails_the_boot(self) -> None:
        """Every exit the script carries is the boot's exit 0.

        Each case of S36WanTest proves the exit code of a path the operator
        file can reach; this scan is the guard for a path no case reaches,
        where an explicit non-zero exit would cost the management channel.
        """
        for line in self.text.splitlines():
            stripped = line.strip()
            if stripped.startswith("exit ") and stripped != "exit 0":
                self.fail("a non-zero exit would cost the boot: " + stripped)


PLAN_A_BODY = ('{"schema":"v5.net.uplink.v1","interfaces":["eth1"],'
               '"addresses":[{"interface":"eth1","address":"203.0.113.28",'
               '"prefix":25}],'
               '"routes":[{"dst":"0.0.0.0/0","gateway":"203.0.113.126",'
               '"device":"eth1","metric":250,"table":254}]}')

# Every stand-in for v5uplink starts the same way: it records its argv, so a
# case can judge which calls the script made and with what.
TOOL_HEAD = '''#!/bin/sh
printf '%s\\n' "$*" >> "$V5_SYSFS/.v5uplink.log"
'''

# `run` hands the runner the link's run directory (ADR-0054); the plan it
# writes for v5netd is <dir>/wan.plan.json.
FIND_RUN = '''
run=""
while [ $# -gt 0 ]; do
    case "$1" in
        --run-dir) run="$2"; shift 2 ;;
        *) shift ;;
    esac
done
'''

# A login that withdraws: the plan names the interface and nothing else.
HOOK = TOOL_HEAD + FIND_RUN + '''cat > "$run/wan.plan.json" <<'JSON'
{"schema":"v5.net.uplink.v1","addresses":[],"routes":[]}
JSON
exit 0
'''

SILENT_HOOK = TOOL_HEAD + "exit 1\n"

# What a real runner's login prints - the plan contract v5uplink accepts, which
# the runner turns into the plan v5netd merges. HOOK and plan_a_hook stand in
# for the whole runner; this stands in for the login alone.
PLAN_A_PRINT = ('{"schema":"v5.uplink.plan.v1","address":"203.0.113.28","prefix":25,'
                '"gateway":"203.0.113.126","metric":250,"note":"logged in"}')
PRINT_PLAN_HOOK = "#!/bin/sh\nprintf '%s\\n' '" + PLAN_A_PRINT + "'\n"


def plan_a_hook(extra: str = "") -> str:
    """A login that prints one network plan, optionally doing |extra| first."""
    return TOOL_HEAD + "\n" + extra + "\n" + FIND_RUN + '''cat > "$run/wan.plan.json" <<'JSON'
''' + PLAN_A_BODY + '''
JSON
exit 0
'''


def uplink_env(enable: int = 1, plugin: str = "example") -> str:
    return "UPLINK_ENABLE=%d\nUPLINK_PLUGIN=%s\nUPLINK_INTERVAL=300\n" % (enable, plugin)


@unittest.skipIf(SH is None, "no POSIX sh available")
class S36WanHookTest(unittest.TestCase):
    """A login at the boot script, with the link's .pre marker in front of it.

    The login itself is a stub here (a shell script that writes the plan); what
    this class judges is the script's half of the contract (ADR-0054, with
    ADR-0019's files still readable behind it) - the address is on the port
    before the login runs, a plan still wins over it, what each kind of silence
    costs, and that a missing tool never costs the boot.
    """

    def setUp(self) -> None:
        # S36wan runs the login as `timeout 20 "$V5UPLINK"`, so the venue has to
        # be able to exec a stub at all; a host that cannot turns every verdict
        # into "the hook produced no plan (rc=126)" and the whole class -
        # including the cases that pass for the wrong reason - stops being
        # evidence.
        if not exec_runs_scripts():
            self.skipTest(why_not() + ": S36wan execs the login through timeout")
        self.tmp = Path(tempfile.mkdtemp(prefix="wan-hook-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _tool(self, body: str) -> str:
        path = self.tmp / "v5uplink"
        path.write_text(body, encoding="utf-8")
        path.chmod(0o755)
        return sh_path(path)

    def _configure(self, h: WanHarness) -> None:
        """The rendered file: a package login is configured, and nothing else."""
        (h.data / "v5" / "etc" / "uplink.env").write_text(uplink_env(), encoding="utf-8")

    def test_a_network_plan_is_quoted_from_the_plan_not_the_interface(self) -> None:
        # The measured defect of alpha.27.dev.9: the boot log said addr=- for a
        # form-A plan because the script read the interface before v5netd
        # applied it. With the pre address the interface holds the pre state, so
        # the line has to quote the plan or it lies in a new way.
        h = WanHarness(self.tmp, wan_env=GOOD)
        self._configure(h)
        proc = h.run_script({"V5UPLINK": self._tool(plan_a_hook())})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(h.inet(), "203.0.113.10/24",
                         "S36wan never applies the plan itself")
        self.assertIn("addr=203.0.113.28/25 gw=203.0.113.126 metric=250 plan=set pre=1",
                      h.log_text())
        self.assertTrue(h.link_file("wan.pre").is_file(),
                        "the pre address has to be recorded for v5uplink")

    def test_the_login_starts_from_the_address_already_on_the_port(self) -> None:
        # The .pre marker exists for the portal login that has to talk before it
        # authenticates: the address must already be on the port when it runs.
        h = WanHarness(self.tmp, wan_env=GOOD)
        self._configure(h)
        seen = self.tmp / "seen.txt"
        # The login is a child shell: the harness stubs are functions there, so
        # it reads the same file the stub writes.
        extra = "cat \"$V5_SYSFS/class/net/eth1/inet\" > " + sh_path(seen)
        proc = h.run_script({"V5UPLINK": self._tool(plan_a_hook(extra))})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("203.0.113.10/24", seen.read_text(encoding="utf-8"))

    def test_a_withdrawal_keeps_the_operator_address(self) -> None:
        # The pre state is the fallback: a withdrawal must not leave a plan
        # that asks v5netd to reap an address the boot path owns.
        h = WanHarness(self.tmp, wan_env=GOOD)
        self._configure(h)
        proc = h.run_script({"V5UPLINK": self._tool(HOOK)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(h.inet(), "203.0.113.10/24")
        self.assertFalse(h.link_file("wan.plan.json").exists(),
                         "a withdrawal under pre must not leave a plan behind")
        self.assertIn("keeps the pre state", h.log_text())
        self.assertIn("plan=kept pre=1", h.log_text())

    def test_a_login_that_produces_nothing_keeps_the_operator_address(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD)
        self._configure(h)
        proc = h.run_script({"V5UPLINK": self._tool(SILENT_HOOK)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(h.inet(), "203.0.113.10/24")
        self.assertIn("plan=none pre=1", h.log_text())

    def test_a_withdrawal_without_an_operator_address_is_left_for_netd(self) -> None:
        # No wan.env and no address path: nothing of the operator's to keep, so
        # the withdrawal stays and v5netd reaps what the last plan put there.
        h = WanHarness(self.tmp)
        self._configure(h)
        proc = h.run_script({"V5UPLINK": self._tool(HOOK)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertTrue(h.link_file("wan.plan.json").is_file(),
                        "the withdrawal is what tells v5netd to reap eth1")
        self.assertIn("plan=withdrawn pre=0", h.log_text())

    def test_a_configured_login_without_the_tool_is_a_logged_failure(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD)
        self._configure(h)
        proc = h.run_script({"V5UPLINK": sh_path(self.tmp / "missing-v5uplink")})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("is missing", h.log_text())
        self.assertEqual(h.inet(), "203.0.113.10/24",
                         "without the tool the static path still has to run")

    def test_a_login_still_runs_when_the_operator_left_wan_env_out(self) -> None:
        h = WanHarness(self.tmp)
        self._configure(h)
        proc = h.run_script({"V5UPLINK": self._tool(HOOK)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("but an uplink login is configured", h.log_text())
        self.assertIn("mode=plugin", h.log_text())

    def test_none_with_a_login_reaps_the_previous_address_plan(self) -> None:
        # A previous Static trial put an address through wan.addr.json. The
        # plugin's plan carries its own address, not the withdrawal of that
        # one: none must submit an ownership-only address plan before the
        # login (dev.10's back-to-none trial, 2026-12-05).
        h = WanHarness(self.tmp, wan_env="WAN_ENABLE=1\nWAN_MODE=none\n")
        self._configure(h)
        (h.sys / "class/net/eth1/inet").write_text("192.0.2.10/24\n", encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._tool(plan_a_hook())})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(h.inet(), "", "none withdrew the previous address before the login")
        self.assertNotIn('"address"', h.addr_plan(), "the address plan owns the port and asks for no address")
        self.assertTrue(h.link_file("wan.plan.json").is_file(), "the login's own plan still stands")

    def test_the_rendered_login_file_alone_configures_a_login(self) -> None:
        # A link document, rendered: no previous round's file, and the login
        # still runs - uplink.env is what the script reads.
        h = WanHarness(self.tmp)
        (h.data / "v5" / "etc" / "uplink.env").write_text(uplink_env(), encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._tool(HOOK)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("mode=plugin", h.log_text())
        self.assertIn("run --doc", h.tool_log())

    # The boot's one call to the owner of the trial's files, and nothing else:
    # a stand-in that only records its argv (the plan-writing ones above would
    # aim at a system path for a call that carries no --run-dir).
    RECORD_ONLY = TOOL_HEAD + "exit 0\n"

    def test_the_boot_asks_the_owner_to_put_an_open_trial_back_first(self) -> None:
        # ADR-0055: a trial holds only while the operator confirms it, and a
        # boot is by definition without that confirmation. So the record's
        # presence is what this script reads - never the trial's own files -
        # and the file work is v5uplink's, with this venue's paths.
        h = WanHarness(self.tmp, wan_env=GOOD)
        proc = h.run_script({"V5UPLINK": self._tool(self.RECORD_ONLY)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("undo-pending", h.tool_log(), "no record: the owner is not asked")

        etc = h.data / "v5" / "etc"
        (etc / "uplink.json.pending").write_text("{}\n", encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._tool(self.RECORD_ONLY)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("undo-pending --doc " + sh_path(etc / "uplink.json") +
                      " --plugins-dir " + sh_path(h.data / "v5" / "plugins") +
                      " --secrets-dir " + sh_path(h.data / "v5" / "secrets") +
                      " --run-dir " + sh_path(h.run / "uplink.d"),
                      h.tool_log())
        self.assertIn("an unconfirmed trial is undone (rc=0)", h.log_text())
        self.assertEqual(h.inet(), "203.0.113.10/24", "the address path still runs after it")

    def test_a_live_apply_does_not_undo_the_trial_it_is_part_of(self) -> None:
        # The engine runs this script for the address path of the trial it is
        # opening, and so does v5wan-apply.sh for an egress-mode change: with
        # --no-boot-undo the record is not the boot's to act on.
        h = WanHarness(self.tmp, wan_env=GOOD, args="--no-boot-undo")
        (h.data / "v5" / "etc" / "uplink.json.pending").write_text("{}\n", encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._tool(self.RECORD_ONLY)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("undo-pending", h.tool_log(), "a live apply must not undo a trial")
        self.assertNotIn("unconfirmed trial", h.log_text())
        self.assertEqual(h.inet(), "203.0.113.10/24")

    def test_an_open_trial_without_the_tool_is_a_logged_failure(self) -> None:
        h = WanHarness(self.tmp, wan_env=GOOD)
        (h.data / "v5" / "etc" / "uplink.json.pending").write_text("{}\n", encoding="utf-8")
        proc = h.run_script({"V5UPLINK": sh_path(self.tmp / "missing-v5uplink")})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("an unconfirmed trial is open", h.log_text())
        self.assertIn("is missing", h.log_text())
        self.assertEqual(h.inet(), "203.0.113.10/24", "a missing tool never costs the boot")

    def test_a_rendered_file_with_the_login_off_wins_over_the_old_one(self) -> None:
        # The document is the truth once it is rendered: a stale uplink.conf
        # beside an uplink.env that names no login configures nothing.
        h = WanHarness(self.tmp, wan_env=GOOD)
        self._configure(h)
        (h.data / "v5" / "etc" / "uplink.env").write_text(uplink_env(enable=0, plugin=""),
                                                         encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._tool(HOOK)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("run --doc", h.tool_log(), "the login must not run")
        self.assertNotIn("mode=plugin", h.log_text())
        self.assertEqual(h.inet(), "203.0.113.10/24")


@unittest.skipIf(SH is None, "no POSIX sh available")
class S36WanRenderedTest(unittest.TestCase):
    """S36wan given the files v5uplink renders from a link document (ADR-0054).

    The login is still a stub; what this class judges is the hand-off. The real
    renderer is built from the tree into a temp directory and run first, the
    way the control plane runs it; then the boot script does what the rendered
    files say - the document's address goes on the port before the login runs,
    the login the document names runs, and a link with no login gets the
    address and nothing else. A tree from the previous round still logs in, and
    the boot writes no document into it.
    """

    DOC_STATIC = ('{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"static",'
                  '"address":"198.51.100.10","prefix":24,"gateway":"198.51.100.1",'
                  '"dns":["203.0.113.53"],"mtu":1400,"metric":250},'
                  '"login":{"mode":"plugin","plugin":"example","settings":{}}}}}')
    DOC_NO_LOGIN = ('{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"static",'
                    '"address":"198.51.100.10","prefix":24,"gateway":"198.51.100.1"},'
                    '"login":{"mode":"none"}}}}')

    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = Path(tempfile.mkdtemp(prefix="wan-doc-"))
        cc = shutil.which("cc")
        if cc is None:
            raise unittest.SkipTest("no C compiler: this class builds v5uplink")
        # The runner links OpenSSL for its broker (ADR-0054): the ledger names
        # the need, and a venue without it skips - never passes on nothing.
        ssl = openssl_flags()
        if ssl is None:
            raise unittest.SkipTest("the venue has no OpenSSL for the runner's broker (need: openssl)")
        repo = sh_path(REPO)
        out = cls.tmp / "v5uplink-host"
        cmd = [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
               "-I" + repo + "/src/common", "-I" + repo + "/src/v5netd",
               "-I" + repo + "/src/v5uplink",
               repo + "/src/v5uplink/v5uplink.c", repo + "/src/v5uplink/uplinkdoc.c",
               repo + "/src/v5uplink/uplinkplan.c", repo + "/src/v5uplink/pluginproto.c",
               repo + "/src/v5uplink/pluginseccomp.c", repo + "/src/v5uplink/pluginsandbox.c",
               repo + "/src/v5uplink/pluginmanifest.c", repo + "/src/v5uplink/pluginredact.c",
               repo + "/src/v5uplink/pluginbroker.c",
               repo + "/src/common/lg_codec.c",
               repo + "/src/v5netd/netjson.c",
               repo + "/src/common/lg_util.c", repo + "/src/common/lg_ipc.c",
               repo + "/src/common/lg_json.c", *ssl, "-o", sh_path(out)]
        done = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        if done.returncode != 0:
            raise AssertionError("v5uplink did not build:\n" + done.stderr[-2000:])
        cls.tool = sh_path(out)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self) -> None:
        if not (exec_runs_scripts() and path_stub_shadows()):
            self.skipTest(why_not() + ": S36wan execs its tools through timeout")

    def _login(self, h: WanHarness, body: str = PRINT_PLAN_HOOK) -> None:
        """The document's package, under the plugins directory."""
        plugins = h.data / "v5" / "plugins"
        package = plugins / "example"
        package.mkdir(parents=True, exist_ok=True)
        (h.data / "v5" / "logs").mkdir(parents=True, exist_ok=True)
        manifest = {"schema": "v5.uplink.plugin.v1", "id": "example", "name": "Example",
                    "version": "1.0.0", "entry": "main.lua", "capabilities": {}, "fields": []}
        (package / "plugin.json").write_text(json.dumps(manifest), encoding="utf-8")
        (package / "main.lua").write_text("return nil\n", encoding="utf-8")

    def _boot_tool(self, h: WanHarness) -> str:
        """The boot hand-off's stand-in; the renderer above is the real one."""
        path = h.root / "v5uplink-stub"
        nl = chr(10)
        body = "#!/bin/sh" + nl + 'if [ "${1:-}" = undo-pending ]; then exec ' + self.tool + ' "$@"; fi' + nl
        body += plan_a_hook().split(nl, 1)[1]
        state = "printf '%s\n' '{\"schema\":\"v5.uplink.state.v1\",\"state\":\"ok\",\"plugin\":\"example\",\"why\":\"boot\"}' > \"$run/wan.state\"" + nl
        body = body.replace("exit 0" + nl, state + "exit 0" + nl)
        path.write_text(body, encoding="utf-8")
        path.chmod(0o755)
        return sh_path(path)

    def _etc(self, h: WanHarness, name: str) -> Path:
        return h.data / "v5" / "etc" / name

    def _render(self, h: WanHarness):
        """The renderer, run the way the control plane runs it: `v5uplink render`."""
        return subprocess.run(
            [self.tool, "render", "--doc", sh_path(self._etc(h, "uplink.json")),
             "--log", sh_path(h.data / "v5" / "logs" / "uplink.log")],
            capture_output=True, text=True, timeout=60)

    def test_the_rendered_files_install_the_document_address_and_run_its_login(self) -> None:
        h = WanHarness(self.tmp / "document")
        self._etc(h, "uplink.json").write_text(self.DOC_STATIC, encoding="utf-8")
        self._login(h)
        rendered = self._render(h)
        self.assertEqual(rendered.returncode, 0, rendered.stderr)
        wan_env = self._etc(h, "wan.env").read_text(encoding="utf-8")
        for piece in ("WAN_MODE=static", "WAN_ADDR=198.51.100.10/24",
                      "WAN_GW=198.51.100.1", "WAN_MTU=1400", "WAN_METRIC=250"):
            self.assertIn(piece, wan_env)
        login_env = self._etc(h, "uplink.env").read_text(encoding="utf-8")
        self.assertIn("UPLINK_ENABLE=1", login_env)
        self.assertIn("UPLINK_PLUGIN=example", login_env)
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        # The document's address is on the port before the login runs - at the
        # document's metric, with the document's resolvers and MTU ...
        self.assertIn("plan applied addr=198.51.100.10 gw=198.51.100.1", h.log_text())
        self.assertIn("default via 198.51.100.1 dev eth1 metric 250", h.routes())
        self.assertIn("nameserver 203.0.113.53", h.resolv())
        self.assertEqual((h.sys / "class/net/eth1/mtu").read_text(encoding="utf-8").strip(),
                         "1400")
        self.assertTrue(h.link_file("wan.pre").is_file())
        # ... and the login's plan still wins over it.
        self.assertIn("plan=set pre=1", h.log_text(), h.log_text())
        # What the boot handed the runner is in what the runner left: the plan
        # under the link's run directory, for the link's device, a boot run.
        state = h.link_file("wan.state").read_text(encoding="utf-8")
        self.assertIn('"why":"boot"', state)
        plan = h.link_file("wan.plan.json").read_text(encoding="utf-8")
        self.assertIn('"interfaces":["eth1"]', plan)
        self.assertIn('"address":"203.0.113.28"', plan)

    def test_a_render_writes_nothing_when_nothing_changed(self) -> None:
        # The files under /data change when their content changes, not on
        # every render.
        h = WanHarness(self.tmp / "twice")
        self._etc(h, "uplink.json").write_text(self.DOC_STATIC, encoding="utf-8")
        self._login(h)
        self.assertEqual(self._render(h).returncode, 0)
        files = [self._etc(h, name) for name in ("uplink.json", "wan.env", "uplink.env")]
        before = [(p.read_bytes(), p.stat().st_ino) for p in files]
        again = self._render(h)
        self.assertEqual(again.returncode, 0, again.stderr)
        after = [(p.read_bytes(), p.stat().st_ino) for p in files]
        self.assertEqual(before, after, "an unchanged document was rendered again")

    def test_the_previous_rounds_files_keep_the_address_but_not_the_login(self) -> None:
        # The address still crosses from wan.env; AUTHD_CMD is not read, so the
        # boot runs no login and writes no document.
        h = WanHarness(self.tmp / "n-1", wan_env=GOOD)
        self._etc(h, "uplink.conf").write_text("AUTHD_CMD=example\nUPLINK_INTERVAL=120\n",
                                               encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertFalse(self._etc(h, "uplink.json").exists(), "the boot wrote a document")
        self.assertFalse(self._etc(h, "uplink.env").exists(), "the boot rendered a file")
        self.assertNotIn("run --doc", h.tool_log(), "the retired program did not run")
        self.assertEqual(h.inet(), "203.0.113.10/24")

    # ADR-0055, on the real files: what an unconfirmed trial leaves beside the
    # document, and what the boot makes of it.
    DOC_TRIAL = ('{"schema":"v5.uplink.doc.v1","links":{"wan":{"address":{"mode":"static",'
                 '"address":"203.0.113.28","prefix":25,"gateway":"203.0.113.126"},'
                 '"login":{"mode":"plugin","plugin":"example","settings":{}}}}}')
    PENDING = ('{"schema":"v5.control.pending.v1","domain":"uplink","changed":["address"],'
               '"secrets":[],"secrets_added":[]}')

    def _trial(self, h: WanHarness) -> Path:
        """The previous document as .prev, the trial's in force and rendered, the record."""
        etc = h.data / "v5" / "etc"
        (etc / "uplink.json").write_text(self.DOC_STATIC, encoding="utf-8")
        (etc / "uplink.json").rename(etc / "uplink.json.prev")
        (etc / "uplink.json").write_text(self.DOC_TRIAL, encoding="utf-8")
        self.assertEqual(self._render(h).returncode, 0, "the trial's files are in place")
        self.assertIn("WAN_ADDR=203.0.113.28/25",
                      self._etc(h, "wan.env").read_text(encoding="utf-8"))
        (etc / "uplink.json.pending").write_text(self.PENDING + "\n", encoding="utf-8")
        return etc / "uplink.json"

    def test_the_boot_puts_an_unconfirmed_trial_back_before_it_reads_a_file(self) -> None:
        h = WanHarness(self.tmp / "trial")
        doc = self._trial(h)
        self._login(h)
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        # The previous document is the one in force - on the disk, and so on the port.
        self.assertEqual(doc.read_text(encoding="utf-8"), self.DOC_STATIC)
        self.assertFalse((doc.parent / "uplink.json.prev").exists(),
                         "the previous document is back, not copied")
        wan_env = self._etc(h, "wan.env").read_text(encoding="utf-8")
        self.assertIn("WAN_ADDR=198.51.100.10/24", wan_env)
        self.assertIn("WAN_MTU=1400", wan_env)
        self.assertEqual(h.inet(), "198.51.100.10/24",
                         "the trial's address is not what the boot installs")
        self.assertIn("default via 198.51.100.1 dev eth1 metric 250", h.routes())
        self.assertIn("an unconfirmed trial is undone (rc=0)", h.log_text())
        # The record waits for the engine's row; it is no longer an open trial.
        undone = doc.parent / "uplink.json.pending.undone"
        self.assertTrue(undone.is_file(), "the record is the engine's to record")
        self.assertFalse((doc.parent / "uplink.json.pending").exists())
        record = json.loads(undone.read_text(encoding="utf-8"))
        self.assertEqual(record["changed"], ["address"])
        self.assertNotIn("no_previous", record, "a previous document came back")

    def test_under_no_boot_undo_the_trial_is_left_as_it_is(self) -> None:
        h = WanHarness(self.tmp / "live", args="--no-boot-undo")
        doc = self._trial(h)
        self._login(h)
        # An active plugin plan is preserved, and S36wan --no-boot-undo does not run the plugin again.
        existing_plan = '{"schema":"v5.net.uplink.v1","interfaces":["eth1"],"addresses":[],"routes":[]}\n'
        h.link_file("wan.plan.json").parent.mkdir(parents=True, exist_ok=True)
        h.link_file("wan.plan.json").write_text(existing_plan, encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(doc.read_text(encoding="utf-8"), self.DOC_TRIAL)
        self.assertTrue((doc.parent / "uplink.json.prev").is_file(),
                        "the previous document stays kept")
        self.assertTrue((doc.parent / "uplink.json.pending").is_file(),
                        "and the trial is still open")
        self.assertEqual(h.inet(), "203.0.113.28/25",
                         "the trial's address is what this apply installs")
        self.assertEqual(h.link_file("wan.plan.json").read_text(encoding="utf-8"), existing_plan,
                         "runtime apply preserves an active plugin plan")
        self.assertTrue(h.link_file("wan.pre").is_file(),
                        "runtime apply still marks wan.pre")
        self.assertNotIn("mode=plugin", h.log_text(),
                         "runtime apply does not invoke the boot login synchronously")
        self.assertNotIn("unconfirmed trial", h.log_text())

    def test_none_mode_without_login_removes_stale_pre_marker(self) -> None:
        h = WanHarness(self.tmp / "none-pre", wan_env="WAN_ENABLE=1\nWAN_MODE=none\n")
        h.link_file("wan.pre").parent.mkdir(parents=True, exist_ok=True)
        h.link_file("wan.pre").write_text("mode=static\n", encoding="utf-8")
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertFalse(h.link_file("wan.pre").exists(),
                         "mode=none without login removes stale wan.pre")

    def test_a_trial_whose_previous_document_is_gone_is_undone_with_the_record_saying_so(self) -> None:
        # Nothing to return to: what is in place is rendered and applied, and
        # the record says there was no previous document - for the row the
        # engine writes, which must not claim a revert.
        h = WanHarness(self.tmp / "no-previous")
        doc = self._trial(h)
        (doc.parent / "uplink.json.prev").unlink()
        self._login(h)
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(doc.read_text(encoding="utf-8"), self.DOC_TRIAL)
        self.assertEqual(h.inet(), "203.0.113.28/25")
        self.assertIn("no previous document", h.log_text())
        undone = doc.parent / "uplink.json.pending.undone"
        self.assertIs(json.loads(undone.read_text(encoding="utf-8"))["no_previous"], True)
        self.assertFalse((doc.parent / "uplink.json.pending").exists())

    def test_a_link_without_a_login_gets_the_address_and_nothing_else(self) -> None:
        h = WanHarness(self.tmp / "no-login")
        self._etc(h, "uplink.json").write_text(self.DOC_NO_LOGIN, encoding="utf-8")
        self._login(h)
        self.assertEqual(self._render(h).returncode, 0)
        proc = h.run_script({"V5UPLINK": self._boot_tool(h)})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(h.inet(), "198.51.100.10/24")
        self.assertNotIn("mode=plugin", h.log_text())
        self.assertFalse(h.link_file("wan.plan.json").exists(),
                         "no login ran, so no plan was asked for")
        self.assertIn("UPLINK_ENABLE=0", self._etc(h, "uplink.env").read_text(encoding="utf-8"))


@unittest.skipIf(SH is None, "no POSIX sh available")
class WanApplyTest(unittest.TestCase):
    """v5wan-apply.sh, the egress mode's applier, with the box played by stubs.

    It re-runs S36wan when leaving "cellular_only" has left the port without a
    wired default (ADR-0032). That is a live apply, not a boot, so it must not
    undo the uplink trial the engine may have just opened (ADR-0055): the one
    flag is the whole contract, judged on what the stand-in boot script was
    called with.
    """

    SCRIPT = REPO / "rootfs" / "usr" / "sbin" / "v5wan-apply.sh"

    def setUp(self) -> None:
        if not exec_runs_scripts():
            self.skipTest(why_not() + ": v5wan-apply.sh execs its tools")
        self.tmp = Path(tempfile.mkdtemp(prefix="wan-apply-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_the_boot_script_it_re_runs_is_told_this_is_not_a_boot(self) -> None:
        h = WanHarness(self.tmp)
        (h.data / "v5" / "etc" / "wan.env").write_text(GOOD, encoding="utf-8")
        doc = h.data / "v5" / "etc" / "wan.policy"
        doc.write_text("mode=ethernet_preferred\n", encoding="utf-8")
        s36 = self.tmp / "s36"
        # Records its argv, as the harness's other stand-ins do. Whether the
        # port has a wired default is the host's own `ip` to say (no eth1
        # here: none), which is the branch that re-runs the boot script.
        s36.write_text('#!/bin/sh\nprintf \'%s\\n\' "$*" >> "$V5_SYSFS/.s36.log"\nexit 0\n',
                       encoding="utf-8")
        s36.chmod(0o755)
        netd = self.tmp / "netd"
        netd.write_text('#!/bin/sh\necho \'{"mode":"ethernet_preferred"}\'\n', encoding="utf-8")
        netd.chmod(0o755)
        # The script's own poll sleeps a second before its first ask: not what
        # this case judges, and the loop tier's time is budgeted.
        (h.bin / "sleep").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        (h.bin / "sleep").chmod(0o755)
        env = dict(os.environ)
        env.update({"V5_SYSFS": sh_path(h.sys), "V5_DATA": sh_path(h.data), "V5_RUN": sh_path(h.run),
                    "V5_LOG": sh_path(h.log), "V5_S36WAN": sh_path(s36), "V5NETD": sh_path(netd),
                    "PATH": sh_path(h.bin) + os.pathsep + env.get("PATH", "")})
        done = subprocess.run([SH, sh_path(self.SCRIPT), sh_path(doc)], capture_output=True,
                              text=True, env=env, cwd=str(h.root), timeout=120)
        self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
        logfile = h.sys / ".s36.log"
        calls = logfile.read_text(encoding="utf-8") if logfile.is_file() else ""
        self.assertEqual(calls.strip(), "--no-boot-undo",
                         "the re-run is a live apply: it must not undo an open trial")


if __name__ == "__main__":
    unittest.main()
