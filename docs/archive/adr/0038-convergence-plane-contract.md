# ADR-0038: the convergence plane has one contract, and its duplication is scheduled
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0038-convergence-plane-contract.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-21** (Lead; remediates audit A12, A20, A21, A27,
A28, with A16/A14 recorded in their owning documents).

## Context

The audit found the same shape written several times and called it debt:
four copies of the daemon client/accept/line-splitting scaffold (A12); three
drift-repair loops with three different budget vocabularies (A20); one shared
control engine with rollback plus about eight handwritten variants, of which
only the engine rolls back (A21); a polling-only contract with no inotify
(A27); and a static-buffer culture in `v5webd` that would be a hazard the day
someone added a thread (A28).

The tempting reading is "unify all of it". That reading is wrong for three
measured reasons:

1. **The loops differ in physics, not in taste.** `v5netd` reconciles a model
   against the kernel every 15 s and its repair *is* the reconcile;
   `v5qos` repairs behind a 5 s gap and a 60/hour cap because a bad shaping
   document can flap a queue; `v5fw` repairs at most 3 times an hour with a
   120 s gap because its failure mode is a firewall rule repeatedly rewritten.
   A shared implementation would need three policy knobs and would still
   diverge the first time one loop grows a rule the others do not need.
2. **Rollback is meaningful only where a document is installed.** `v5webd`'s
   engine stages a document, checks it, installs it, applies it, verifies it
   and puts the previous one back on failure (ADR-0030, ADR-0034). The other
   "variants" are appliers that converge toward a declared model and read the
   result back; they have no previous document to restore. Adding a rollback
   to them would invent a second source of truth.
3. **inotify would not replace read-back.** Every loop must *judge* the state
   it owns - a route that exists but is wrong, a qdisc that exists with the
   wrong rate - and a change notification cannot tell it that. Polling plus a
   read-back is the contract; inotify would only remove the idle wakeups, at
   the cost of a second path that must also be judged.

## Decision

1. **One written contract for repair loops** (A20). Every converging loop
   declares four things in
   [convergence-loops.md](../reference/convergence-loops.md), which owns the
   table: its cadence, the minimum gap between repairs, the hourly ceiling,
   and what it publishes when it cannot judge. A new loop starts by adding its
   row, not by copying an existing loop's constants.
2. **Rollback belongs to document installation** (A21). The engine with
   stage→check→install→apply→verify→rollback is the reference and stays the
   only one. A domain whose checker is `NULL` (wifi, uplink) says so in
   `k_domains[]` and relies on the applier's own parser as the validator; it
   does not get a decorative checker.
3. **Polling is the contract, and its latency is a published number** (A27).
   Each loop's maximum application latency (its cadence, plus any gap) is in
   the same table. A future requirement that needs sub-second application is a
   new ADR, not a quiet inotify patch.
4. **The shared line scaffold is extracted on a trigger, not now** (A12). The
   four copies (`v5super`, `v5state`, `v5logd`, `v5netd`) are stable and
   host-tested, and `v5netd` has already diverged deliberately (per-client
   deadline). The trigger is the next change that must touch line handling in
   more than one daemon: that change writes `common/v5line.c` once, with the
   tests, and migrates the callers in the same PR. Until then a fix to one
   copy lands in every copy in that PR - no drive-by divergence.
5. **Static buffers are allowed; threads are not** (A28). ADR-0034's fork gave
   every control job a private copy of `v5webd`'s statics, so the remaining
   risk is a future threading proposal. That proposal starts by removing them;
   until then the ban on threads is the control.

## Consequences

**What this buys.** The debt becomes a schedule with triggers instead of a
backlog of "should refactor". The three budgets stay tuned to their own
failure modes, and the table makes an accidental fourth vocabulary visible.
The GUI engine keeps its stronger guarantee where it is meaningful.

**What it deliberately does not buy.** No deduplicated scaffold today, so the
three copies can still drift until the trigger fires - the same-PR rule is the
guard, not a compiler. No sub-second application latency. No second rollback
implementation.

**When to revisit.** A second maintainer touching a second daemon's line
handling (A12 trigger), a product requirement below the published latency,
or a daemon that needs a real threading model (A28).

## A16: `/data` is one medium, and that is written into the update chain

The rollback pair, the pending job and the anti-rollback floor all live under
`/data` - the same eMMC the update is written to. A `/data` failure therefore
removes the clean rollback and the update state together, leaving LK's
vendor-slot fallback and the workstation drill. ADR-0025 now records this
coupling as an accepted risk with that recovery path, because moving the pair
elsewhere would need a second writable medium this board does not have.

## A14: the management boundary is one software wall plus physical access

Wildcard binds on 22/80/443 are a documented decision: the nft input chain is
what refuses, not the bind address. That makes the LAN/WAN boundary one
software wall whose repair loop has a 10 s cadence and a 120 s/3-per-hour
gap; a drift window is a real exposure, accepted because the alternative
(per-interface binds plus a second filter) is two mechanisms to keep in step.
Physical presence is full ownership by design (the serial console is a root
shell). Both statements now live in [port-surface.md](../../reference/port-surface.md)
section 8 with the same reasoning, so the boundary is one fact in one place.
