# Substitution protocol: how a vendor component becomes a V5 component
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/substitution-protocol.md`; see [what `docs/archive/` means](../README.md).

> This page owns **how a substitution is proved and in what order it may be
> introduced**. It does not own the inventory (that is
> [vendor-components.md](../../reference/vendor-components.md)), the individual behaviour
> contracts (those are the investigation docs) or the rules for touching the
> device (that is [AGENTS.md](../../../AGENTS.md) section 6). It exists because
> round 26 of the CCCI takeover measured, twice, what happens without it: two
> unknown components in one boot answer neither question
> ([record](../../investigations/ccci-rpcd-fsd.md#drdi-window)).

## 1. The invariant

> **The baseline is a set of components that have each been proved on their
> own. A new component may only be introduced on top of the baseline, one at a
> time. The all-vendor set is the *initial* baseline, not the permanent one.
> Passing a proof promotes the component into the baseline, and the new
> baseline is regressed as a whole before anything else is introduced.**

The literal reading - "test every replacement with everything else vendor,
always" - cannot terminate, because adding the second replacement stops the
rest from being vendor. What must stay true is the part that matters: **no
unknown is ever stacked on another unknown.** Vendor is the starting value of
that property, not the property itself.

## 2. What "proved" means

Three parts, all required. A component with part 1 and 2 is *understood*; only
with part 3 is it *proved*.

1. **The contract is closed statically.** Every externally visible behaviour the
   component has - message shapes, byte order, op coverage, file and port
   side effects, ordering constraints against the rest of the system - is
   written down and reproduced byte for byte where bytes are observable.
2. **The reference trace is reproduced.** The vendor's own recorded behaviour
   (a captured log, a kernel trace, a decoded window) is replayed against the
   replacement and every record matches, or the mismatch is explained. "It
   answered" is not a match; "same bytes, same order, same count" is. For a
   daemon that means a replay, not a reading: [fsd_replay](../../../tools/devkit/fsd_replay.py)
   turns a captured port trace into a sanitised fixture, runs the replacement
   against it and compares every answer's op, frame count, element lengths and
   codes. Both ports are covered: `--port fs` reads the file service's answers to
   their first word, and `--port rpc` the responder's whole elements, because
   that port says only status, sequence and version
   ([E34](../../investigations/ccci-rpcd-fsd.md)). The explanations live in a file beside the fixture, not in prose, and a
   recorded explanation that stops being needed is reported as stale. The
   capture is an instrument and it can lie: the dev7 trace logged every record
   twice and replayed as twelve disagreements that were pure artefact, so the
   tool drops an exact second pass and says so in the fixture header
   ([round thirty-five](../../investigations/ccci-rpcd-fsd.md)).
3. **It holds in situ, and keeps holding.** The boot reaches its acceptance
   signal **and** the signal survives a duration: a defined number of boots or
   minutes of traffic, whichever the contract says. A modem tolerates a wrong
   answer for a while before it asserts, so one green boot proves a boot, not
   the component. For a daemon cell the duration is **20 samples 60 s apart**
   (the T2 record's shape), and the record is a file, not a sentence:
   [cell_hold](../../../tools/devkit/cell_hold.py) takes the samples and writes one
   row each - the daemons alive (matched by `/proc/PID/exe`, never by name),
   `md1:N`, and every failure marker that appeared - then a verdict line. A hold
   that is not in that file did not happen. The image carries no python, so a
   device hold is gathered from the host: `--ssh root@192.168.9.1` runs one
   command per sample and a device that stops answering is recorded as a failed
   sample rather than as a broken tool.

Record the verdict per part. `proved` is the only status that promotes.

## 3. The matrix

One row per cell; one boot per cell; each cell differs from the control by the
columns it swaps.

| Cell | bootstrap | RPC daemon | file service | purpose |
|---|---|---|---|---|
| C0 | vendor | vendor | vendor | the control, pinned by hash |
| T1 | **v5** | vendor | vendor | the bootstrap alone |
| T2 | vendor | **v5** | vendor | the RPC daemon alone |
| T3 | vendor | vendor | **v5** | the file service alone |
| T4 | vendor | **v5** | **v5** | the pair, as one functional unit |

Rules for the matrix:

- A component that the vendor ships and drives as **one unit** gets one cell as
  a unit (T4: `ccci_fsd` and `ccci_rpcd_com` share `/dev/ccci_md1_sta` and
  compete for port-open timing, so their interaction is part of the contract,
  not an accident).
- **Order follows the dependency graph, not convenience.** The bootstrap gates
  whether the modem boots at all; the daemons only exist once HS1 arrives.
  Proving the daemons on top of an unproved bootstrap is how round 26 spent a
  day (T1's failure and T2/T3's failure were indistinguishable until C0 and T1
  were run against each other).
- A cell that fails localises the fault to the columns it swapped. A cell that
  fails only when two columns are swapped is an **interaction**, and gets its
  own investigation section, not a retry.
- **A cell that can kill the kernel runs from a boot that already reached the
  acceptance probe, and is promoted into the boot chain only after it has held
  there.** Swapped into the boot chain, a hard hang is invisible: no boot log
  reaches the observer, the network never appears, and the failure shows up as a
  reset loop that spends LK's `TRY_A` and then the slot itself
  ([board-facts](../../reference/board-facts.md) section 1.2). Measured on 2026-11-14: T3 in
  `S30modem` cost four watchdog resets, the boot log, and slot A - and left the
  one question it was meant to answer ("did our file service answer the modem")
  unread ([round thirty](../../investigations/ccci-rpcd-fsd.md)). A live swap costs
  one reset, because the next boot is the measured baseline and `S98v5boot`
  clears the counter. The mechanics - staging, the two knobs, the kill order,
  the gate before any hold - are
  [the cell runbook](../runbooks/substitution-cell.md).

## 4. What makes cells comparable

A cell is an experiment, so the conditions are part of the record:

- **The control is pinned by hash.** "All vendor" is not a condition unless the
  exact bytes are named: four binaries and three libraries, hashed, and checked
  against the device before the first cell runs
  ([the table](../../investigations/vendor-replacement-equivalence.md#the-control-set-pinned)).
  A size is not an identity - an earlier note in this repository compared a size
  from one listing with a hash from another and concluded two builds existed
  where there was one.
- **Instrumentation is identical across the matrix, or it is a column of its
  own.** An `LD_PRELOAD` shim changes timing - one `printf` per call - so
  "shimmed" and "unshimmed" are different cells and must be labelled.
- **The rest of the state is held fixed and named**: image identity, NVRAM view,
  `/data/v5/etc/modem.env`, the boot chain's script hash. A cell that changed
  two of these measured neither.
- **Every cell captures the same four things**: the console (`COM6`), the
  daemon logs, the kernel's `md1` state over time, and the acceptance probe.

## 5. Promotion, and the regression that follows it

When a component passes all three parts, it is promoted: the baseline now
contains it, and **the whole baseline is regressed** with the same acceptance
signal before the next component is introduced. Promotion without a regression
boot is how a green single-swap result turns into a red composite one.

A regression failure is an interaction. Bisect the baseline, do not weaken the
signal and do not revert the promotion on the strength of one boot.

**A promotion is per role, not per pair.** This protocol proves one component at
a time, and on 2026-11-15 the two CCCI daemons ended one night in different
states: the RPC responder had all three parts and was promoted; the file service
had two and was not, because its boot diverges inside the modem rather than on
the wire. The boot script therefore defaults each role on its own, and the
promotion record **names the binary each role ran** - a staged `/data` binary and
the one in the image are different claims, and the second may be older than the
commit that was proved. Worked example:
[the promotion runbook](../runbooks/substitution-promotion.md); the verdicts:
[the equivalence record](../../investigations/vendor-replacement-equivalence.md).

## 6. What this protocol cannot see

Single-variable testing cannot detect interactions by construction. That is why
section 5 exists: interactions are found by the regression, localised by
bisection, and then recorded as contract text - an interaction that is understood
belongs in the component's contract, because the next replacement will meet it
again.

## 7. The cost model

On this bench a cell costs about one boot (70 s to a reachable system, plus the
probe). That is cheap enough to run the matrix honestly and too expensive to
run it twice for the same question, which is the argument for recording the
conditions in section 4 rather than re-deriving them.

## 8. Case study: round 26 (2026-11-13)

| Cell that was actually run | bootstrap | daemons | md1 |
|---|---|---|---|
| "v5 pair" | v5 | v5 | 5 |
| "vendor daemons" | v5 | vendor | 5 |
| "vendor bootstrap" | vendor | vendor | **4** (twice) |
| "vendor bootstrap + v5 pair" | vendor | v5 | 5 |

Read as a matrix, the first three cells already contain the answer: the
bootstrap alone fails, and the pair alone fails. Read as "one experiment at a
time, change what seems plausible", they cost a day and produced a conclusion
that pointed at the wrong component. The two-blocker result only became visible
when a control cell (C0 with the vendor bootstrap) was measured against a
single-swap cell (T1).
