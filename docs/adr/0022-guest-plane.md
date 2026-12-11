# ADR-0022: the guest plane is a second bridge, not a second firewall

> Status: **accepted 2026-11-17** by the Lead for matrix rows 29 (guest isolation) and
> 41 (guest BSS). It replaces the "blocked on the missing switch" reason that
> stood in both rows with a mechanism this board can actually run.

> V6 applicability: V5 userspace only - historical for V6; `br-guest`, `net.json` and `hostapd-guest.conf` are the V5 network plane, which V6 replaces with netifd/fw4.

## Context

A guest network on this box has to answer one question: *can a visitor reach
the management plane?* - and the answer must be no for SSH, HTTP, the netd
socket and the LAN's own hosts, while the visitor still gets an address, a
resolver and the internet.

The first plan for row 29 was a DSA port split: four LAN ports, one of them a
guest VLAN. The 2026-11-16 read-only probe killed that plan - the board has no
Ethernet switch at all (empty `mdio-bus`, `gsw@0` never binds, a 27-address
scan times out, `br-lan` has always been two MACs;
[dsa-an8855.md](../investigations/dsa-an8855.md) E10) - and
[hardware-driver-gaps.md](../archive/reference/hardware-driver-gaps.md) already names
the replacement: a VLAN on the one LAN port, or a guest BSS.

There is no VLAN to build either: the wired side is one jack, so the only
surface two parties can share is the access point. That is what this decides.

## Decision

**A guest is a station on a second SSID, on a second bridge of its own, with its
own address, its own pool and its own zone - and the box's services are simply
not services for it.**

1. **One BSS, one bridge.** `br-guest` is a bridge in the network model
   (`configs/net/net.json`) with `192.168.10.1/24` and `fd00:10::1/64`, its
   own derived MAC (`netid:GUEST_MAC`, so a guest segment never presents the
   LAN's identity). The model's author is the netlink writer
   ([ADR-0007](../archive/adr/0007-network-single-writer.md)); the bridge exists from boot.
2. **The guest BSS is its own hostapd process**, on one more AP interface of
   the 2.4 GHz radio (`ap-guest`), rendered from
   `configs/wifi/hostapd-guest.conf` with its own secret
   (`/data/v5/secrets/wifi_guest_psk`). It is deliberately *not* a third link
   of the LAN's MLD: extra links would put guest traffic on the MLD that owns
   the LAN's association state, and the isolation is a bridge question. The
   generator refuses to render the guest band without an explicit bridge, so a
   guest BSS can never land on `br-lan` by omission.
3. **One wall, and it is the nft `guest` zone.** *(Amended 2026-11-26; this
   read "two walls, and neither is enough alone", the other being
   `ap_isolate=1` in the guest profile - see the amendment at the end.)* The
   zone drops everything from `br-guest` toward the `lan` and `usb` zones.
   That is a **routed** hop between two bridges, so it never depended on
   seeing a bridged frame. `ap_isolate` is gone from the guest profile:
   guests may talk to each other, and a guest still cannot reach the main
   network or the box.
4. **The allow-list is the pool's needs and nothing else.** The guest zone's
   input services are `dhcp`, `dhcpv6`, `dns` and `icmp`; SSH and HTTP are
   absent, and the input policy is drop. The visitor's resolver is the bridge's
   own address, so the DNS answer the pool hands out is one the zone admits -
   the defect alpha.27.dev.4 fixed for the LAN, closed here by construction.
5. **One dnsmasq serves both segments.** The guest pools (`guest`,
   `guest6`) are two more entries in the same `configs/net/dhcp.json` that
   already renders the LAN's, with a 2 h lease, a `guest` domain and RA on
   `br-guest` (`constructor:br-guest`, `ra-stateless`, RDNSS
   `fd00:10::1`). One DHCP server, one lease file, one owner: a second
   dnsmasq for the guest would be the second writer ADR-0007 exists to prevent.
6. **Forwarding is one rule deep.** `guest -> wan` is the only forward the
   guest zone has; the WAN zone's masquerade covers it because it matches the
   output interface `wwan0`/`eth1`, not the source zone.
7. **The verdict is in the boot log, not in a new health row.** S35lan's last
   line carries `guest=yes|no`, and the section logs each failure with its
   cause (missing bridge, refused vif, refused hostapd, BSS that never joined
   the bridge). No registry row is added: the guest plane is a datapath, and a
   row that reads `unknown` on every box without a guest client would be noise
   rather than evidence.

## What this does not decide

- **Resolving LAN names from the guest.** dnsmasq answers on both interfaces
  and knows the LAN's leases; a guest can therefore resolve a LAN hostname
  (not reach it). Splitting the resolver or filtering answers per interface is
  a policy question this ADR does not answer.
- **A per-guest bandwidth or connection limit.** Nothing shapes traffic.
- **Guest on 5 GHz.** The guest BSS is single-band by design (one process, one
  interface); if 2.4 GHz is congested, moving it is a second experiment.
- **The wired side has no guest port.** One jack, and it is the LAN's.
- **Guest traffic in the bandwidth or soak measurements** (rows 31/32).

## Consequences

- Rows 29 and 41 close together: the isolation is what the BSS exists for, and
  one drill proves both. It ran on 2026-11-17 (alpha.28.dev.3): a station took
  `192.168.10.199` from the guest pool with the guest's router and resolver, a
  page loaded, and the management address did not open - the `input` chain admits
  dhcp, dhcpv6, dns and icmp from `br-guest` and drops the rest, and `forward`
  drops `br-guest -> br-lan` ((local workstation capture)).
- The box has one more radio surface: a second SSID beaconing on 2.4 GHz, with
  its own PSK on `/data`. That is a deliberate, documented exposure - the
  alternative was no guest plane at all.
- `br-guest` is a permanent part of the model, so `v5netd` reconciles an
  interface that most boxes will never see traffic on. Its cost is one bridge
  and two addresses.

## Amendment 2026-11-26: one isolation, and each network connected inside

> **Decided 2026-11-26 by the Lead.** The only isolation the box keeps is
> between the guest network and the main network. A device on a LAN port is
> part of the main network, and **both networks are connected inside**:
> clients of one reach each other.

**What was wrong with decision 3 as written.** Its reason for `ap_isolate`
was that "nft cannot see two stations talking". On this kernel nft saw every
bridged frame: the g18 kernel is built with `CONFIG_BRIDGE_NETFILTER=y`, whose
default hands each bridged IP frame to the inet `forward` chain under its
bridge port's name, and there the drop policy ate it. So the wall that was
supposed to be invisible was a wall around *every* client - two LAN clients
could not reach each other either, and nothing on the box streamed to
anything
([lan-clients-cannot-talk](../investigations/lan-clients-cannot-talk.md)).

**What changed.**

1. `ap_isolate` is removed from
   [hostapd-guest.conf](../../configs/wifi/hostapd-guest.conf). It isolated
   the guests from each other, which is not an isolation anyone asked for.
2. The network model sets `net.bridge.bridge-nf-call-iptables` and
   `bridge-nf-call-ip6tables` to 0 ([net.json](../../configs/net/net.json)),
   so a zone's bridge is the one L2 segment this ADR assumed it was.

**What did not change, and why it holds.** The guest is kept from the main
network by the `forward` chain's `iifname "br-guest" oifname "br-lan" drop`
and its `usb0` twin, and from the box by the input allow-list - all on a
routed hop, by zone name. Reproduced on a host kernel 6.18 with the box's own
installed ruleset and both calls at 0: a guest client reaches neither a LAN
client nor the box's TCP 443, reaches the box by ICMP (admitted), and two LAN
clients reach each other over IPv4, IPv6 and TCP
((local workstation capture)).

**Consequences.** Row 29's claim narrows to what its title always said - the
visitor reaches the internet and not this box - and no longer includes
"visitor does not reach another visitor". [The drill](../runbooks/guest-isolation-drill.md)
gains one check, that two guest stations reach each other, which needs two
stations and is not yet recorded. The wired side is unchanged: one jack, the
LAN's.
