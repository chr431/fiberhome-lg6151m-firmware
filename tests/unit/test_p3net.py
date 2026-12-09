#!/usr/bin/env python3
"""P3 network skeleton tests: declarative models plus the C logic self-test.

The configuration checks always run. The C self-test compiles the pure logic
modules (JSON, model/planner, nft render/diff, dnsmasq generator, failover
state machine) with the host compiler and runs them; it is skipped when no
compiler is available so `make check` still works on hosts without one.
"""
from __future__ import annotations

import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

from _c_suite import have_cc, run_runner, text_of

ROOT = Path(__file__).resolve().parents[2]
NET = ROOT / "configs" / "net"
SRC = ROOT / "src"
C_TIMEOUT = 300
C_RUNNER = "tests/unit/c/run_p3net_tests.sh"

sys.path.insert(0, str(ROOT / "tools" / "build"))

import rootfs_release as rr  # noqa: E402

V5NFT = SRC / "v5nft" / "v5nft.c"
V5WEBD = SRC / "v5webd" / "v5webd.c"
S16NETD = ROOT / "rootfs" / "etc" / "rc.d" / "S16netd"
S35LAN = ROOT / "rootfs" / "etc" / "rc.d" / "S35lan"
S36WAN = ROOT / "rootfs" / "etc" / "rc.d" / "S36wan"


def load(name: str) -> dict:
    return json.loads((NET / name).read_text(encoding="utf-8"))


def one(pattern: str, text: str, what: str) -> str:
    """The first capture of `pattern` (line-anchored), or a failure naming what is gone."""
    found = re.search(pattern, text, re.M)
    if found is None:
        raise AssertionError("no " + what)
    return found.group(1)


def c_default(path: Path, name: str) -> str:
    """One `static char NAME[N] = "value";` default from a C file."""
    return one(r"char\s+%s\[[0-9]*\]\s*=\s*\"([^\"]+)\"" % re.escape(name),
               path.read_text(encoding="utf-8"), name + " in " + path.name)


def script_config_arg(path: Path) -> str:
    """The model a boot script hands v5nft: its --config argument."""
    return one(r"v5nft apply\s+--config\s+(\S+)", path.read_text(encoding="utf-8"),
               "v5nft apply --config in " + path.name)


def script_netd_model(path: Path) -> str:
    """The model a boot script hands v5netd: CFG's default."""
    return one(r"^CFG=\$\{V5_NETD_CONFIG:-([^}]*)\}$", path.read_text(encoding="utf-8"),
               "CFG default in " + path.name)


def webd_portmap() -> str:
    """The forwards overlay v5webd writes: the default's only writer."""
    return one(r"d\.up\.portmap\s*=\s*\"([^\"]+)\"", V5WEBD.read_text(encoding="utf-8"),
               "d.up.portmap in v5webd.c")


class ConfigModelTests(unittest.TestCase):
    def test_schema_markers(self) -> None:
        expected = {
            "net.json": "v5.net.v1",
            "lab-netns.json": "v5.net.v1",
            "nft.json": "v5.nft.v1",
            "dhcp.json": "v5.dhcp.v1",
            "wan.json": "v5.wan.v1",
            "qos.json": "v5.qos.v1",
        }
        for name, schema in expected.items():
            with self.subTest(config=name):
                self.assertEqual(load(name)["schema"], schema)

    def test_qos_model_is_off_and_names_model_devices(self) -> None:
        """The shipped shaping document is off, aggregate, and names real devices.

        Three facts are worth a host test rather than a device: the image ships
        the limits *off* (a fresh box keeps the kernel's own queueing until an
        operator asks); the shipped shape is the aggregate one, one queue for the
        whole LAN side on the uplink path, so it must not carry the per-device
        port list; and every device it names is an interface the network model
        declares, the ifb stage included - a typo here would read as "no-device"
        on the box and take the health row red for a name nobody ever shaped.
        """
        qos = load("qos.json")
        model = load("net.json")
        self.assertIs(qos["enabled"], False)
        self.assertEqual(qos["mode"], "aggregate")
        self.assertEqual(qos["uplink"], "auto")
        self.assertEqual(qos["upload_kbit"], 0)
        self.assertEqual(qos["download_kbit"], 0)
        self.assertEqual(qos["aqm"]["kind"], "fq_codel")
        self.assertGreaterEqual(qos["aqm"]["limit"], 16)
        # One document, one shape: aggregate shapes the path, so the per-device
        # port list would be a promise nothing reads.
        self.assertNotIn("lan_devices", qos)
        known = {iface["name"] for iface in model["interfaces"]}
        for name in qos["wan_devices"] + [qos["stage"]]:
            with self.subTest(device=name):
                self.assertIn(name, known)
        self.assertNotIn(qos["stage"], qos["wan_devices"])
        # A bridge's forwarded frames leave through its member port, so no
        # bridge is ever a shaped device or a stage.
        for name in qos["wan_devices"] + [qos["stage"]]:
            with self.subTest(device=name):
                self.assertFalse(name.startswith("br-"))
        # The stage is a device the kernel makes (CONFIG_IFB creates ifb0/ifb1),
        # so the model is what holds it up; a stage that is down queues nothing.
        stage = next(i for i in model["interfaces"] if i["name"] == qos["stage"])
        self.assertIs(stage.get("up"), True)

    def test_net_model_is_consistent(self) -> None:
        model = load("net.json")
        names = [i["name"] for i in model["interfaces"]]
        self.assertEqual(len(names), len(set(names)), "duplicate interface name")
        bridges = {i["name"] for i in model["interfaces"] if i["kind"] == "bridge"}
        for iface in model["interfaces"]:
            self.assertIn(iface["kind"], {"physical", "dummy", "veth", "bridge", "vlan"})
            if "master" in iface:
                self.assertIn(iface["master"], bridges)
            if iface["kind"] == "vlan":
                self.assertIn("link", iface)
                self.assertTrue(1 <= iface["id"] <= 4094)
        for iface in model["interfaces"]:
            for addr in iface.get("addresses", []):
                self.assertRegex(addr["address"], r"^[0-9a-fA-F:.]+$")
                self.assertTrue(0 < addr["prefix"] <= 128)
        for route in model.get("routes", []):
            self.assertTrue(route.get("gateway") or route.get("device"))
            if route.get("device"):
                self.assertIn(route["device"], names)
        for rule in model.get("rules", []):
            self.assertTrue(1000 <= rule["priority"] <= 1999)

    def test_link_addresses_are_per_unit_references(self) -> None:
        """A device MAC is per-unit identity, so the model names a netid key
        instead of carrying one: no unit's address reaches git (AGENTS rule 4),
        and S15netid stays the owner of the derivation. The bridge and its
        member port must resolve to the same key - a member whose address
        differs from its bridge's is a cached ARP entry that stalls after a
        reboot (measured 2026-11-13)."""
        model = load("net.json")
        with_mac = {i["name"]: i["mac"] for i in model["interfaces"] if "mac" in i}
        self.assertEqual(set(with_mac), {"br-lan", "eth0", "eth1", "br-guest"})
        for name, value in with_mac.items():
            with self.subTest(interface=name):
                self.assertRegex(value, r"^netid:[A-Z][A-Z0-9_]{0,23}$")
        self.assertEqual(with_mac["br-lan"], with_mac["eth0"])
        self.assertNotEqual(with_mac["br-lan"], with_mac["eth1"])
        # The guest bridge gets its own identity (ADR-0022): a guest segment
        # that presented the LAN's MAC would be one cached ARP entry away from
        # answering for the management plane.
        self.assertNotIn(with_mac["br-guest"], (with_mac["br-lan"], with_mac["eth1"]))

    def test_sysctl_entries_are_safe(self) -> None:
        # One non-net key is deliberate (2026-11-23, wedge-2026-11-23): the
        # kernel prints a process's fatal signal only when it is set, and the
        # incident snapshot's ring is where that line is read. It is an exact
        # name in the C allowlist, not a prefix rule - anything else outside
        # net. still fails.
        non_net = {"kernel.print-fatal-signals"}
        for name in ("net.json", "lab-netns.json"):
            model = load(name)
            for key, value in model.get("sysctls", {}).items():
                with self.subTest(config=name, key=key):
                    if key in non_net:
                        self.assertEqual(key, "kernel.print-fatal-signals")
                    else:
                        self.assertTrue(key.startswith("net."))
                        self.assertNotIn("..", key)
                        self.assertRegex(key, r"^net\.[a-z0-9_.-]+$")
                    text = str(value)
                    self.assertRegex(text, r"^[A-Za-z0-9_. -]+$")
                    # A ";" cannot survive that character class, so the value
                    # stays one word for /proc/sys and is never a shell word.

    def test_a_zones_clients_talk_to_each_other(self) -> None:
        """A LAN client reaches another LAN client (2026-11-26).

        br-lan is one bridge over the wire port and the AP, so two LAN clients
        are two ports of one segment and no router sits between them. The
        kernel is built with CONFIG_BRIDGE_NETFILTER=y, whose default hands
        every bridged IP frame to the inet forward chain anyway - under its
        bridge port's name, so no zone rule can match it - and there it is
        `ct state new` under a drop policy. That isolated every client from
        every other, and nothing streamed inside the LAN
        (docs/investigations/lan-clients-cannot-talk.md). The model turns the
        call off for both families, and this is where the shipped model is held
        to it.
        """
        model = load("net.json")
        sysctls = model["sysctls"]
        self.assertEqual(sysctls.get("net.bridge.bridge-nf-call-iptables"), 0)
        self.assertEqual(sysctls.get("net.bridge.bridge-nf-call-ip6tables"), 0)
        # Two bridges, and each is one segment: the LAN's two known ports and
        # the guest's own.
        bridges = {i["name"] for i in model["interfaces"] if i["kind"] == "bridge"}
        self.assertEqual(bridges, {"br-lan", "br-guest"})
        # A bridged frame never reaches the forward chain, so the chain owes
        # the zones' own clients nothing: no accept names a bridge's ports.
        self.assertEqual(
            {i["name"]: i["master"] for i in model["interfaces"] if i.get("master")},
            {"eth0": "br-lan", "ap-mld0": "br-lan"},
        )

    def test_the_only_isolation_is_guest_against_main(self) -> None:
        """The guest network is cut off from the main one, and from nothing else.

        The isolation is a routed hop - br-guest to br-lan or usb0 - and the
        forward chain drops it. Nothing in the nft model names a bridge port,
        which is the name a bridged frame arrives under, so the same chain
        cannot be what keeps a zone's own clients apart.
        """
        model = load("net.json")
        nft = load("nft.json")
        zones = nft["zones"]
        isolated = {(name, other) for name, z in zones.items() for other in z.get("isolate", [])}
        self.assertEqual(isolated, {("guest", "lan"), ("guest", "usb")})
        ports = {
            i["name"]: i["master"] for i in model["interfaces"] if i.get("master")
        }
        self.assertEqual(ports, {"eth0": "br-lan", "ap-mld0": "br-lan"})
        names = set()
        for zone in zones.values():
            names.update(zone["interfaces"])
        for extra in nft.get("extra_rules", []):
            if extra.get("iface"):
                names.add(extra["iface"])
        for port in ports:
            self.assertNotIn(port, names)
        # The forward policy stays default-drop: LAN-to-LAN is not an accept
        # that was added, it is a frame that no longer reaches this chain.
        self.assertEqual(nft["forward_policy"], "drop")

    def test_lab_model_exercises_every_link_kind(self) -> None:
        model = load("lab-netns.json")
        kinds = {i["kind"] for i in model["interfaces"]}
        self.assertTrue({"bridge", "dummy", "veth", "vlan", "physical"} <= kinds)
        self.assertTrue(model["ownership"]["links"])

    def test_nft_model_zones_and_nat(self) -> None:
        model = load("nft.json")
        zones = model["zones"]
        self.assertIn("wan", zones)
        self.assertTrue(zones["wan"]["masquerade"])
        self.assertEqual(zones["lan"]["forward_to"], ["wan"])
        # The shipped model is the device's real surface: no demo port forward
        # may open the WAN.
        self.assertEqual(model["port_forwards"], [])
        # The guest zone exists since ADR-0022 and is the only isolating one.
        self.assertEqual(
            {name for name, z in zones.items() if z.get("isolate")}, {"guest"}
        )
        for zone in zones.values():
            self.assertTrue(zone["interfaces"], "zone without interfaces")
            for target in zone.get("forward_to", []) + zone.get("isolate", []):
                self.assertIn(target, zones)

    def test_lan_zone_opens_the_resolver_it_hands_out(self) -> None:
        # Measured 2026-11-17 (alpha.27.dev.4): dnsmasq handed itself out as
        # option 6 and option6:dns-server while the input chain dropped port 53,
        # so no LAN client could resolve through the box. Every advertised
        # resolver must be an address the box owns, and the zone carrying that
        # interface must accept the query the advertisement implies.
        pools = load("dhcp.json")["pools"]
        zones = load("nft.json")["zones"]
        owned = {
            iface["name"]: {a["address"] for a in iface.get("addresses", [])}
            for iface in load("net.json")["interfaces"]
        }
        for pool in pools:
            zone = next(z for z in zones.values() if pool["interface"] in z["interfaces"])
            service = "dhcpv6" if pool.get("family") == "ipv6" else "dns"
            resolvers = pool.get("dns") or []
            with self.subTest(pool=pool["name"]):
                self.assertTrue(resolvers, "pool advertises no resolver")
                for addr in resolvers:
                    self.assertIn(addr, owned[pool["interface"]],
                                  "advertised resolver is not an address of the box")
                self.assertIn(service, zone["services"],
                              "%s advertises %s but its zone does not accept %s"
                              % (pool["name"], resolvers, service))

    def test_guest_plane_is_one_isolated_segment(self) -> None:
        """Row 29 / ADR-0022: a guest reaches the WAN and nothing else.

        The three documents have to agree on one segment - a bridge with an
        address, a pool that hands that address out, a zone that admits the
        pool's services and drops everything toward the box's management
        surface. Any of them alone is a guest network that either cannot get an
        address or can reach br-lan, so this asserts the agreement, not the
        files."""
        net = load("net.json")
        zones = load("nft.json")["zones"]
        guest_iface = next(
            (i for i in net["interfaces"] if i["name"] == "br-guest"), None
        )
        self.assertIsNotNone(guest_iface, "the guest bridge is missing from the model")
        self.assertEqual(guest_iface["kind"], "bridge")
        addresses = {a["address"] for a in guest_iface.get("addresses", [])}
        self.assertEqual(addresses, {"192.168.10.1", "fd00:10::1"})

        guest = zones.get("guest")
        self.assertIsNotNone(guest, "the guest zone is missing")
        self.assertEqual(guest["interfaces"], ["br-guest"])
        # It may reach the WAN, and the model must say so explicitly.
        self.assertEqual(guest["forward_to"], ["wan"])
        # It may not reach the LAN or the USB management link.
        self.assertEqual(sorted(guest["isolate"]), ["lan", "usb"])
        # The box's own services are closed to it: the input allow-list is the
        # pool's needs plus icmp, and no management service may appear.
        self.assertNotIn("ssh", guest["services"])
        self.assertNotIn("http", guest["services"])
        self.assertEqual(sorted(guest["services"]), ["dhcp", "dhcpv6", "dns", "icmp"])
        # A guest must not be able to reach the LAN through another zone's
        # forward list either: only the guest may forward to the WAN.
        self.assertEqual(
            [name for name, z in zones.items() if "br-guest" in z["interfaces"]],
            ["guest"],
        )

        pools = [p for p in load("dhcp.json")["pools"] if p["interface"] == "br-guest"]
        self.assertEqual(sorted(p["name"] for p in pools), ["guest", "guest6"])
        for pool in pools:
            for resolver in pool.get("dns", []):
                self.assertIn(resolver, addresses)

    def test_nft_zone_interfaces_are_declared(self) -> None:
        net = load("net.json")
        declared = {i["name"] for i in net["interfaces"]}
        for name, zone in load("nft.json")["zones"].items():
            for iface in zone["interfaces"]:
                with self.subTest(zone=name, interface=iface):
                    self.assertIn(iface, declared)

    def test_dhcp_pools_match_lan_addresses(self) -> None:
        dhcp = load("dhcp.json")
        net = load("net.json")
        addrs = {
            iface["name"]: iface.get("addresses", [])
            for iface in net["interfaces"]
        }
        self.assertGreaterEqual(len(dhcp["upstream"]), 2, "dual upstream is required")
        for pool in dhcp["pools"]:
            self.assertIn(pool["interface"], addrs)
            if pool.get("family") == "ipv6":
                import ipaddress

                ula = [
                    a for a in addrs[pool["interface"]]
                    if ":" in a["address"] and a["prefix"] == pool["prefix"]
                ]
                self.assertTrue(ula, f"no ULA on {pool['interface']} for pool {pool['name']}")
                net = ipaddress.IPv6Network(
                    f"{pool['network']}/{pool['prefix']}", strict=False)
                self.assertIn(ipaddress.IPv6Address(ula[0]["address"]), net)
                if pool.get("mode", "slaac") == "stateful":
                    self.assertIn(ipaddress.IPv6Address(pool["range_start"]), net)
                    self.assertIn(ipaddress.IPv6Address(pool["range_end"]), net)
                else:
                    self.assertNotIn("range_start", pool,
                                     "a slaac pool takes no range; dnsmasq derives it")
                for server in pool.get("dns", []):
                    self.assertIn(ipaddress.IPv6Address(server), net)
                continue
            lan = [
                a for a in addrs[pool["interface"]]
                if ":" not in a["address"] and a["prefix"] == pool["prefix"]
            ]
            self.assertTrue(lan, f"no matching LAN address for pool {pool['name']}")
            prefix = pool["prefix"]
            mask = (0xFFFFFFFF << (32 - prefix)) & 0xFFFFFFFF
            import ipaddress

            network = int(ipaddress.IPv4Address(pool["network"])) & mask
            self.assertEqual(network, int(ipaddress.IPv4Address(lan[0]["address"])) & mask)
            start = int(ipaddress.IPv4Address(pool["range_start"]))
            end = int(ipaddress.IPv4Address(pool["range_end"]))
            self.assertLessEqual(start, end)
            self.assertEqual(start & mask, network)
            self.assertEqual(end & mask, network)

    def test_wan_profiles_are_ordered_and_disjoint(self) -> None:
        wan = load("wan.json")
        tables = [p["table"] for p in wan["profiles"]]
        prios = [p["priority"] for p in wan["profiles"]]
        self.assertEqual(len(tables), len(set(tables)))
        self.assertEqual(len(prios), len(set(prios)))
        for profile in wan["profiles"]:
            probe = profile["probe"]
            self.assertIn(probe["type"], {"dns", "tcp", "icmp"})
            self.assertTrue(probe["targets"])
            self.assertGreaterEqual(probe["rise_threshold"], 1)
            self.assertGreaterEqual(probe["fail_threshold"], 1)
        for rule_prio in [wan["priority_base"] + i for i in range(len(wan["profiles"]))]:
            self.assertTrue(1000 <= rule_prio <= 1999)


class SourceHygieneTests(unittest.TestCase):
    """The single-writer design forbids shelling out to ip/iptables."""

    def _sources(self) -> list[Path]:
        files: list[Path] = []
        for name in ("v5netd", "v5nft", "v5dhcp", "v5wan"):
            files.extend(sorted((SRC / name).glob("*.c")))
        return files

    def test_no_shell_execution(self) -> None:
        """ADR-0007: the renderers never shell out.

        v5netd is the one kernel writer and v5nft/v5dhcp/v5wan are pure
        renderers - they emit plans. A system() or popen() in one of them
        would hand the model's strings to a shell and let a second, ungoverned
        writer run, which is the one thing the design forbids. So this holds
        forever, not until someone needs it: a renderer that needs a command
        gets a plan and an applier.
        """
        offenders = []
        for path in self._sources():
            text = path.read_text(encoding="utf-8")
            if "system(" in text or "popen(" in text:
                offenders.append(path.name)
        self.assertEqual(sorted(offenders), [], "a renderer may not shell out (ADR-0007)")  # v5t: invariant ADR-0007: no renderer may shell out, forever - a second writer that bypasses the plan is the failure the design exists to prevent

    def test_v5nft_defaults_are_paths_the_image_installs(self) -> None:
        """A compiled-in default has to be the path the rest of the box uses.

        Measured 2026-11-19: `--config` defaulted to `/etc/v5/nft.json`, which
        nothing ships, and the model lives at `/etc/v5/net/nft.json`. It stayed
        invisible because S35lan and v5fw both pass `--config` explicitly; the
        GUI's forwards writer is the first caller that leans on the default, and
        the box answered "No such file or directory". The overlay default has
        the same shape of risk: S35lan and v5fw pass no `--portmap`, so a
        default that is not the overlay's real path would drop the operator's
        rows on every reconcile.

        Each default is joined to the other half of its contract: the tree the
        release script's own overlay step builds, the argument S35lan passes,
        the path both network boot scripts hand v5netd, and the file v5webd
        writes.
        """
        defaults = {name: c_default(V5NFT, name)
                    for name in ("g_config_path", "g_portmap_path", "g_net_path")}
        with tempfile.TemporaryDirectory() as td:
            out = Path(td)
            rr.overlay_files(out, ROOT)
            image = {"/" + path.relative_to(out).as_posix()
                     for path in out.rglob("*.json") if path.is_file()}
        for name in ("g_config_path", "g_net_path"):
            with self.subTest(default=name):
                self.assertIn(defaults[name], image,
                              "the default must name a model the image ships")
        self.assertEqual(defaults["g_config_path"], script_config_arg(S35LAN))
        self.assertEqual(defaults["g_net_path"], script_netd_model(S16NETD))
        self.assertEqual(defaults["g_net_path"], script_netd_model(S36WAN))
        self.assertEqual(defaults["g_portmap_path"], webd_portmap())

    def test_no_iptables_or_netifd(self) -> None:
        """ADR-0007: one firewall front-end, and it renders the model.

        The daemons and the shipped models name no iptables rule and no uci
        setting: v5nft is the only component that installs a ruleset, and it
        renders the declarative model. The kernel names the hook that hands
        bridged frames to the IP firewall `bridge-nf-call-iptables`, and that
        is the sysctl the model sets to 0 so a zone's clients reach each other
        (test_a_zones_clients_talk_to_each_other) - the name is the kernel's,
        not a second front-end, so the two keys are lifted out before the text
        is judged and their value is judged separately.
        """
        hooks = ("bridge-nf-call-iptables", "bridge-nf-call-ip6tables")

        def judged(text: str) -> str:
            for hook in hooks:
                text = text.replace(hook, "")
            return text

        judged_files = {path.name: judged(path.read_text(encoding="utf-8").lower())
                        for path in self._sources()}
        for cfg in NET.glob("*.json"):
            model = json.loads(cfg.read_text(encoding="utf-8"))
            judged_files[cfg.name] = judged(json.dumps(model).lower())
            for key, value in model.get("sysctls", {}).items():
                if key.endswith(hooks):
                    self.assertEqual(value, 0, key)
        offenders = sorted(name for name, text in judged_files.items()
                           if "iptables" in text or "uci " in text)
        self.assertEqual(offenders, [], "a second firewall front-end (ADR-0007)")  # v5t: invariant ADR-0007: one firewall front-end forever; a second one would install rules the model cannot see

    def test_netlink_is_raw(self) -> None:
        """The kernel's rtnetlink ABI, not a userspace netlink library.

        ADR-0007 makes v5netd the one writer through rtnetlink; the message
        types below are the kernel's own ABI, so the names are the interface -
        a rename is a different message - and a netlink library would be the
        ADR-level change this pin refuses. The C self-test compiles this file,
        so the constants are known to exist; this says which API it speaks.
        """
        nl = (SRC / "v5netd" / "nl.c").read_text(encoding="utf-8")
        for token in ("NETLINK_ROUTE", "RTM_NEWLINK", "RTM_NEWADDR", "RTM_NEWROUTE", "RTM_NEWRULE"):
            self.assertIn(token, nl)  # v5t: text-ok the kernel's rtnetlink ABI: these are the message types the kernel parses, and nothing in this tree defines them

    def test_sources_are_lf(self) -> None:
        for path in list(self._sources()) + list(NET.glob("*.json")):
            with self.subTest(path=path.name):
                self.assertNotIn(b"\r\n", path.read_bytes())


class CSelfTest(unittest.TestCase):
    """Compile and run the pure-logic C tests on the host's toolchain.

    Through the door every C suite uses (_c_suite); with no compiler the test
    is skipped, never reported as a failure.
    """

    def test_c_selftest(self) -> None:
        if not have_cc():
            self.skipTest("no host C compiler (set CC)")
        # This runner's OUT is the binary it builds, not a directory.
        result = run_runner(C_RUNNER, objects=False)
        out = text_of(result)
        self.assertEqual(result.returncode, 0, "C self-test failed:\n%s" % out[-4000:])
        self.assertIn("all tests passed", out, out[-4000:])
        checks = re.search(r"(\d+) checks", out)
        self.assertIsNotNone(checks, out[-2000:])
        self.assertGreaterEqual(int(checks.group(1)), 100)


if __name__ == "__main__":
    unittest.main()
