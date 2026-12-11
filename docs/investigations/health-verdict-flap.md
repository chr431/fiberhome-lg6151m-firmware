# One fact, one verdict: the 2026-11-18 flap and the false red

> Two reports and one night of evidence, one root-cause class: **a verdict that
> is not a function of what was observed.** The health plane reddened for a
> real fault and then went quiet about it - stuck in `unknown`, writing no
> row - and the front panel reddened on a box that was passing traffic. The
> contract is
> [health-plane.md](../archive/reference/health-plane.md)'s; this page records what
> was wrong, what was changed, and what is still open.

## 1. The flap (health plane)

The row 31 soak of 2026-11-17 ran on `alpha.28` and its wired uplink lost
802.1X at 16:11Z (the venue cuts the wire at night - expected, and the
campaign notes (pre-beta archive) already say so). Two
`L3` uplink rows went `down` and stayed there for half an hour. What the plane
did next is the defect. `samples.tsv` (5-minute cadence) and `alerts.log`
((local workstation capture)):

| when | `health.overall` | down | unknown |
|---|---|---|---|
| 16:11:08 - 16:36:26 | `down` (six samples) | 2 | 0 |
| 16:41:29 - 17:16:53 | `down`/`unknown` on alternate samples - eight changes in 35 min | 2/0 | 0/2 |
| 17:27:00 | `unknown` (the last sample before the reboot) | 0 | 2 |
| 17:32:03 | `unknown` after `REBOOT 2b042847 -> 3fdb90dd at up=234.08s` | 0 | 3 |
| 17:37:07 - 20:29:04 | `unknown` on **every** sample (three sampled hours) | 0 | 2 |

Two things in that table are the report, and they are different faults.

- **The alternation** (`down` <-> `unknown`, ten samples). Neither row can
  publish a fact it cannot measure: `network.wire_probe` exists only while
  the wire has an address to probe from, and `uplink.state` only on a round,
  and a fact that is absent reads `unknown` **by design** - "nothing to
  measure" is not an outage. So the surviving data is equally consistent with
  a wire that kept losing and regaining its address (honest `unknown`, not a
  judge defect) and with a producer whose fact expires between rounds. The
  samples carry counts, not per-row values, so this report does not claim
  either; what it does claim is that the two words are close enough on a
  display to be read as one fault, which is why the plane's facts now say
  which one they mean.
- **The latch** (from 17:32, for ever). At 17:32:03 the monitor saw a reboot:
  boot id `2b042847` became `3fdb90dd` at `up=234 s`, so the box came up
  around 17:28 - *while both producers were still failing*. The freshly
  started plane had never seen either row hold a real value, the assembly
  mask was unbounded, so `down` was masked to `unknown` for ever. That is
  the defect, it is measured rather than inferred, and it also explains the
  ledger: a latched value has no transition, so a plane that is stuck
  `unknown` writes nothing for the whole night.

## 2. The judge's three defects

Each of the following was wrong on its own terms; the first is the latch
above, the other two would have produced a red row from a producer that had
said "I have no claim". They were fixed together because they share the
property that made the original diagnosis hard: a value the plane *displayed*
could diverge from what it *observed*.
### 2.1 The assembly mask was a latch

`v5_health_mask_never_ok()` said: a check that has never held a real value
(ok or degraded) cannot be `down`. That is right for a plane that is
*assembling* - a sibling not yet spawned, a producer's marker not yet landed.
It was applied with no time bound, so a plane that restarted while a producer
was **already** failing read `unknown` for ever: the fact said `failed`, the
detail said `failed`, the value said `unknown`, and nothing was ever
recorded. Rule 10's intent ("the plane assembling is not an incident") does
not extend to "and a fault that was already there when I started is not one
either".

Now `v5_health_mask_assembly(v, ever_real, in_assembly_window)` bounds the
window to the row's own dwell, counted from the plane's start
(`src/v5health/v5health.c`). Past the window the honest value commits and the
ledger gets its row. A `--once` query never masks: it has no assembly to hide
behind.

### 2.2 `eq:` compared strings, so "no claim" read as "failed"

Two rows promise, in their own registry comments, that a missing measurement
is `unknown` and never `down`:

| row | fact | producer's word when there is nothing to measure |
|---|---|---|
| `uplink.wire` | `network.wire_probe` | `unknown` (no address on the wire to probe from) |
| `uplink.login` | `uplink.state` | `absent` (no operator login configured) / `unknown` |

`v5_health_judge_eq()` compared the strings, so `up` vs `unknown` was `down` -
a red row for a producer that had said "I have no claim". `v5uplink` also
published `absent` for the no-configuration case, which reads as failure in
any spelling; a configured-but-unresolvable plugin now publishes `failed`
instead, so "absent" only ever means "there is nothing to run".

The judge now treats `ok`, `degraded`, `down` and `unknown` as **reserved
words**: a producer that speaks the plane's vocabulary is taken at its word.
No registry row may expect one of them literally (`healthcheck.py`'s closed
set keeps `eq:` to numbers, `true`/`false`, `up`, `home` and `ok`), so nothing
is shadowed.

### 2.3 The regression

`tests/unit/p2_scenarios.py`'s `scenario_health_verdict` runs the real
`v5state` and `v5health` in a venue of its own and asserts all four
behaviours: a failing fact commits `down` **and is recorded**; a producer's
`unknown` never reads `down`; a restart during a failing fact commits `down`
again after the window (this is the one that fails on the old code); a fact
that disappears reads `unknown`. `test_health_one_fact_one_verdict` in
`tests/unit/test_p2_services.py` is the gate.

## 3. The false red (front panel)

Reported the same day: "the 5G indicator still goes red while the network is
normal". A 3.5-minute read-only watch of `led.signal` beside the facts that
drive it saw **green throughout** ((local workstation capture):
`rssi` 19/20, `reg=home`, `data_if_up=1`, `act=11`), so the symptom did not
reproduce in that window. Reading the criterion instead found two ways to red
a healthy box, and the panel's own observability was the third defect.

1. **Registration could overrule a live bearer.** Red was
   `modem.reg=none` *or* "registered with no bearer address". COPS answers
   `+COPS: 0,2` - "no operator" - for seconds while a cell is re-selected, and
   the box keeps passing traffic on a bearer that is up the whole time. Red is
   now the **data plane's word only**: `modem.data_if_up=0`. A `reg=none`
   read beside a live bearer is a contradiction and paints **amber**
   (`reg_conflict`); with no bearer claim at all, `reg=none` is the only
   evidence there is and still reds.
2. **`data_if_up` depended on a /run map being fresh.** `v5modemd` learned the
   bearer's netdev from `/run/v5/wan.map` (the dial renames `ccmni1` ->
   `wwan0`); a map that is missing or names a replaced device left the
   `ccmni*`-named address scan reading a name nobody holds, i.e. "no data
   plane" on a live bearer - the same class as the 2026-11-17 defect that kept
   `v5timed`'s route gate shut. The map is still the identity; a fallback now
   accepts **exactly one** `wwan*` netdev holding an address, and refuses when
   two are ambiguous rather than guessing.
3. **The panel could not be audited.** The colour was on the bus
   (`led.signal`) with no reason behind it and no transition in any log, so
   the report could not be attributed after the fact. `v5led` now publishes
   `led.why` (`none|no_fact|no_bearer|not_registered|reg_conflict|no_rssi|
   quality|hysteresis`) and writes one `info` line per colour change naming
   every input that decided it.

## 4. Still open

- **The eight transitions nobody recorded.** From 17:32 onwards the silence is
  explained - a latched `unknown` has no transition to write. But the
  `down`/`unknown` alternation of 16:41 - 17:27 should have written a row per
  direction: the values committed (they are in `health.json`), the dwell was
  satisfied, and `commit()` records every non-silent change. The surviving
  ledger holds none of them, and holds nothing for the 16:11 transition
  either. Retention, the per-row rate limit and `ledger_append`'s
  open-by-path were each read and each look sound; the cause is not
  established from the data that survived, so it is an open defect with a
  named first probe (a host scenario that rotates the ledger under a running
  plane, and one that fills the storage class to its cap).
- **The panel's red itself.** The criterion is now defensible and the panel
  explains itself; whether the operator's occurrence was the COPS
  contradiction, the stale map, or a third path is still unknown. The next
  occurrence leaves a `signal ... reason=...` line in the log at
  `/data/v5/logs/` and a `led.why` fact beside `led.signal`.
- **The rows' own thresholds** are untouched: `uplink.login` is still
  cadence 60 s / dwell 120 s / staleness 0, and `uplink.wire` 15 s / 30 s.
  The window change is in the mask, not in the registry.
