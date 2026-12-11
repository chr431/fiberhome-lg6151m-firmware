# Egress shaping: the limits, the daemon, and what proves them
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/qos-shaping.md`; see [what `docs/archive/` means](../README.md).

The decision is [ADR-0031](../adr/0031-egress-shaping.md); this page is the
contract an operator and the daemon both read. The capability row is
[the inventory](../../reference/capability-inventory.md) row 39. It has **no checklist row**:
the parity matrix froze at 74 rows before this capability was named, so a row
here would need a Lead-signed matrix review, not a quiet addition to
[checklist-state.tsv](../../reference/checklist-state.tsv).

## 1. What exists

| piece | where | what it owns |
|---|---|---|
| the document | `configs/net/qos.json` (image, off) and `/data/v5/etc/qos.json` (operator) | the limits, per role |
| the daemon | `/usr/sbin/v5qos`, unit `v5qos.svc` | reading it, rendering tc, judging the kernel, repairing a drift |
| the verdict | fact `net.qos_ok` (1/0) and `/run/v5/qos.json` (the per-device answer, at most 8 KiB) | what the box actually holds |
| the page | the GUI's `qos` control domain (`#/qos`) | editing the document: stage, judge, one pass, read back |
| the registry rows | `net.qos` (claim) and `service.v5qos` (process) in `configs/health/checks.tsv` | when it is not true, and for how long |
| the encoder | `/sbin/tc`, iproute2 6.18.0, **dynamic** | the netlink message |

## 2. The document (`v5.qos.v1`)

Two shapes, and `mode` says which one the document is. **Aggregate** is what the
image ships, because it is the question a household asks - one limit for
everything, whichever port the traffic leaves by:

```json
{
  "schema": "v5.qos.v1",
  "enabled": true,
  "mode": "aggregate",
  "uplink": "auto",
  "stage": "ifb0",
  "upload_kbit": 45000,
  "download_kbit": 100000,
  "wan_devices": ["wwan0", "eth1"],
  "aqm": { "kind": "fq_codel", "limit": 1024, "target_ms": 5, "interval_ms": 100 },
  "burst_ms": 10
}
```

- `upload_kbit` shapes the egress of **the device carrying the default route** -
  one queue for what the box sends toward the carrier, whichever path that is.
- `download_kbit` is enforced on the **stage**: one `qdisc ingress` on that same
  device, one `matchall` redirect into `ifb0`, and htb + fq_codel on `ifb0`.
  Every LAN port and every client shares that queue, because the queue is on the
  path and not on the ports. `ifb_ri_tasklet` puts each frame back on the device
  it arrived on (it restores `skb_iif` and sets `tc_skip_classify`, so the
  redirect cannot loop, and rp_filter still sees the original input device).
- `uplink: "auto"` reads the default route out of `/proc/net/route` - the table
  the arbiter installs into (ADR-0020). `wan_devices` is then the set of devices
  the uplink may be on: the one carrying it gets the rate and the redirect, and
  every other candidate must carry **nothing**, which is how a path change
  removes the shaper the old device had. A default route through a device the
  document does not list reads `no-uplink`/`path-unlisted` - a red fact about a
  box that is not limited, never a green one about a box that is.
- `stage` names the queueing device (default `ifb0`, which `CONFIG_IFB` creates
  at boot and `configs/net/net.json` holds administratively up). A stage that is
  absent or down reads `stage-down`: an ifb that is not up never starts the
  tasklet that puts a frame back on its way.

The other shape answers a different question - a rate per port, for a document
that wants one (both shapes ship in the same code, one document carries one):

```json
{
  "schema": "v5.qos.v1",
  "enabled": true,
  "mode": "per-device",
  "upload_kbit": 45000,
  "download_kbit": 0,
  "wan_devices": ["wwan0", "eth1"],
  "lan_devices": ["eth0", "ap-mld0"]
}
```

- `upload_kbit` shapes the **egress of every `wan_devices` member** - what the
  box sends toward the carrier. Both paths are listed on purpose: the limit does
  not have to move when the default path switches (ADR-0020's arbiter).
- `download_kbit` shapes the **egress of every `lan_devices` member**. These are
  the bridge's *member ports*, not the bridge: a forwarded frame leaves through
  the port, never through `br-lan`, so shaping `br-lan` would only touch what
  the box itself originates.
- The keys of the other shape are refused, not ignored: `lan_devices` in an
  aggregate document and `uplink`/`stage` in a per-device one are both errors,
  because a document that half-means two things shapes neither of them.
- `0` means "no limit", and a device at 0 must carry **no** v5 root qdisc - so
  turning a limit off removes what the limit installed.
- `enabled: false` is the shipped default and means the same thing for every
  device: the kernel's own queueing stays exactly as the driver set it.
- `aqm` is the leaf: `fq_codel` is the only kind this kernel builds, and the
  parser refuses any other name rather than quietly rendering `fq_codel`.
- Bounds: rate 0..100,000,000 kbit, 1..8 devices, `burst_ms` 1..1000,
  `aqm.limit` 16..65,536, target/interval 1..1000 ms. A name that is not an
  interface name, a device named twice, a stage that is also a shaped device, or
  a rate with no device to carry it is a refusal with a reason.

The operator's copy at `/data/v5/etc/qos.json` wins when it exists and parses;
a broken copy is an **error**, never a silent fall back to the image's default -
a box that shaped by a limit nobody wrote is worse than one that says why.

The GUI's **QoS** page (`#/qos`) edits that same document through the control
plane's `qos` domain ([control-plane.md](../../reference/control-plane.md)): it stages the file,
has `v5qos check` judge it, installs it, runs **one pass** and answers with the
kernel's read-back. The page keeps the keys it does not edit (`aqm`,
`burst_ms`, the note) byte for byte, and it drops the other shape's keys when
the mode changes - the parser refuses a document that carries both. The stage is
not a form field: the image holds `ifb0` up, and another ifb would read
`stage-down`.

## 3. What the daemon does, every 15 s

1. Reads the document (operator's copy first).
2. For every device: `tc -o qdisc show dev X` and `tc -o class show dev X`.
3. Judges it in `qos_core` - `shaped` when the v5 htb root (handle `1:`), its
   `fq_codel` leaf (`10: parent 1:1`) and the class rate are all what the
   document says; `absent` when no limit is declared and no v5 root is there;
   `drift` with a word for which part (`missing`, `no-rate`, `rate`,
   `no-aqm`, `leftover`); `no-device` when the box does not have it.
4. Repairs a drift behind a budget (5 s gap, 60/hour) by rendering the commands
   again - never by trusting the exit status of the write.
5. Writes the whole answer to `/run/v5/qos.json` and publishes `net.qos_ok`.
   A fact value is bounded to 192 bytes (`v5state.h`) and a per-device verdict
   is not, so `net.qos` was refused by the state plane on every tick until
   2026-11-20; the file is what the GUI reads. An unparsable answer publishes
   nothing: the row and the file then keep their age and read unknown, which is
   the truth.

The file is a **verdict cache, and one binary owns it** (audit A25): the
daemon's pass and a GUI `apply` are two processes of `v5qos` writing the same
document shape through the shared atomic writer (pid-suffixed temp, file
`fsync`, rename, directory `fsync`), so last-writer-wins cannot mix formats or
expose a half-written file. A reader stamps it with its age and never treats it
as the source of truth - `net.qos_ok` is the fact, this file is the detail.
This is the sanctioned shape for an answer a 192-byte fact cannot carry
([ADR-0035](../adr/0035-network-plane-target-architecture.md) rule 4: readers
are planes with query APIs, and the sidecar pattern is not multiplied); a new
sidecar file is an ADR, not a convenience.

In aggregate mode the pass resolves the path first (`/proc/net/route`, or the
document's own `uplink`), then judges the uplink's **two halves** - the egress
shaper and, from `tc -o filter show dev U parent ffff:`, the redirect that feeds
the stage - and the stage itself. The two halves are composed by
`qos_mirror_verdict`: the answer is the mirror's `shaped`/`mirrored` when both
are right, and it carries the class rate the egress half read, so `have_kbit`
is a number and not "not read" (measured on dev.12, 2026-11-20). All of them
are repaired in the same pass: the 5 s gap is between passes, not between the
objects of one, or an uplink that converged would hold the stage back for a
tick.

A device the document names but the box does not have is **not ok only when it
carries a limit**: a WAN port the modem has not made yet with
`upload_kbit: 45000` reads `no-device`, because the limit an operator asked
for is not in force; the same missing device with rate 0 reads `absent`, since
there is nothing to enforce and an AP that has not come up must not paint a
queueing row red.

## 4. What it does not do (and why)

| not offered | reason |
|---|---|
| per-client limits | one class per queue: the kernel sets **no packet classifier** (`CONFIG_NET_CLS_FW`, `_U32`, `_FLOWER` all unset), so no filter can put a packet in a class. A kernel fragment plus marks written by `v5nft` is the path, not a rewrite here |
| drop-based ingress policing | `NET_ACT_POLICE` is still unset. The ingress qdisc is used for the **redirect** - shaping the packet and putting it back on its way - which is not the same tool as dropping at line rate, and the two fail differently |
| per-port rates *and* a shared limit at once | one document carries one shape. Aggregate gives up the per-port rate, per-device gives up the shared ceiling |
| DSCP / priority classes | no classifier, and no traffic marking anywhere in the model |

## 5. Operating it

```sh
# in a browser: http://192.168.9.1/#/qos - the same document, judged and
# applied by v5qos, with the kernel's read-back under the form

# or on the box (root, key-only SSH): write the operator's copy
cat > /data/v5/etc/qos.json <<'EOF'
{"schema":"v5.qos.v1","enabled":true,"mode":"aggregate","uplink":"auto",
 "stage":"ifb0","upload_kbit":45000,"download_kbit":100000,
 "wan_devices":["wwan0","eth1"]}
EOF
chmod 600 /data/v5/etc/qos.json

# what the kernel holds right now (reads the same document)
v5qos status
# what it would do (renders the commands, writes nothing)
v5qos check
# do it now instead of waiting for the tick
v5qos apply
```

The daemon re-reads the document on every tick, so no restart is needed; a
`SIGHUP`-free edit is the whole protocol.

## 6. The measurements this page rests on

Device `6.18.44-v5`, 2026-11-20, rung 2 (artifact on `/data`, no image):
16 MiB over the existing SSH channel from the box to the workstation - the
box's `eth0` egress, the direction the limit shapes.

| state | run 1 | run 2 | rate |
|---|---|---|---|
| kernel default (`mq` + 16 `fq_codel`) | 1.24 s | 1.19 s | ~110 Mbit/s |
| `download_kbit: 8000` | 17.68 s | 17.69 s | ~7.6 Mbit/s |
| document turned off again | 1.21 s | - | ~110 Mbit/s |

After the removal `eth0` is back to `qdisc mq 0: root` with its sixteen
`fq_codel` children, and `v5qos status` reads `state:"absent"`. Evidence:
(local workstation capture) (untracked).


### The aggregate shape, measured on the shipped image

`5.0.0-alpha.35.dev.10`, 2026-11-20, rung 3 (through the update chain). The
operator's document set `mode: "aggregate"`, `uplink: "auto"`, `stage: "ifb0"`,
20,000 kbit up and 100,000 kbit down:

| what | after one 15 s tick |
|---|---|
| `wwan0` (where `auto` resolved: the 5G bearer carries the default route) | `state:"shaped"`, `code:"mirrored"` |
| `eth1` (the other candidate) | `state:"absent"` |
| `ifb0` (the stage) | `state:"shaped"`, `want_kbit:100000` |
| `net.qos_ok` | `1` |

The kernel's own words: `wwan0` carries `qdisc htb 1: root`, `class htb 1:1 rate
20Mbit`, `fq_codel 10: parent 1:1`, `qdisc ingress ffff:` and `filter ...
matchall action ... mirred (Egress Redirect to device ifb0)`; `ifb0` carries
`qdisc htb 1: root` with `class htb 1:1 rate 100Mbit` and its fq_codel leaf;
`eth0` and `eth1` are still on the kernel's `mq` - **no LAN port carries a v5
qdisc at all**, which is the whole difference from per-device shaping.

Traffic really crosses the stage: ten pings to 223.5.5.5 with the shape installed
came back (8/10 - the venue's 5G loses ICMP) and `ifb0`'s htb counters moved
`1129 B / 7 pkt -> 9013 B / 47 pkt`. A redirect whose frames were not
re-injected would show bytes and no replies. Removing the document returns all
three objects to `absent` on the next tick, takes the ingress qdisc off
`wwan0` and puts `ifb0` back on its default `fq_codel`, with `net.qos_ok` still 1.

What this does **not** measure is a *rate* through the path: this venue has one
client behind one port and no HTTP client on the box (`busybox wget` answers
`bad port 'http'` on this image - recorded, not fixed in this round). The rate is
enforced by the same htb class the per-device table above exercised at 8 Mbit;
what is new here is *where* the queue sits, and that is what the read-backs and
the counters prove.

Then it shipped: `5.0.0-alpha.35.dev.6` carries v5qos, the document, the
`net.qos`/`service.v5qos` rows and the fixed `tc`, deployed through the update
chain on 2026-11-20 (audit ok at the down bar, 33 of 35 rows ok, the two
unknowns the venue's wire). On that boot the daemon reports `net.qos_ok=1` with
the shipped document off, and the image's own `/sbin/tc` added an htb root,
its class and an `fq_codel` leaf on the spare bridge, read the rate back as
`8Mbit`, and removed them. Evidence (local workstation capture).

## 7. Why tc had to be rebuilt first

The image's `tc` was static, and a static `tc` under musl resolves **no**
qdisc module - it could send a bare kind and nothing else, so
`qdisc add ... htb default 1` failed at the parser and `qdisc show` printed
`[Unknown qdisc, optlen=64]`. The build now relinks `tc` dynamic with
`-Wl,--export-dynamic` and fails the build when the staged binary has no
registry. Details and the exact commands:
[the investigation](../../investigations/tc-static-registry.md).
