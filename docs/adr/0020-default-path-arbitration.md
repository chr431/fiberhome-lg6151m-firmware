# ADR-0020: one default path at a time, and the policy that chooses it

> Status: **accepted 2026-11-17** by the Lead as the mechanism row 28 needs. The
> automatic choice - probing both paths and switching on a verdict - stays open
> and is that row's remaining half.
>
> **Partly superseded the same day by [ADR-0021](../archive/adr/0021-uplink-probe.md):** the
> probe is the wire's, not both paths', and rule 1's "read on load, not
> watched" is no longer true - the policy is watched like a plan file. The rest
> of this decision stands.

> V6 applicability: V5 userspace only - historical for V6; the arbiter lives in `v5netd`, and V6's network plane is netifd.

## Context

Two WANs, one default route. The 5G bearer's default is installed by the modem
bring-up ([v5modem-up.sh](../../openwrt/feed/lg6151m-modem/files/lg6151m-modem-up): `ip route replace
default via <gw> dev wwan0 onlink`) at metric 0. The uplink port's is installed
from the plugin's plan at the plan's metric, 1..1000
([ADR-0019](../archive/adr/0019-uplink-plugin-boundary.md)). So the bearer always wins: a
perfect uplink login is a standby route. Measured 2026-11-17 - the live login
installed `default via <gw> dev eth1 metric 100` while the bearer held metric 0,
and traffic took the bearer.

Row 28 wants the wire usable as the primary path, with the bearer back when it
is not. Three constraints decide the shape:

1. **ADR-0007**: `v5netd` is the only netlink writer. A policy that runs `ip
   route` itself is not a policy, it is a second writer - and the address
   ownership reaping already fights second writers.
2. **The bearer's route is not ours to invent.** Its gateway arrives with the
   modem's data call and changes on every re-dial, so the model cannot declare
   that route; whatever is declared has to be built from what the kernel holds.
3. **No probing yet, and none of it may cost the WAN.** A decision that demotes
   the bearer has to be able to come back without a human, and a wrong decision
   must not leave the box with no default route at all.

## Decision

**The default path is a policy file that `v5netd` reads; the only number it
moves is the bearer's metric, and the uplink's own metric stays the plan's.**

1. **One writer.** `S36wan` writes `/run/v5/wan.policy` (`prefer=bearer|wire`,
   `bearer=<netdev>`) from `WAN_PREFER` in the operator's `wan.env`. It is a
   policy, not a measurement: no other component writes that file. It is read
   when the model loads or reloads, **not watched**: a live edit takes effect
   on the next reload - a plan-file write, the status socket's `RELOAD`, or
   the next boot, which is the intended use because `S36wan` writes the file
   before `v5netd` starts. Measured on the alpha.27 release image: editing
   only the file left every route untouched until a plan write forced the
   reload. Watching the policy as a third plan-file is next round's work
   (**done in ADR-0021**: the same mark watches it, so an edit lands on the
   next reconcile).
2. **`prefer=bearer` is the default and the shipping state.** With it `v5netd`
   declares nothing for the bearer - the modem's route stands untouched, exactly
   as before this ADR. A missing file reads the same way.
3. **`prefer=wire` hands the bearer's default route to `v5netd`**, which then
   declares only its metric (`bearer_metric`): **1000** while the merged uplink
   plan carries an IPv4 address (the wire is live), **0** when it does not (the
   bearer is the only path). Any other default route on that device is reaped,
   so a demotion *replaces* the incumbent instead of joining it: two defaults
   with different metrics are a race the kernel settles by metric, not by intent.
4. **The gateway comes from the dump, never from the model.** `nm_plan_build()`
   copies the incumbent route's gateway, device and table into the operation it
   plans, so the only thing this decision changes is the metric.
5. **Liveness is the plan, not a probe.** A wire that stops authenticating
   withdraws its plan, `v5netd` reloads on the plan-file change, and the
   bearer's metric returns to 0 in the same reconcile. A wire that is plugged in
   but no longer authenticated *is* the plan's failure, so this needs no probe.
6. **Nothing here touches the uplink's metric.** ADR-0019's plan keeps deciding
   what the wire's route carries; the arbiter only decides whether it wins.

## What this does not decide

- **Automatic preference.** The operator says `prefer=wire`; nothing measures
  which path is better. ICMP probing, hysteresis and flap protection are row
  28's remaining half and need their own decision (what to probe, how many
  failures, how often) before code.
- **A carriered but dead wire.** Carrier up, authenticator gone, plan withdrawn:
  covered by rule 5. Carrier up, authenticator *accepting* but forwarding
  broken: not covered - traffic follows the wire until the next supervisor round
  fails. That window is the supervisor interval (default 300 s), and it is the
  number row 28's probe work has to shrink.
- **A third path.** The model has one uplink and one bearer; a USB modem or a
  second wire is not expressible, and this ADR does not invent a priority list.

## Consequences

- Row 28 becomes `partial` with a mechanism and a measured drill instead of
  "plan only".
- An operator makes the wire primary with one key in `wan.env`
  (`WAN_PREFER=wire`) and reverts with the same key: no firmware change, no
  plugin change.
- The remaining failure mode is quantified rather than hidden: with
  `prefer=wire` a dead-but-carriered wire costs up to one supervisor interval.
  The mitigation is the interval; the answer is the probe this ADR leaves open.
- `v5netd` now owns one route it did not install. The ownership is bounded to
  one device, the main table and the default destination, and it exists only
  while the policy asks for it - a narrower exception than a general "reap
  routes on any device" rule would be.
