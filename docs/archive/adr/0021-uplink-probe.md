# ADR-0021: the arbiter probes its first hop, and only its first hop
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0021-uplink-probe.md`; see [what `docs/archive/` means](../README.md).

> Status: **accepted 2026-11-17** by the Lead as the remaining half of matrix row 28.
> [ADR-0020](../../adr/0020-default-path-arbitration.md) decided who wins the default
> route; this decides how fast the box notices that the winner stopped
> forwarding, and it closes the one hole ADR-0020 left open on purpose - the
> policy file it read on load is now watched.

## Context

ADR-0020 made the default path a policy: `prefer=wire` hands `v5netd` the
bearer's metric - 1000 while the merged uplink plan carries an IPv4 address
and 0 when it does not - and its rule 5 called the plan the wire's liveness,
because a wire that stops authenticating withdraws its plan.

That covers the authenticator. It does not cover the wire. A port that is
carriered but no longer forwarding - the switch disabled it, the authenticator
accepted a session the upstream dropped, the cable is in a dead switch - keeps
carrier, keeps its address and keeps its default route, and the plan is still
there because the plugin's last login still says so. Traffic follows the wire
into a black hole until something else notices: the supervisor's next round
(default 300 s), or a human.

Row 28 accepts a switch inside 15 s (N03). So the arbiter needs an observation
of its own, and the observation has to answer exactly one question: *is the
next hop I chose still there?*

## Decision

**`v5netd` sends one ICMP echo per interval to the uplink's on-link gateway,
folds the answers through a hysteresis state machine, and treats a failing
first hop exactly as it treats a missing plan.**

1. **One process.** The probe lives in `v5netd`, not in a second daemon. The
   arbiter is its only consumer, the verdict has to be applied inside the tick
   that reads it, and a verdict published by one daemon for another to
   interpret needs a third watched file - the class of defect this ADR is also
   closing. ADR-0007's single-writer rule is untouched: the probe reads the
   kernel and writes nothing.
2. **The target is the first hop, and it is on-link.** The gateway comes from
   the default route the uplink plan installed, so the echo goes to an address
   inside the wire's own prefix and leaves by the wire's connected route
   whatever the default metric is. That is why the probe works while the wire
   is standby (`prefer=bearer`) and why it needs no policy routing, no fwmark
   and no second table. It is also why the *second* hop is not probed: beyond
   the first hop there is only a route while the wire already wins, and a
   probe that only runs when it is not needed is not a probe.
3. **Bound to the device.** The socket is bound with `SO_BINDTODEVICE` and the
   reply must come from the probed gateway and carry this process's ICMP
   identity, so an echo that left by the bearer - or an answer to the
   operator's own ping - cannot pass for the wire.
4. **Hysteresis, with the numbers in the model.** `interval_ms` 2000,
   `timeout_ms` 800, `fail_threshold` 3, `rise_threshold` 3
   (`configs/net/net.json`, `arbiter.probe`). A demotion lands at most 8.4 s
   after the first unanswered echo and a failback after about 6 s of answers;
   both are inside N03's 15 s once the reconcile and the apply ride the same
   tick, as they do. One lost echo is a slow hop, not an outage; one answer is
   not a recovery. The bounds are enforced by the parser (interval
   200..60000, timeout below the interval, thresholds 1..10) so a model cannot
   configure a decision that the acceptance cannot meet.
5. **A failing first hop is the plan's absence.** `apply_default_path()`
   computes liveness as *policy says wire* **and** *the plan carries an
   address* **and** *the first hop answers*. A DOWN verdict therefore sets the
   bearer's metric to 0 while the wire keeps its own route and its address:
   the kernel prefers the bearer, the wire stays addressed and probed, and the
   failback moves the metric back to 1000 without a re-login.
6. **Unknown is not down.** Until the first answer the verdict is `unknown`
   and the policy stands: a boot must not demote a path it has not measured.
   The three values are published, so a consumer can tell "not measured" from
   "measured and dead".
7. **Only the first hop is judged.** An echo that answers while the internet
   behind it does not is *upstream*, not the wire, and it does not demote:
   [the reliability contract](../../reference/reliability.md) R3.4 excludes
   upstream outages from the acceptance, and demoting would trade a working
   first hop for a slower path. The bearer has its own judges -
   `bearer.registration`, `bearer.path`, the re-dial in `v5modemd` - so the
   arbiter does not probe the bearer either.
8. **The policy file is watched now.** ADR-0020 read `/run/v5/wan.policy` only
   on load or reload and left watching it to the next round; this is that
   round. The mark that watches the two plan files watches the policy too, so
   an operator's `WAN_PREFER` lands on the next reconcile instead of waiting
   for the next boot. `S36wan` remains its only writer.

## What this does not decide

- **Damping beyond the counters.** A wire with heavy loss can still flap at
  the probe cadence (three consecutive losses at 2 s happen on a 30 % loss
  link). There is no penalty, no backoff and no score - the counters are
  published (`fail_streak`, `ok_streak`, `sent`, `answered`) so the next round
  can decide with numbers instead of a hunch.
- **The bearer's health as an arbiter input.** The arbiter demotes the wire on
  the wire's evidence only; a dead bearer behind a healthy wire is still the
  modem's to fix.
- **A third path.** One uplink and one bearer remain the model.
- **Probe traffic accounting.** 30 echoes a minute to the operator's own
  gateway is small, but it is not free, and nothing here measures it.
- **The decision's durable record.** `v5netd` logs its demote and promote lines
  to its own stderr, and `v5super` records only the unit's start line, so those
  lines never reach `/data/v5/logs/messages.log` - the drill of 2026-11-17 read
  the decisions off `ip route`, and the plane's surviving record is the
  `uplink.wire` row transition. Capturing a unit's stderr into the log service
  is a supervision change, not a probe change, and it is open.

## Consequences

- Row 28's remaining half closes: the acceptance is a measured 15 s, not a
  300 s window that depended on a supervisor round.
- `v5netd` now sends packets, not only netlink messages. The exception is
  bounded to one echo per interval to one address it already routes to, and
  it exits the process nowhere else.
- Two facts join the plane - `network.path` (which uplink won) and
  `network.wire_probe` (whether the wire's first hop answers) - and one health
  row judges the second (`uplink.wire`, L3/SEV3): the bearer carries the box
  while it is red, and the arbiter has already demoted by then.
- A wire behind a gateway that answers ICMP but forwards nothing is still not
  detected. That is the honest limit of a first-hop probe, and it is written
  here rather than discovered in a drill.
