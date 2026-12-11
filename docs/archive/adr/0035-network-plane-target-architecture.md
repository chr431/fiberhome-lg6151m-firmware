# ADR-0035: the network plane's target architecture - appliers, models, readers
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0035-network-plane-target-architecture.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-21** (Lead; remediates audit A18/A19 and sets the
rails the roadmap features ride on).

## Context

ADR-0007 declared `v5netd` "the only component allowed to call rtnetlink or
write kernel network state". Audit A19 measured what the tree actually holds
(three resident writers partitioned by object type, coupled by marker files
and re-run conventions), and ADR-0032 made the strongest form of that drift
permanent: an egress-mode switch re-runs `S36wan`, a band switch re-runs
`S35lan` - the control plane using rcS scripts as appliers. Audit A18 names
the other half: `v5netd` is a five-responsibility monolith whose crash window
takes convergence, dual-path arbitration, `network.path` and the status socket
with it.

Three roadmap features decide the question (Lead, 2026-11-21):

| feature | what it needs | what the current rails give it |
|---|---|---|
| per-egress/per-device traffic statistics | nft counter renders (kernel writes), conntrack/interface reads, a query API bigger than a fact | a 4th ungoverned caller of the nft encoder and another two-writer `/run` sidecar (the A25 pattern) |
| WiFi bridging / wireless uplink | *runtime* topology change: STA netdev lifecycle, bridge re-composition, LAN/WAN boundary as data | a boot-static model and "re-run S35lan with different env" |
| SMS send/receive | the modem's AT channel (already owned), a control domain, a notification shape | free on ADR-0030/0034; only the notification shape is undecided |

Two of three collide with the seams; the third rides existing machinery.

What is *not* wrong: `netmodel.c` is pure and host-tested, the plan merge is
transactional (a refused plan leaves the model untouched - audit A29 calls it
the tree's best discipline), and `S16netd` already applies the model once per
boot before anything needs the LAN. The skeleton ADR-0007 shipped even named
the right shape - `v5nft`, `v5dhcp`, `v5wan` as pure renderers. The
implementation drifted, not the idea.

## Decision

Five rules. Together they are ADR-0007 completed, not replaced - every rule
below generalises one ADR-0007 sentence ADR-0031 had already half-voiced.

1. **One applier per kernel subsystem.** rtnetlink+sysctl -> `v5netd`;
   nftables -> the `v5nft` binary (invoked by boot, by `v5fw`'s drift repair
   and by the GUI, which serialises through it); tc -> `v5qos`; nl80211 ->
   `v5wifid` (the WiFi plane's own tool, `S35lan`'s `iw` calls). Everything
   else - boot scripts, `v5dhcp`, `v5wan`, future statistics counter renders -
   is a **renderer**: it emits plans and documents and never writes kernel
   state. A host-side governance gate (part of `make check-fast`) keeps the
   allowlist true: a new `rc.d`/`usr/sbin` script that writes kernel network
   state outside the sanctioned appliers fails the gate, so the partition is
   a mechanism, not a memory.
2. **The kernel write is serialised across appliers by a lock.** Every writer
   section - `v5netd`'s reconcile apply, `S35lan`'s repair fallbacks, `S36wan`'s
   bring-up - holds `flock(2)` on `/run/v5/net.lock`. A re-run applier and the
   resident reaper can no longer interleave their writes; the marker-file
   couplings (`/run/v5/wan.pre`) stop being load-bearing for ordering.
3. **Topology and addressing are model data, applied by one binary in two
   identities.** The WAN port's address and default route - static from
   `wan.env` or learned by `udhcpc` - are rendered to a plan
   (`nm_merge_uplink_plan` format) that `v5netd` merges and *declares*, so the
   reaper and the acquirer agree by construction. `S36wan` becomes an
   acquirer: it validates, renders the plan and runs `v5netd apply` (the same
   one-shot identity `S16netd` uses); the udhcpc event handler re-renders the
   plan instead of writing the kernel. `S35lan`'s bridge/DHCP/NAT sections
   degrade to assert-and-render: its repair fallbacks stay as the boot's
   emergency second chance (a boot that loses its LAN before the management
   channel is up has no other way back), but nothing re-runs them after boot -
   a topology or band change re-runs the WiFi bring-up alone, not the whole
   script.
4. **Readers are planes with query APIs, not fact-bus payloads.** Statistics
   (per-egress counters, conntrack-derived per-device flows) is a *reader*
   daemon: it reads nft/conntrack/interface state and answers queries over its
   own socket; facts carry only scalars (the 192-byte value limit is a design
   constraint, and the A25 two-writer sidecar pattern is not multiplied). SMS
   storage lands the same way. The notification shape (poll vs push) is one
   decision shared by both, deferred to the round that needs it.
5. **`v5netd` stays one process and stops accreting.** No split this round: no
   incident history justifies one, the static-buffer culture argues against
   half-measures, and rules 1-4 move *new* work out. The audit's crash-radius
   concern is answered with evidence instead of surgery: a crash-window proof
   (SIGKILL mid-reconcile -> supervisor restart -> reconverged, routes held
   through the window) is part of this round's acceptance, and single-process
   is recorded as an accepted risk with that control.

## The landing order (each phase ships on its own dev image)

| phase | delivers | rides on it |
|---|---|---|
| 0 | ADR + write lock + governance gate + fact churn close-out (`updated_at` stamps only when an op ran) | everything |
| 1 | the WAN address plan (static + DHCP -> plan + one-shot); WiFi bring-up split out of `S35lan` | WiFi bridging's rails |
| 2 | statistics reader plane + query API + GUI page | feature 1 |
| 3 | SMS (modem extension + control domain + notification shape) | feature 3 |
| later | WiFi bridging as a model-document round | feature 2 |

Boot-order invariants are preserved throughout: `S16netd`'s one-shot still
runs before anything needs the LAN, rcS still completes before the supervisor
respawns, and every phase is verified by the update chain with the boot
audit as the bar.

## Alternatives

- **A big-bang rewrite** (new daemon set, scripts deleted in one image):
  rejected - the working system has no incident history against it, the boot
  path is the tree's highest-stakes surface, and netmodel/nl/reconcile are
  good code worth keeping.
- **Split `v5netd` into converger/arbiter/status processes now**: rejected -
  rule 5. Revisited only if a phase 2+ feature would otherwise live inside
  `v5netd`.
- **Leave it and build the features on the current rails**: rejected - WiFi
  bridging as "re-run S35lan with different env" and statistics as a fourth
  nft caller are precisely the rework this round exists to avoid.

## Consequences

- The substitution protocol does not apply (vendor-only discipline); the
  phased landing instead relies on one dev image per phase, the update chain
  as the rollback path, and the crash-window proof.
- `S36wan` stops writing the kernel; its `ip addr flush`, `ip link set mtu`
  and the udhcpc handler's writes move into the plan. `S35lan` keeps writes
  only inside its gated repair fallback, under the lock.
- The governance gate is the tree's first CI enforcement of an architecture
  rule; its allowlist is this ADR's, and changing it is an ADR-level decision.
- ADR-0007 remains the historical statement of rule 1's rtnetlink half;
  ADR-0032's re-run design narrows to "the acquirer re-runs, the applier
  applies".
