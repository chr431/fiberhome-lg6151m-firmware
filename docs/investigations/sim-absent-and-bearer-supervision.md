# A pulled SIM leaves a dead bearer advertised as the default path

> **Symptom.** With the SIM taken out of a running box, nothing changes for a
> long time: `wwan0` keeps its address, keeps the metric-0 default route, and
> every packet the box sends goes into a modem that is no longer registered.
> Nothing logs the event, and the state bus has no fact that could carry it.

Measured on `5.0.0-alpha.23` (kernel `6.18.44-v5 #28`), 2026-11-16, with the
device lock held; raw data in (local workstation capture)
(`05-sim-absent.txt`, `11-sim-state.txt`, `14-post-reboot-nosim.txt`).

## The SIM pulled while the box was running

| Fact | Value |
|---|---|
| `AT+CPIN?` | `+CME ERROR: 10` - SIM not inserted |
| `AT+CSQ` | `+CSQ: 99, 99` - no signal to report |
| `AT+CREG?` | `+CREG: 0,2` - searching for an operator |
| `wwan0` | still up, still `10.3.175.237/30`, still `default via ... onlink` |
| traffic | `ping -I wwan0 8.8.8.8` - 3 sent, 0 received |
| daemons | `v5rpcd`, `v5mdfs --serve`, `v5mdboot` alive, `md1:4` |
| state bus | `network:{}`, `modem:{}` - no bearer fact exists to go stale |
| log | no line anywhere; the bring-up script exited when the call came up |

The modem itself behaves: it drops registration and says so on the AT channel.
What is missing is everything above it. `v5modem-up.sh` dials once, configures
`wwan0` and exits 0; no process re-reads the modem, no fact describes the
bearer, and the route outlives the call it was made for.

## A cold boot with no SIM is fine

Soft reboot, SIM still out: `rcS` finished in 33 s, `md1:4` was reached in 4 s,
`AT+CSQ` read `99, 99`, the dial returned `rc=3` with the modem's own rejection
in `/data/v5/logs/modem-up.log`, and the box came up with **no bearer, no
address and no default route at all**: only `br-lan` and `usb0` had routes. LAN,
WiFi, DHCP and SSH were untouched.

So a reboot is the current recovery path for a dead bearer - and the honest
state is the one a boot produces, not the one a runtime SIM pull leaves behind.

## Why it matters beyond the modem

A stale metric-0 default route is not a private modem problem: it is a claim
that the box has internet. Anything else that could carry traffic loses to it.
Measured in the same window, with a default installed on the 2.5G uplink at
`WAN_METRIC` 100: `ip route get 8.8.8.8` still named `wwan0`, and only removing
the bearer's own default made the uplink win
([the split record](wired-lan-wan-split.md), section "Measured again on
`5.0.0-alpha.23`").

The failure is therefore double: the box black-holes its own traffic, and a
working uplink cannot take over while the corpse holds metric 0.

## What this asks for

Not implemented this round; recorded so the next one starts from the
measurements.

1. **A bearer fact on the state bus** - the modem's registration and the
   bearer's identity belong in `state.json` beside `health` and `services`
   ([architecture](../architecture.md) names `v5state` as the owner). Today
   `network` and `modem` are empty objects, which is why nothing could notice.
2. **Withdraw the route with the call** - when the modem drops registration or
   the PDP is gone, the address and the default route must go with it, and come
   back on the next successful dial.
3. **A supervision cadence** - AGENTS section 7 asks for a schedule as well as
   a threshold. The bring-up script's 120 s prove-window is a good shape for it:
   `AT+CREG?` and `AT+CPIN?` are cheap, and the answer decides whether the
   bearer is still a bearer.

The first two are small and testable on the host; the third is a supervisor
decision and needs its own size. None of them should be bolted onto
`v5modem-up.sh`, which owns exactly one dial and nothing else.

## What is not covered

- **A SIM put back in** at runtime was not measured. The modem's own hot-plug
  behaviour decides whether a re-registration needs a redial, a CFUN cycle or a
  modem restart, and none of that is known here.
- **The 5G downlink stall** ([the other investigation](wan-downlink-stall.md))
  is a different failure with the same face: transmit advancing, receive
  frozen. That one is fixed at the ring level; this one is a registration
  event. A supervision that only pings would report both as "no traffic" and
  could not tell them apart, which is why the facts above come from the modem's
  own control plane rather than from a ping.
