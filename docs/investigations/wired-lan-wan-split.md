# The wired ports are split into a LAN and an uplink

> **Symptom.** Until `alpha.16` both GMAC ports were `br-lan` members. The
> uplink port therefore flooded an operator segment into the LAN: one window
> learned **19 foreign MACs** on that port, the bridge forwarding table was
> dominated by neighbours we do not own, and every reboot changed `br-lan`'s
> MAC because nothing supplied one (no NVMEM source), so the LAN identity
> moved under the operator's feet.

## What was measured before the change

Rehearsal on the running `alpha.16` image, 2026-11-13, no flash:

- `brctl showmacs br-lan` listed 19 foreign MACs on port 2 (the 2.5G port);
- the same segment sends RSTP BPDUs every two seconds - bridge id `80:00`
  followed by the operator switch's own address - and an operator PDU with
  ethertype `0x8918`, and no DHCP offer,
  EAPOL frame or VLAN tag in the same window - an access port on someone
  else's switch, not a network we may bridge;
- `brctl delif br-lan eth1` alone dropped the learned set to the PC's MAC and
  the PC kept pinging 6/6, so the split costs the LAN nothing;
- setting the bridge MAC explicitly and then adding `eth0` kept that MAC
  (`brctl addif` after `brctl setmac`), which is the order `S35lan` now uses;
- the two jacks are told apart by PHY id, not by cable:
  [board-facts section 6](../reference/board-facts.md).

## The design

Three boot scripts, one owner each. The declarative layer (`v5netd`,
`v5wan`, `v5dhcp`) is still host-tested only and is not on this path.

### `S15netid` - a stable identity per port

Derives both MACs from the eMMC serial, so they survive a flash and a
power cycle without a configuration file:

```
octets = first 5 bytes of sha256("v5-lg6151m:<serial>:<port>")
MAC    = 02:octets...        # locally administered, unicast
```

It refuses a multicast or locally-administered-collision address, sets each
MAC while the link is down (`ip link set ... address` fails with
`SIOCSIFHWADDR: Resource busy` otherwise), reads it back, and records what it
did in `/run/v5/netid.env`: `SERIAL`, `SRC=derive|conf|none`, `LAN_MAC`,
`WAN_MAC`. A `/data/v5/etc/netid.env` may pin the values instead; the source
of the current identity is always in that file, never assumed.

Measured: the file carries the eMMC serial, `SRC=derive` and one derived MAC
per port; the host-side derivation and the device-side one agree byte for byte,
and the pair has been identical on every boot since (the values stay in
`/run/v5/netid.env` and are not published here).

### `S35lan` - the LAN port owns the bridge

`PORTS="eth0"`: the bottom 1G jack is the LAN port. The bridge takes
`LAN_MAC` from `/run/v5/netid.env` **before** the port is added, so
`br-lan` is the same box every boot. Its DHCP server writes leases to
`/data/v5/run` (falling back to `/run/v5`), so a client keeps its address
across a device reboot, and the lease carries two resolvers: the bearer's
own DNS and `223.5.5.5` as the one that survives a bearer re-dial. The boot
line that states the whole result is:

```
lan: done eth0:carrier=1 br=br-lan wifi=ap-mld0
```

### `S36wan` - the uplink port is not a bridge member

`eth1` (top 2.5G jack) belongs to this script alone: it is removed from
`br-lan` if an older image put it there, flushed, brought up, and then
configured from `/data/v5/etc/wan.env` (`WAN_ENABLE`, `WAN_MODE=static|dhcp|none`,
`WAN_ADDR`, `WAN_GW`, `WAN_DNS`, `WAN_MTU`, `WAN_METRIC`).

Two rules make it safe to ship before the portal client exists:

1. **No file, no address.** Without `wan.env` the port stays up and
   unaddressed - the honest state while the uplink needs a login we cannot
   perform. The boot line is `wan: no /data/v5/etc/wan.env; port stays up and
   unaddressed`.
2. **The bearer keeps the default.** The uplink route is installed at
   `WAN_METRIC` (default 100) against the bearer's metric 0, so a static
   uplink address never steals the path the box is actually using. Move the
   two metrics the other way once the portal client lands.

Addresses that overlap the LAN (`192.168.9.0/24`) or the bearer subnet are
refused, and every failure logs and returns 0: a WAN fault must never cost
the LAN, the management channel or the boot.

`WAN_MODE=dhcp` is one bounded attempt (`udhcpc -f -q -n -t 6 -T 5`): it
answers "does this segment hand out leases" once, in the log, and leaves no
daemon behind. It costs 30 s to give up when nothing answers, which is why it
is opt-in.

### The firewall

`configs/net/nft.json` puts `eth1` in the `wan` zone next to `wwan0`:
`udp/68` in, `br-lan -> eth1` forward, and `oifname "eth1" masquerade`. No
other rule mentions the port, so the uplink is reachable from the LAN and
from nowhere else.

## Measured on the shipped image (`5.0.0-alpha.17.dev.2`)

| Check | Result |
|---|---|
| boot chain | `S15netid` then `S35lan` then `S36wan`; `S10network` retired from the build |
| identity | `eth0` and `br-lan` share the derived LAN MAC, `eth1` carries its own derived MAC, `ap-mld0` keeps its vendor-assigned address |
| MAC stability | two consecutive soft reboots, identical MACs, `SRC=derive` both times |
| LAN lease | PC `192.168.9.156/24`, origin `Dhcp`, gw `192.168.9.1`, DNS `198.51.100.1` + `223.5.5.5`, kept across both reboots |
| LAN stability | `ping 300` -> **300 sent, 300 received, 0 lost**, through the WAN probes below |
| internet over the LAN | `/32` pinned to `192.168.9.1`: HTTP **200 / 2,381 B / 76.7 ms** and **200 / 15,444 B / 74.0 ms** |
| uplink kept out of the bridge | `eth1` received 12 packets in 20 s (the segment's own PDUs), transmitted **0**, and `brctl showmacs br-lan` held **one** entry (the PC) against 19 before the split |
| uplink static path | `eth1 198.51.100.77/24`, standby `default via 198.51.100.1 metric 100`, `ip route get 1.1.1.1` still the bearer, DNS in `/run/v5/wan.resolv`, `arping` sent 3 probes (tx +4) and got 0 replies |
| uplink dhcp path | `rc=0` after 30 s, no address, no daemon left behind |
| disable / restore | `WAN_ENABLE=0` and a removed `wan.env` both leave `eth1` with no address, one default route, and no resolver file |

The uplink tests prove the code path and the bookkeeping; the wall address
itself is a documentation placeholder (`198.51.100.0/24`), because the real
uplink needs a login this round does not implement.

## Measured again on `5.0.0-alpha.23`, 2026-11-16: a segment that should serve DHCP

The 2026-11-13 rehearsal could only prove the DHCP mode as a *correct refusal*,
because that segment was an operator access port with no server behind it. This
round the top jack was cabled to a port that is supposed to hand out leases and
reach the internet, and the SIM was out at the same time
([why that matters](../investigations/sim-absent-and-bearer-supervision.md)), so
nothing but the wire could carry traffic. What came back is a defect at the far
end, not in the box:

| Check | Result |
|---|---|
| `eth1` link | carrier 1, **1000/full**, PHY RTL8221B (`mdio-bus:07`); phylink configures `phy/sgmii` at 1G and `phy/2500base-x` at 2.5G |
| boot ordering | the PHY probes at 31.8 s and the link is up at 34.9 s, while `S36wan` runs at 31 s: its carrier line reads 0 and the first DISCOVERs go out before the link exists |
| DHCP, four attempts (6, 3, 4 and 6 DISCOVER) | no offer, no address, no `/run/v5/wan.resolv`; the longest ran the full 30 s |
| `eth1` RX from that segment | **0 packets in 40 minutes**, across a link bounce and a cold boot |
| ARP probes to the `.1` of eight common subnets | no neighbour resolved |
| `eth1` TX | 18-54 packets counted by the driver - the DISCOVERs and the probes themselves |
| the firewall | already complete: `udp/68` in on `eth1`, `br-lan -> eth1` forward, `oifname "eth1" masquerade` |
| route policy | a WAN default installed at `WAN_METRIC` 100 still loses `ip route get 8.8.8.8` to the bearer's metric 0 |

RX on this lane is not the suspect: earlier in the same boot the PHY had
received 8,232 frames (764,898 B) from the *previous* segment, so the receive
path works at 1G. TX reaching a peer is unproven - this is the first time this
port has had a peer that would answer at all.

Two explanations survive, both at the far end: that port does not serve DHCP (a
router's WAN port, or a switch port whose server is on another VLAN), or the
cable corrupts frames so the PHY drops them before the MAC - which also reads as
rx 0 with no crc error, because the MAC never sees a frame. Swapping the cable,
or plugging a laptop into the same segment, tells the two apart in a minute.

The last row is the design working as documented - and the reason the two
metrics have to move together with the portal client, never before it: while the
5G bearer holds a default at metric 0, a perfect lease on this port would still
be ignored.

## What this does not cover

- **The portal/authenticator.** The uplink is a fixed address plus a login;
  this round stops at "the port holds the operator's address and a standby
  route". Until the client exists, the uplink cannot carry traffic.
- **A DHCP lease from that segment.** It is static, so the DHCP mode was
  measured as a correct refusal, not as a lease.
- **The 5G data plane is still vendor-assisted.** Every test above rode the
  5G bearer for internet, and that bearer's bring-up still runs
  `ccci_fsd` and `ccci_rpcd_com`
  ([vendor-components](../reference/vendor-components.md)). The wired
  LAN/WAN path itself contains no vendor component: the scripts, the bridge,
  the DHCP server, the firewall and the identity derivation are all ours.
- **Wire-level isolation below the bridge.** The uplink and the LAN are
  separate netdevs on the same MAC block; there is no switch-level VLAN here.

## Reproduce

```sh
# identity and roles
cat /run/v5/netid.env
brctl show br-lan && brctl showmacs br-lan
ip -4 addr show eth1 | grep -c inet      # 0 without wan.env

# the uplink path, without touching the LAN
printf "WAN_ENABLE=1\nWAN_MODE=static\nWAN_ADDR=198.51.100.77/24\nWAN_GW=198.51.100.1\n" \
    > /data/v5/etc/wan.env && /etc/rc.d/S36wan
ip route get 1.1.1.1                      # still the bearer
rm -f /data/v5/etc/wan.env && /etc/rc.d/S36wan   # back to unaddressed
```

## Evidence

- (local workstation capture) - pre-state and the
  rehearsal that chose this design;
- `04`, `08`, `11` - boot state, counter deltas, the curl numbers;
- `10` - the 300-packet ping;
- `12`, `13` - the two reboots and the uplink probes.
