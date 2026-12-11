# The egress plan: five modes over the bearer and the wired uplink
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/wan-modes.md`; see [what `docs/archive/` means](../README.md).

The decision is [ADR-0032](../adr/0032-egress-cellular-and-radio-control.md).
ADR-0020 and ADR-0021 own the one-default-at-a-time rule and the wire's probe;
this page owns the document, the five modes and what proves each one.

## 1. The document

`/data/v5/etc/wan.policy`, key=value, 0600:

```
mode=cellular_only | cellular_preferred | ethernet_only | ethernet_preferred | split
weight=30          # the wired share in split mode, 5..95 (the bearer takes the rest)
wire=eth1          # optional; the boot script's own default
bearer=wwan0       # optional; the daemon's compiled default
prefer=bearer|wire # legacy alias for the two preferred modes (ADR-0020)
```

`/run/v5/wan.policy` is the runtime copy the daemon watches; S36wan
writes it at boot from the document (or from `WAN_PREFER` when there is
none), and the control's applier rewrites it when a page saves a mode.

## 2. The five modes, and the kernel object behind each

| mode | what v5netd installs | what it removes |
|---|---|---|
| `cellular_only` | the bearer default at metric 0 | **every** wired default on `wire` (any proto) |
| `cellular_preferred` | the bearer at 0, the wired default as S36wan installed it (usually 100) | - |
| `ethernet_only` | the wired default as S36wan installed it | **every** bearer default |
| `ethernet_preferred` | the bearer at 1000 while the wire has an address and its probe is not DOWN, else 0 | - |
| `split` | one default with two weighted next hops (proto 200, metric 0): `nexthop via <wire> dev eth1 weight <w>` + `nexthop via <bearer> dev wwan0 weight <100-w> onlink`; the bearer's own default moves to 1000 | the individual defaults are left as fallbacks; the multipath route wins by metric |

- **`only` means no fallback.** The other exit's default route is deleted
  and kept deleted for as long as the mode holds; if the modem re-dials, the
  next reconcile removes the route again. That is the difference from
  `preferred`, which is exactly "both paths, one of them first".
- **`split` is the kernel's flow hash.** Linux picks a next hop per flow
  (5-tuple) by weight, so the ratio is a ratio of flows, not of bytes. Measured
  on the box 2026-11-20: 60/40 weights carried 7822 B on the wire and 3476 B on
  the bearer across 200 UDP flows (69/31 - the kernel's hash over a small
  sample, not a byte counter; 40 flows read 72/28). A split with the wire down
  (no address, or a probe verdict of DOWN) is applied as
  `cellular_preferred` and the status says so (`split: false`).
- **The bearer's gateway is remembered** across an `only` mode so returning
  to a cellular mode re-installs the route without waiting for a redial; the
  wired default is S36wan's to put back, and the applier re-runs it when a mode
  change needs one.
- **V4's five names are accepted** (`cell_only`, `cell_prio`,
  `eth_prio`, `eth_only`, `weight`) so a migrated
  configuration keeps its meaning.

## 3. What proves a mode

`v5netd status` answers with an `egress` object:
`{"mode": "...", "weight": 30, "split": true|false, "wire": "eth1", "bearer":
"wwan0", "suppress_wire": ..., "suppress_bearer": ...}` next to the existing
`path` and `probe`. The applier (`v5wan-apply.sh`) writes the
runtime policy, SIGHUPs the daemon, and polls that object until the mode it
reports is the mode the document asked for - bounded at twelve seconds, then it
fails with the daemon's answer. The page shows
`path`/`mode`/`split`/`weight`/`converged`.

A model-level check is part of the host gate: `tests/c/p3net_selftest.c`
builds a two-default kernel state and asserts, per mode, the exact ops
(`route.del` for the suppressed side, the multipath op with weights 35/65,
and convergence when the hop list already matches).

## 4. Limits, stated

- The multipath route lives at metric 0 and the two per-device defaults stay
  below it (100 and 1000); a wired default at metric 0 would tie with it, so
  `split` needs the wire's own default above 0. S36wan installs it at
  `WAN_METRIC` (100 by default), which is why this holds on a shipped box.
- The ratio is per flow: a single long-lived TCP flow takes one exit. That is
  what a kernel multipath is; V4's source-port cut had the same property.
## 4a. The bearer forwards; the 2026-11-20 conclusion was V5's dial (2026-11-23)

The earlier note ("the venue's bearer does not forward") is withdrawn. The same
box and SIM forward once the V5-side configuration is right. Five details were
wrong together:

1. `/data/v5/etc/modem.conf` named an APN this SIM does not forward on. The
   APN is a **device-local value** (never in git); the vendor client and the
   phone use a different one. Since `alpha.37.dev.20` the key is optional: a
   missing, empty or `auto`-valued key dials an all-zero APN field and the
   modem picks its own default bearer (measured on the box: first dial
   answered rc=0), with the first named `AT+CGDCONT?` context as the
   refused-dial fallback.
2. The `0x0201` request carried APN type `0x10`; the vendor's accepted
   request carries `1` (default bearer). `0x10` is an IA/initial-attach type:
   the modem answers result 0 but the context does not forward.
3. The boot dial opened the AT/wwan port; the vendor opens `mipc_wan_cli`
   (ttyCMIPC6).
4. The dial asked for v4v6, while this carrier and the phone use IPv4.
5. After the route was in, the boot script ran `v5modemd doc apply`; its second
   MIPC channel killed the working data call within one ping.

The keep loop also no longer re-dials a live bearer, and a completed bring-up
gets a 15 s quiet window, so a SIM-return decision cannot race the chain that
just dialled. After these changes, `ping 8.8.8.8` is 0 % loss over 120 s, DNS
and TCP work, and a wired LAN client fetches HTTP 200 through the box. The mode
can stay `cellular_only`.

- `v5qos`'s aggregate mode follows the default route
  (`"uplink": "auto"`), so in `split` the upload queue is applied to
  the device carrying the single default route the kernel reports - one of the
  two hops - not to both. That is the honest reading of "the path", and the
  shaping page says which device it is.
