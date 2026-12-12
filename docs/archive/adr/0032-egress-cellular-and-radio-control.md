# ADR-0032: the modem, the radio and the egress are documents their owner applies
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0032-egress-cellular-and-radio-control.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-20** (Lead).

## Context

[The capability inventory](../../reference/capability-inventory.md) read
`absent` on the three capabilities this round exists for, against a vendor
image and a V4 firmware that both had them:

| capability | vendor | V4 | V5 before this round |
|---|---|---|---|
| network mode (5G/4G), SA/NSA | `AT+erat`, `ql_nw_set_nr_disable_mode` | `AT+ERAT`, MIPC `0x042d` | absent |
| band lock | `libqlril ql_nw_set_band_mode` (MIPC `0x0433`) | the same, bitmaps | absent |
| cell lock | `AT+EMMCHLCK` | the same | absent |
| WiFi band / channel / width | hwifi dat files, `wifimgr` | hostapd keys per band | SSID only; a band was refused |
| MLO on/off | `MldGroup` per BSS | `MldGroup` | fixed at boot by S35lan |
| multi-WAN modes | `quecadp.ko` + `link_detection` | `wan_agg.sh`: fwmark + sport cut | `prefer=bearer|wire` only |

Three facts made the shape of the round (measured on the box 2026-11-20, not
read from a document):

- **the AT channel V5 already owns answers the vendor's own AT set.** Over MIPC
  msgid `0x0003` (TLV `0x8100`) this modem answers
  `AT+ERAT=3` -> `+ERAT: 7,0,3,0,0` (LTE only), `AT+ERAT=15` -> `+ERAT:
  11,0,15,0,0` (NR only), `AT+ERAT=19,0` -> `+ERAT: 11,0,19,0,0` (the
  shipped "5G preferred"), and `AT+EMMCHLCK=1,11,0,533070,838,0` -> `+EMMCHLCK:
  1,11,7,533070,838,0`. The third field of `AT+ERAT?` is the setting, which
  is what a read-back needs.
- **band lock has no AT face.** The vendor's only path is MIPC `0x0433` with
  three bitmaps (UMTS 4 B, LTE 32 B, NR 128 B, 8-byte-aligned TLVs; band *n* is
  bit *n-1*, NR 1..96). V4's `mipc_cellular` is the reference implementation,
  and it is the "168-byte structure" the inventory names. `AT+QNWPREFCFG` does
  not exist on this modem (`+CME ERROR: 4`), so a Quectel-style port would be
  invented rather than ported.
- **weighted multipath is real on this kernel.** One default route with two
  weighted next hops (`nexthop via <wire> dev eth1 weight 60 nexthop via
  <bearer> dev wwan0 weight 40 onlink`), with
  net.ipv4.fib_multipath_hash_policy=1 so the hash sees the flow's ports,
  carried 7822 B on the wire and 3476 B on the bearer over 200 UDP flows - 69/31
  for a 60/40 weight. The ratio is the kernel's flow hash, not a byte counter:
  a handful of flows land anywhere, and a single long-lived flow takes one
  exit. Neither prior system used this mechanism (V4's engine never loaded and
  its fallback cut source ports), so it is V5's to take rather than to copy.

## Decision

1. **Each capability is one document its owner already reads**, and the owner
   judges it - the [ADR-0030](0030-control-plane.md) pattern, extended:
   - `/data/v5/etc/modem.json` (`v5.modem.v1`), owned by
     [v5modemd](../../../src/lg6151m-modemd/lg6151m-modemd.c) - the only process that speaks
     AT/MIPC. `doc check|apply|show` is its whole interface; `apply` reads
     every value back and forks the `CFUN 0/1` re-attach a RAT or SA/NSA change
     needs, because rewriting `AT+ERAT` alone does not move a camped modem
     (V4 measured it on 2026-10-09; measured again here).
   - `/data/v5/etc/wifi.json` (`v5.wifi.v1`), already the WiFi document: it
     gains `bands.{2g,5g}.{enabled,channel,width}`, `mlo.enabled` and
     `guest.enabled`. The renderer turns them into hostapd keys; S35lan reads
     the same keys from `wifi.env` for the topology (a band off, or MLO off).
   - `/data/v5/etc/wan.policy` (key=value), owned by
     [v5netd](../../../src/v5netd/v5netd.c): `mode=` one of the five,
     `weight=` the wired share, `wire=`/`bearer=`. `prefer=bearer|wire`
     stays as the two-mode alias, so an image whose `wan.env` predates this
     reads exactly as it did.
2. **The five egress modes are level-driven and mean what they say.**
   `cellular_only` and `ethernet_only` **remove** the other exit's default
   route (no fallback - that is what `preferred` is for); the two preferred
   modes keep both and move the bearer's metric (ADR-0020/0021 unchanged);
   `split` installs one multipath default with the weights as next-hop
   weights, and falls back to `cellular_preferred` while the wire has no
   address or its probe says DOWN. The boot script (S36wan) reads the same
   document, so the wired default is not installed at all in
   `cellular_only`, and the control's applier re-runs S36wan when a mode
   change needs the route back.
3. **A control's proof is its owner's answer, including the wait.** The egress
   applier writes the runtime policy, SIGHUPs v5netd and polls its status until
   the mode the daemon reports is the mode the document asked for; the cellular
   applier prints the modem's read-back (RAT setting, `nr_disable_mode`, cell
   lock). A page that changes a band re-runs S35lan - the AP bring-up's owner -
   instead of growing a second implementation of it.
4. **The API is the five-mode document, not five endpoints.** `wan` and
   `modem` join the control plane as domains (`GET/POST/DELETE
   /api/v1/control/<domain>`), so the audit ledger, the revert, the CSRF and
   the session rules are the ones ADR-0030 already owns.

## Consequences

- One fact, one place: the mode is the document; the boot script, the daemon
  and the page all read it. A band or a lock the modem keeps in RAM is
  re-applied at every modem bring-up, because the document - not the modem's
  memory - is the truth.
- `cellular_only`/`ethernet_only` are destructive by design: they delete a
  route another writer installed (S36wan's, or the modem's). The mode document
  is the operator's instruction to, and leaving the mode restores it - the
  bearer's gateway is saved across the mode, and S36wan re-installs the wired
  one.
- The cellular domain refuses what the hardware cannot do rather than offering
  it: `4g_preferred` is **not** a mode (no proven AT value; V4's own "4G
  优先" sent the same code as "5G 优先", so it never worked there either), and
  a document that asks for a band lock and a cell lock at once is a 400.
- Band lock's proof is the modem's acceptance plus the serving band, not a
  read-back: this modem has no getter for the mask. The reference page says so
  where an operator reads it.
- The WiFi radio on the unit this round ran against does not probe
  (`mt7996e: Failed to get patch semaphore`, `/sys/class/ieee80211` empty), so
  the WiFi half is proved by host tests, by the rendered hostapd configs and by
  the document's own contract - **not** by an association. The inventory row
  stays honest about that.
- Two defects were found by the round's own tests and fixed in it: the
  multipath parser was wrapped in `#ifdef RTA_MULTIPATH`, but RTA_MULTIPATH is
  an enum constant, so the block compiled away and the split route was
  re-installed on every reconcile (measured: one `route.del ... No such
  process` per pass); and the same guard hid RTA_MARK, so a route's fwmark was
  never read.
- `v5wifi-apply.sh` was tracked and never installed (measured on dev.12:
  absent from `/usr/sbin`, so a `wifi` POST had nothing to run). The image
  build now installs `rootfs/usr/sbin/*.sh`, which is also how
  `v5wan-apply.sh` reaches the box.

## Alternatives

- **A vendor-style single "cellular" page with AT passthrough.** Rejected: an
  AT passthrough is a root shell with a smaller surface; the document keeps the
  refusal in the code that owns the channel.
- **fwmark + source-port splitting (V4's shape) for the ratio mode.** It needs
  an nft classifier and `CONNMARK` per flow, and V4's own note records that
  its kernel engine never loaded. The kernel's multipath hash is one route and
  one sysctl; measured working on this box.
- **A second AP bring-up script for the runtime.** Rejected in favour of
  re-running S35lan: the boot path and a page then cannot disagree about what
  "band 2.4 off" means, and there is one implementation to prove.
