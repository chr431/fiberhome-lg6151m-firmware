# LAN clients could not reach each other: the firewall was handed every bridged frame

> **Symptom.** Several devices hang off the box - a laptop on the wire, phones
> and a screen on the AP - and none of them can stream to another. Casting,
> screen mirroring and media discovery all fail, while every one of them
> reaches the internet.
>
> Measured on `5.0.0-alpha.38`, boot `b9687493`, 2026-11-26, read-only on the
> box and reproduced on a host kernel. Evidence:
> (local workstation capture) (`01-readonly-state.txt`,
> `02-nft-and-ps.txt`, `12-venue-bridging.txt`, `box-ruleset.nft`), which
> carries the record the offline reading of 2026-11-25
> ((local workstation capture)) asked for.

## The question, made testable

"Stream to each other" needs two things that fail independently: a client
must **reach** another client, and it must **find** it - SSDP to
`239.255.255.250:1900`, mDNS to `224.0.0.251:5353`, or the app's own cloud
rendezvous. Both are traffic between two clients of one bridge, so one
question covers them: *does a frame from one port of `br-lan` reach another
port of `br-lan`?*

## What the box ships

`br-lan` is one bridge over the wire port and the AP netdev
(`net.json`: `eth0` and `ap-mld0` are its members). Two LAN clients are two
ports of one segment on `192.168.9.0/24`: no routing, no firewall hop - the
shape in which every home router streams LAN-to-LAN.

The firewall is `table inet v5` from [nft.json](../../configs/net/nft.json):
`forward` has `policy drop`, and its accepts name zone interfaces only -
`iifname "br-lan" oifname "wwan0"`, the same for `eth1`, and the guest's two.
No rule names a bridge port.

## Two facts, read on the box

1. **The kernel hands bridged frames to that chain.** On the box
   `net.bridge.bridge-nf-call-iptables` and `bridge-nf-call-ip6tables` both
   read `1` (`01-readonly-state.txt`). That is the default of a kernel built
   with `CONFIG_BRIDGE_NETFILTER=y`, which the g18 kernel is
   ([20-net.conf](../../configs/kernel/fragments/20-net.conf)); nothing in
   the model or a boot script set the keys.
2. **A bridged frame arrives under its port's name.** br_netfilter runs the
   IP hooks with the *bridge port* as the in and out device, so a laptop-to-
   phone frame enters `forward` as `iifname "eth0" oifname "ap-mld0"`, state
   `new`. No zone rule can match it, and the policy drops it.

With those two facts every pair of LAN clients was isolated from every other -
the same effect the guest zone produces on purpose, here as the side effect of
a default-deny chain.

## Reproduced, with the box's own ruleset

The image's `ip` cannot make a second client to test with (its link-type
parsers are loaded with `dlopen`, which a static binary cannot do, and `ip
netns` wants a `/var/run` the image does not have), so the kernel half was
reproduced on a host kernel of the same generation - 6.18.58, against the
box's 6.18.44 - with `nft -s list ruleset` taken off the box and its dynamic
set elements removed. Three clients stood in for devices: A and B as ports of
`br-lan`, G as a port of `br-guest`, each with what DHCP hands a real client
(`venue-bridging.sh`, `12-venue-bridging.txt`):

| | bridge-nf calls at the kernel's default (1) | both calls 0 (what the model sets now) |
|---|---|---|
| LAN A -> LAN B, IPv4 ping | 100 % loss | 0 % loss |
| LAN A -> LAN B, TCP | no answer | answered |
| LAN A -> LAN B, IPv6 ping | 100 % loss | 0 % loss |
| LAN A -> the box, TCP 443 (a routed input, the control) | answered | answered |
| guest G -> LAN B, ping and TCP | 100 % loss, no answer | **100 % loss, no answer** |
| guest G -> the box, TCP 443 | no answer | **no answer** |
| guest G -> the box, ping (ICMP is admitted) | 0 % loss | 0 % loss |

The first two rows are the defect; the control shows the venue was not
broken; the guest rows are what must not change, and did not.

## What a real device showed, and what it did not

The workstation is itself a LAN client (`192.168.9.120`, on the wire). At
22:08 it could not ping any of the three wireless clients, and an mDNS query
for `_googlecast._tcp` and `_airplay._tcp` and an SSDP `M-SEARCH` each drew
**0** answering clients (`10-lan-before.txt`). That matches the defect - and
so would an empty room: with both calls set to 0 by hand under the device
lock the same measurements did not move (`11-rung2-lan.txt`), and the box's
own neighbour table said why - all three were `FAILED` for ARP, and the box
itself could not ping them. **No wireless client was online**, so the
real-device half was not measured that night; it is recorded as not measured
rather than as a pass. The box was restored to `1`/`1` and the lock released.

**The operator supplied that half the same night**, on `alpha.39.dev.1`,
before 23:45 local: a phone on the AP streamed to the workstation with the
workstation on the wire, and again with it on the box's WiFi - a station to
a device on the wire, and a station to a station. It is their report, not an
instrumented capture: no throughput, latency or discovery trace was taken.

## What changed

- **The model owns the two keys.** [net.json](../../configs/net/net.json)
  `sysctls` gained `net.bridge.bridge-nf-call-iptables: 0` and
  `net.bridge.bridge-nf-call-ip6tables: 0`, so v5netd applies them at boot
  (S16netd) and re-applies them at every reconcile: a box whose LAN stopped
  talking to itself would have to be changed against its own model. Nothing
  in the nft model was written for a bridged frame, so nothing in it loses a
  case it ever had. On the box, `alpha.39.dev.1`, 2026-11-26 23:04 local:
  both keys read `0`, and `v5netd status` reports 6 sysctls with 0 drift
  and 0 failed (`16-verify-after-deploy.txt`).
- **A zone's bridge is one segment, by test.**
  [test_p3net.py](../../tests/unit/test_p3net.py) holds the shipped model to
  the two keys, and to the claim the ruleset rests on: no nft rule names a
  bridge port. The hygiene rule that keeps iptables out of the net model
  learned one exception, written out: the kernel's own name for the hook the
  model switches off, and only at value 0.
- **Guests may talk to each other.** The guest profile carried
  `ap_isolate=1` as "one of two walls", which isolated the guests among
  themselves as well. It is gone
  ([hostapd-guest.conf](../../configs/wifi/hostapd-guest.conf)), by the
  Lead's decision of 2026-11-26: the one isolation the box keeps is the guest
  network against the main network, and both networks are connected inside
  ([ADR-0022](../adr/0022-guest-plane.md), amended the same day).

## Why the guest stays isolated, and what was left alone

The guest is cut off from the main network by a **routed** hop - `br-guest`
to `br-lan` or `usb0` is a route between two bridges, and `forward` drops it
by name - which never depended on the bridge call. The venue's guest rows
show it holding with the call off.

The USB gadget (`usb0`) keeps its zone as [ADR-0016](../adr/0016-usb-device-mode.md)
decided it: a point-to-point management link, with ICMP and SSH to the box
and no forwarding. It is not a client network, and this change did not make
it one.

## Why not an accept rule instead

The alternative was to keep the call on and accept intra-zone bridged traffic
in nft (`meta brifname "br-lan" meta broifname "br-lan" accept`). It would
work, and it would keep conntrack and the whole forward chain on the path of
every frame of a NAS-to-phone stream. A router does not filter an L2 segment
at L3; if the model ever needs to say something about a zone's own bridged
traffic, that is a bridge-family decision to take then.

## What this does not decide

- **The kernel option.** `CONFIG_BRIDGE_NETFILTER=y` is what makes the keys
  exist and default to 1. Turning it off is a kernel-generation change under
  [ADR-0041](../adr/0041-g18-one-field-profile.md) and is not worth a p25
  rebuild for: the model's two keys are the same statement at run time.
- **Wireless-to-wireless on one AP.** It needs no hairpin: mac80211 relays a
  unicast frame whose destination is one of its own stations directly
  (`rx.c`, AP mode, unless `ap_isolate`), so it never reaches the bridge.
- **The traffic plane.** Its per-device counters read the forward chain, so
  LAN-to-LAN frames no longer pass them. That is correct by its own
  definition - what the box forwarded - but a device's number is now smaller
  by whatever it streamed to a neighbour.
- **A client the box can drive.** The image's static `ip` cannot create a
  veth pair, which is why the device-side proof waits for a second client
  rather than being scripted. A dynamic `ip` or a shipped link-type module
  would close that, as the dynamic `tc` closed its own class of gap.

## Open items

1. **The real-device proof** is the operator's, above (2026-11-26). What no
   one has scripted is the venue: the image's static `ip` cannot create a
   veth pair, so a two-client test cannot run on the box by itself, and the
   guest network's own half (a guest streaming to another guest) has not
   been tried.
2. **`bridge-nf-call-arptables`** stays at its default. No arptables rules
   exist, so ARP is bridged untouched; nothing sets the key either way.
