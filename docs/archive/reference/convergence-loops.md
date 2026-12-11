# The convergence loops: one contract, four budgets
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/convergence-loops.md`; see [what `docs/archive/` means](../README.md).

[ADR-0038](../adr/0038-convergence-plane-contract.md) decided that the loops
stay separate but declare the same four things. This page is the table those
declarations live in: **cadence**, **minimum gap between repairs**, **hourly
ceiling**, and **what the loop publishes when it cannot judge**. A new loop
adds a row before it copies a constant.

| loop | converges | cadence | min gap | hourly cap | latency bound | when it cannot judge |
|---|---|---|---|---|---|---|
| `v5netd` reconcile | the declared model (links, addresses, routes, rules, sysctls) against the kernel | 15 s (`reconcile_interval_ms`, 1-3600 s in `net.json`) | none - the pass *is* the repair | none (each pass is bounded by the plan, 1024 ops ceiling) | one cadence, 15 s | a refused plan keeps the previous model (`refuse-keeps-old`); residual and last error are published |
| `v5qos` | the `tc` shape of each declared device against `v5.qos.v1` | 15 s | 5 s | 60 | one cadence, 15 s | an unparsable document publishes nothing; the row and `/run/v5/qos.json` keep their age and read unknown |
| `v5fw` | the `nft` ruleset against `v5.nft.v1` | 10 s | 120 s | 3 | cadence + gap, 130 s worst case | a rule set that will not render is not published; the last code stays with its age |
| `v5webd` control jobs | one operator document per domain, stage→check→install→apply→verify, rollback on failure | per request | per-domain single flight (`409 busy`) | none (operator-driven) | domain deadline 15-45 s, doubled plus 15 s (ADR-0034) | the previous document is re-applied and the failure is answered with the applier's own words |
| `v5health` (observer) | judgments, not repairs: every registry row against its observation | 250 ms tick, 2 s dwell, 60 s coalesce | - | 12 ledger rows per source per minute | one dwell + one cadence | a row with no observation reads unknown; the ledger names the condition |

Two appliers are **not** loops and have no row: `S35lan`/`S36wan` run at boot
and when a control domain re-runs them ([ADR-0035](../adr/0035-network-plane-target-architecture.md)
rules 1-3). Their convergence is proved by the domain's verify step, not by a
timer.

## Why the budgets differ

- **`v5netd` has no gap or cap** because its repair is its whole purpose: the
  kernel drifted from the model, the pass rewrites exactly the delta, and the
  delta is bounded by the plan (audit A26 made that bound real instead of 160).
  A cap here would mean a network that stays wrong on purpose.
- **`v5qos` and `v5fw` have gaps and caps** because their failure mode is a
  loop that keeps rewriting the same object when the kernel or a helper
  disagrees. The ceiling turns "flapping" into "reported, then left alone".
  The numbers are measured, not chosen for symmetry: 60/hour for a queue that
  may be re-shaped after a mode change, 3/hour for a firewall whose rules
  should never need repair at all.

## What this page does not own

The `v5health` registry's dwell, coalesce and rate values are
[health-plane.md](health-plane.md)'s; the GUI domain deadlines are
[control-plane.md](../../reference/control-plane.md)'s and ADR-0034's. This page names the
loop and points at its owner rather than restating the number.
