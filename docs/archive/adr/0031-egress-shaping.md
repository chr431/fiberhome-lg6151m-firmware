# ADR-0031: egress shaping is a document, applied through tc, judged by the kernel
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0031-egress-shaping.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-20** (Lead).

## Context

[The capability inventory](../../reference/capability-inventory.md) row 39 read
"absent: no tc, no shaping" against a vendor image that shaped traffic with
tc, cgroup limits and a flow ACL. It has no checklist row of its own: the
parity matrix froze at 74 rows before this capability was named, so the owner
page and this ADR carry the state until a Lead-signed matrix review adds one. Two facts changed the shape of the problem
when the gap was worked (2026-11-20, measured on the box):

- **the kernel was never the obstacle.** `6.18.44-v5` carries
  `CONFIG_NET_SCH_HTB=y` and `CONFIG_NET_SCH_FQ_CODEL=y`, and
  `htb_qdisc_ops` is in `/proc/kallsyms`;
- **the encoder was.** The `tc` in the image - iproute2 6.18.0, built static -
  resolved every qdisc, class and filter module through
  `dlsym(dlopen(NULL))`, and musl has no dlopen in a static link. It knew no
  qdisc option at all: `tc qdisc add ... root htb default 1` answered
  `Unknown qdisc "htb", hence option "default" is unparsable`, and
  `tc qdisc show` printed `[Unknown qdisc, optlen=64]` for every fq_codel.
  The long form is [the investigation](../../investigations/tc-static-registry.md).

Nothing in the tree read a limit, nothing rendered one, and nothing noticed if
the kernel stopped agreeing with it - the same blind spot `port-surface.md`
F4 found on the firewall.

## Decision

1. **A declarative document owns the limits** (`v5.qos.v1`): the image ships
   `configs/net/qos.json` **off**, and an operator's copy lives at
   `/data/v5/etc/qos.json` and is preferred when it exists. `upload_kbit`
   shapes each `wan_devices` member's egress; `download_kbit` shapes each
   `lan_devices` member's egress. A device with rate 0 must carry no v5 root
   qdisc, so turning a limit off *removes* what the limit installed.
2. **`v5qos` is the owner of queue disciplines**, and its verdict is the
   kernel's: it renders `tc` argv, applies it, and judges
   `tc -o qdisc show` / `tc -o class show` - kind, handle, parent and the
   class rate. It publishes `net.qos_ok` and `net.qos`, repairs a drift
   behind a gap and a per-hour ceiling, and publishes **nothing** when the
   answer does not parse, so the row reads unknown rather than a fake ok.
3. **tc is the canonical encoder**, as `nft` is for `v5nft`: the decision is
   the model's, the message encoding is the tool's. Addresses, routes, links
   and rules stay `v5netd`'s single writer ([ADR-0007](0007-network-single-writer.md));
   nothing here touches them.
4. **The image's `tc` is built dynamic** with `-Wl,--export-dynamic`, and the
   build fails if the staged binary lacks the registry or the loader
   (`tools/build/iproute2_build.sh`). Every other staged binary stays static.
   The box already carries the musl loader for hostapd and nft, and nothing in
   the boot path runs `tc`.
5. **v1 is aggregate per device, and says so**: one class per device, not per
   client (the running kernel sets no classifier at all -
   `CONFIG_NET_CLS_FW/U32/FLOWER` are unset - and a class nothing can be
   classified into is a decoration), and no cross-port aggregate (a bridge's
   forwarded frames leave through its member port; summing two ports would need
   an `ifb`, which this kernel does not build). *The second half was superseded
   the same day by the amendment below: the kernel now builds the ifb, and the
   limit can be placed on the path instead of the port.*

## Consequences

- Row 39 becomes **partial**: aggregate egress limits and the kernel's own AQM
  are real and measured; per-client limits and ingress policing are not, and
  the row says which is which.
- Per-client shaping is a kernel-fragment change (`NET_CLS_FW` +
  `NET_ACT_POLICE`) plus a marking model in `nft.json`, not a code rewrite of
  this ADR; it is named in the reference page as the next step.
- A WAN device that is recreated (the modem re-dials) loses its discipline; the
  daemon re-applies it on the next cadence tick, which is why the fact is
  judged every 15 s rather than written once at boot.
- The GUI has no page for this document yet; the capability is an SSH action
  until one is added, exactly as the forwards overlay was.

## Amendment 2026-11-20: the limit can belong to the path

The Decision above fixed *who* shapes and *how it is judged*, and left the shape
to one queue per device - with its cost stated in point 5: a bridge forwards out
of a member port, so two LAN ports meant two limits. The **aggregate** shape was
added the same day and changes two facts:

1. **one queue, on the path.** Download traffic bound for any bridge member is
   mirrored off the uplink's ingress into one `ifb` (`qdisc ingress ffff:` plus
   one `matchall` redirect), shaped there once with htb + fq_codel, and put back
   on the device it arrived on: `ifb_ri_tasklet` restores `skb_iif` and sets
   `tc_skip_classify`, so the redirect cannot loop and rp_filter sees the
   original input device. Upload is shaped on the uplink's own egress. Every
   port and every client therefore shares one limit, which is what "the house
   has 100 Mbit" means.
2. **the path is a fact, not a device list.** `"uplink": "auto"` reads the
   default route out of `/proc/net/route` - the table the arbiter installs into
   ([ADR-0020](../../adr/0020-default-path-arbitration.md)) - so the limit follows the
   path when it moves, and the device it left is left with no qdisc. A default
   route through a device the document does not list is published as
   `no-uplink`/`path-unlisted`, never as a green fact about an unlimited box.

The split [ADR-0007](0007-network-single-writer.md) draws is sharper, not
weaker: **v5netd owns link state** - `configs/net/net.json` declares `ifb0` and
holds it up, exactly as it holds `eth1` up - and **v5qos owns queue
disciplines**, including the ingress qdisc and the filter that feed the stage.
The kernel's half was a fragment: `CONFIG_IFB`, `CONFIG_NET_SCH_INGRESS` and
`CONFIG_NET_CLS_MATCHALL` in `configs/kernel/fragments/20-net.conf`. A kernel
without it cannot make the shape at all, which is why the mode shipped with the
kernel and not before it, and why the daemon reads `stage-down` rather than
pretending.

Both shapes stay in the document, because they answer different questions: a
rate per port (per-device) and a rate for the household (aggregate). One
document carries one of them; the parser refuses the other's keys rather than
ignoring them.
