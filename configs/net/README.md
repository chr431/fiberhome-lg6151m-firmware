# configs/net - declarative network models

Four JSON documents, one per V5 network owner. All four are validated by
`tests/unit/test_p3net.py`; the C side rejects unknown or inconsistent values
before anything reaches the kernel.

| file | consumer | schema | purpose |
|---|---|---|---|
| net.json | v5netd | v5.net.v1 | device interfaces, addresses, routes, rules, the arbiter's probe |
| lab-netns.json | v5netd | v5.net.v1 | host verification model (bridge/veth/vlan/dummy, no physical device) |
| nft.json | v5nft | v5.nft.v1 | zones, default-drop policy, NAT/masquerade, port forwards, guest isolation |
| dhcp.json | v5dhcp | v5.dhcp.v1 | dnsmasq pools, static leases, dual upstream |
| wan.json | v5wan | v5.wan.v1 | uplink profiles, fwmark/table policy, health probes, failover |
| qos.json | v5qos | v5.qos.v1 | egress limits per device (upload on the WAN ports, download on the LAN member ports) and the fq_codel leaf |

## Device path vs declarative path

These four documents are the **model**. Since 2026-11-17 the wired half is
applied from the model; the rest is still shell, and the table says which:

| concern | device path | state |
|---|---|---|
| links, bridge, addresses, sysctls | [S16netd](../../rootfs/etc/rc.d/S16netd) applies net.json once per boot; [v5netd.svc](../../rootfs/etc/v5/services/v5netd.svc) keeps it converged | **applied from the model** |
| the WAN port | [S36wan](../../rootfs/etc/rc.d/S36wan) | shell; wan.json is validated, not applied |
| firewall and NAT | [S35lan](../../rootfs/etc/rc.d/S35lan) applies nft.json through v5nft | **applied from the model** |
| DHCP/DNS | S35lan renders dhcp.json with v5dhcp and validates it with `dnsmasq --test` before the supervised `dnsmasq.svc` starts (since alpha.27.dev.5; BusyBox `udhcpd` remains as the fail-closed fallback, IPv4 only) | **applied from the model** |
| guest segment | br-guest comes from net.json; the BSS, its secret and the verdict are S35lan's (ADR-0022) | **applied from the model + shell** |

The model describes the *intended* system and is validated by
`tests/unit/test_p3net.py`; where it has no device writer yet, the device path
is the truth. Two consequences worth stating:

* **Port roles are measured, not assumed.** `eth0` is the bottom 1G jack
  (RTL8211F) and the LAN port; `eth1` is the top 2.5G jack (RTL8221B) and the
  WAN port. The V4 convention was the opposite, and alpha.16 and earlier
  bridged both ports.
* **The writer is checked, not duplicated.** [S35lan](../../rootfs/etc/rc.d/S35lan)
  no longer writes the bridge, its MAC, its member or its address: it asserts
  those five facts against the kernel, repairs a deviation and says so
  (`FAIL ... (fallback)`), and ends its verdict with `netd=yes|no`. A boot log
  that reads `lan: verified ... netd=yes` is a boot where the model held.
* **Addresses in wan.json are placeholders.** `203.0.113.1` and
  `198.51.100.1` are TEST-NET-3 and TEST-NET-2 values: a real uplink address
  is operator data and lives in `/data/v5/etc/wan.env` on the device, which is
  never tracked. The device metric layout is also the simpler one today (the
  bearer at metric 0, the uplink port at `WAN_METRIC=100`), not the per-table
  fwmark design below.

## v5.net.v1

```jsonc
{
  "schema": "v5.net.v1",
  "name": "v5-device",
  "ownership": { "addresses": true, "links": false },  // reaping switches
  "reconcile_interval_ms": 15000,
  "interfaces": [
    { "name": "br-lan", "kind": "bridge", "up": true, "mtu": 1500,
      "addresses": [ { "address": "192.168.9.1", "prefix": 24 } ] },
    { "name": "eth1", "kind": "physical", "master": "br-lan" },
    { "name": "v5gw0", "kind": "veth", "peer": "v5gw1", "up": true },
    { "name": "v5lan10", "kind": "vlan", "link": "br-lan", "id": 10, "up": true }
  ],
  "routes": [ { "dst": "0.0.0.0/0", "gateway": "192.168.9.254", "device": "br-lan", "metric": 10 } ],
  "rules": [ { "priority": 1100, "table": 100, "fwmark": 256 } ]
}
```

* `mac` is either a literal six-octet unicast address or `netid:<KEY>`. The
  device model uses the reference form for every wired port, because a MAC is
  per-unit identity and must not reach git (AGENTS rule 4): S15netid derives it
  from the eMMC serial into `/run/v5/netid.env`, and `v5netd --netid` resolves
  it at load. An unresolved reference is skipped with a warning, never a
  conflict - the interface keeps the kernel's address. A link's address is
  written **before** it is enslaved: the kernel takes a bridge's address from
  its lowest member otherwise (measured 2026-11-13), and the write needs the
  link down (`EBUSY` while up, same measurement).
* Kinds: `physical` (never created or deleted), `dummy`, `veth`, `bridge`, `vlan`.
* A veth peer is created implicitly by the veth link; declaring it as `physical` documents it.
* `ownership.addresses` enables reaping of static addresses on interfaces that have declared
  addresses; dynamic (DHCP) and IPv6 link-local addresses are never reaped.
* `ownership.links` enables reaping of v5-created links (dummy/veth/bridge/vlan) that are no
  longer declared. Physical devices are never touched.
* Routes written by v5netd carry protocol 200; rules live in the range from
  `rule_range.priority_min` to `priority_max` (default 1000..1999). A route may
  declare `"onlink": true` when its gateway is outside every prefix the
  interface holds (`RTNH_F_ONLINK`); the flag is part of the route's identity
  here, so a route without it does not converge against one that has it, and
  the arbiter copies the incumbent's flag when it moves the bearer's default
  ([ADR-0021](../../docs/archive/adr/0021-uplink-probe.md)).
* `arbiter.probe` is the default-path arbiter's own observation
  ([ADR-0021](../../docs/archive/adr/0021-uplink-probe.md)): one ICMP echo per
  `interval_ms` to the uplink route's gateway, bound to the uplink device,
  folded with `fail_threshold` losses to a demotion and `rise_threshold`
  answers to a promotion. The target is never declared here - it is the
  plan's gateway - and the block is off when absent (a lab model probes
  nothing). Bounds are enforced by the parser: interval 200..60000,
  `timeout_ms` below the interval, thresholds 1..10.

## v5.nft.v1

`zones` map a role to interfaces, an input service allow-list, an optional
`forward_to` list and an `isolate` list. `masquerade` on a zone adds source NAT
on its interfaces. `port_forwards` need `proto`, `listen_port` and `to`;
`extra_rules` add one statement to `input` or `forward`. Input and forward
default to deny; output is accept.

The tracked `nft.json` is the device's real surface: `S35lan` applies it at
every boot. `port_forwards` is empty on purpose - the P3 demo forward would
have opened a LAN host's port 80 to the carrier - and the `guest` zone is in
the shipped model since ADR-0022: `isolate` names `lan` and `usb`, its input
allow-list is the pool's needs (`dhcp`, `dhcpv6`, `dns`, `icmp`) and its only
forward target is `wan`. The rendered rules are what a guest cannot do: no
`ssh`, no `http`, and an explicit `iifname "br-guest" oifname "br-lan" drop`.
That wall is a routed hop, which is why it holds with the next sentence true: no rule
here sees a bridged frame, and none is meant to. The kernel hands a bridged IP frame to
`forward` under its bridge *port's* name only while `net.bridge.bridge-nf-call-iptables`
and `-ip6tables` are 1, and `net.json` sets both to 0 - a zone's bridge is one L2
segment, so two LAN clients reach each other without passing this chain
([lan-clients-cannot-talk](../../docs/investigations/lan-clients-cannot-talk.md)).

## v5.dhcp.v1

`pools` describe one DHCP range each (network/prefix, range, gateway, DNS,
lease time). `static_leases` must sit inside a pool subnet and outside its
dynamic range. `upstream` lists DNS servers; two or more enables `all-servers`
(fastest answer wins).

This model feeds v5dhcp, which renders the dnsmasq configuration S35lan starts
(since alpha.27.dev.5, so the paragraph that said "dnsmasq is not packaged" is
gone - it was true through alpha.26). The rendered file carries one
`dhcp-range` per pool, its own options, the RA/DHCPv6 lines for the `ipv6`
pools and `interface=` for every interface listed above; the carrier resolver
is **not** here, because it changes per dial - S35lan writes it as
`/data/v5/dnsmasq.d/upstream.conf`, an include, so the model stays
per-dial-free.

A pool's `dns` must name an address the box owns on that pool's interface: it
is handed out as option 6 (or `option6:dns-server`), and a resolver nobody
answers on is worse than none (`tests/unit/test_p3net.py` asserts the pair).
The guest pools (`guest`, `guest6`) are the guest segment's; see
[ADR-0022](../../docs/adr/0022-guest-plane.md).

## v5.qos.v1

`enabled`, `upload_kbit` (applied to every `wan_devices` member's egress)
and `download_kbit` (every `lan_devices` member's egress), with the
`fq_codel` leaf's `limit`/`target_ms`/`interval_ms` and the shaper's
`burst_ms`. The shipped file is **off**: a fresh box keeps the kernel's own
queueing until an operator writes `/data/v5/etc/qos.json`, which v5qos prefers
when it exists. Rates are kbit/s and `0` means "no limit, and remove what a
previous limit installed".

The LAN side names the bridge's **member ports** (`eth0`, `ap-mld0`), not
`br-lan`: a forwarded frame leaves through its port, so a discipline on the
bridge would only shape what the box originates. v1 is aggregate per device -
one class, no classifier - because the running kernel builds no `NET_CLS_*`;
per-client limits need a kernel fragment and marks from `v5nft`. Owner page:
[qos-shaping.md](../../docs/archive/reference/qos-shaping.md), decision:
[ADR-0031](../../docs/archive/adr/0031-egress-shaping.md).

## v5.wan.v1

Each profile binds a device, gateway, routing table, fwmark, metric and
priority, plus a probe (`dns`, `tcp` or `icmp`) with rise/fail thresholds.
`stickiness_ms` keeps a healthy incumbent before a better profile takes over.
The active profile is published as an atomic plan file that v5netd consumes.

**Not started by any boot script.** `v5wan` is built and shipped, and this
document is the vocabulary it was designed around, but [ADR-0020](../../docs/adr/0020-default-path-arbitration.md)
replaced the fwmark design with a policy file and one metric, and
[ADR-0021](../../docs/archive/adr/0021-uplink-probe.md) put the probe that row 28 needed
inside `v5netd` instead. Nothing reads `wan.json` on the device today: it is a
validated design, not a running component.
