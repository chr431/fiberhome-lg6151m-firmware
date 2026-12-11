# ADR-0033: the snapshot is generation-gated; freshness is the plane answering
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0033-generation-gated-snapshot.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-21** (Lead, remediation round for audit A10'/R1).

## Context

The third audit round measured the near-idle box burning ~21% of one core,
v5health alone ~15% (the 2026-11-21 workflow-and-architecture audit, A10';
the report lives in `_local/` per the evidence rule, section "整改进度"). Two
loops fed it, and they fed each other:

- `v5health` re-read and re-parsed the whole `state.json` (128 KB malloc,
  full JSON parse) **four times a second**: `SNAPSHOT_MAX_AGE_MS` was 100 and
  the tick 250 ms, so the age gate was always stale. It also walked all of
  `/proc` four times a second to serve process rows whose registry cadence is
  5-60 s.
- The bus never went quiet, so the parse never had a chance to be skipped even
  in principle: every `SET` bumped `generation` - including a `SET` that wrote
  the value already there - and v5health itself pushes ~42 `health.*` facts
  every second, one of which (`health.state_age_ms`) changed by construction
  every push. v5state's publish loop is dirty-gated, so the churn was
  producer-made, not architectural.
- `health.json`'s embedded `age_ms` changed every build, so the write-if-changed
  compare never matched and the file was rewritten literally every tick.

What already existed: a persisted, restart-continued `generation` in every
published file, and `DUMP` - a one-line reply carrying it.

## Decision

1. **`generation` counts content changes, not protocol traffic.** A `SET` that
   writes the value already stored leaves it; a `SET` that changes a fact, or a
   `DEL` of a present fact, bumps it (owner: `src/v5state/v5state_core.c`).
2. **v5health asks `DUMP` once per tick** (~4/s, 300 ms bound). The reply is
   two answers in one line: *the plane is alive*, and *the content generation*.
   The snapshot is re-read and re-parsed only when the live generation differs
   from the generation of the parsed cache; the cache then adopts the
   generation embedded in the file, so a publish still in debounce converges on
   the next tick.
3. **Freshness is redefined: the plane answering, not the file's birth time.**
   Snapshot age - what a row's `staleness_ms` bounds, what
   `health.state_age_ms` publishes - is the time since the last successful
   `DUMP` answer (displayed capped at one hour). An unchanged state is not a
   stale state. The `bus.snapshot` row (`age:/run/v5/state.json lt:15000`) is
   untouched: v5state's 5 s heartbeat still rewrites the file, so the file-age
   row keeps its meaning.
4. **The roster walks `/proc` only for due rows**: when at least one
   `proc:`/`argv0:` row is judged this cycle and the previous walk is at least
   250 ms old (was: unconditionally, because the old 100 ms cap sat under the
   250 ms tick). The 250 ms cache age stays inside every row's `max_detect_ms`
   budget - registry cadences are 5-60 s, and the contract scenario
   (200 ms cadence, 400 ms dwell) still detects within its 1 s bound.
5. **Churn stops at the source**: `health.state_age_ms` and `health.json`'s
   `state.age_ms` are second-quantized - `0` while the plane answers - so an
   idle bus produces no-op `SET`s, no generation movement, no publishes, and a
   byte-stable `health.json` that the 5 s write heartbeat covers.

## Consequences

- Detection latency keeps its shape: cadence + dwell still govern; the `DUMP`
  round-trip adds at most one tick, and a debounced publish costs at most one
  extra tick during churn.
- A v5state that accepts but never replies now holds a health tick for up to
  the 300 ms query bound - that is the degraded case the plane is paid to
  report, and the alternative (silent timeout) reports nothing. A dead one
  fails the connect immediately.
- v5state serves four small `DUMP` connections per second it did not serve
  before; v5health stops parsing 512 KB/s and walking 700 cmdlines/s, and
  v5state stops publishing a file nothing changed.
- `health.json` gains additive telemetry: `state.parses` and `roster.scans` -
  the counters this class of question gets answered with next time.
- The line protocol keeps its shape (`SET`/`DEL`/`DUMP` replies unchanged);
  older readers of the file are unaffected by the heartbeat, which stays.

## Alternatives

- **Header pread of `state.json`** (read the first 256 bytes, find
  `"generation":`): rejected - two parsers for one file, and it measures file
  freshness, not plane liveness; the flap history that bought `staleness_ms`
  (`bearer.path`, 25 rows) is a liveness story.
- **A subscription model** (the state plane pushes changes): the real
  end-state, rejected for this round - a new socket topology every producer
  must adopt, against a line protocol that already carries the needed
  generation. Audit recommendation 22's own sketch was the `DUMP` verb.
- **Poll slower** (lengthen the tick and the age caps): rejected - it cuts
  detection latency linearly and leaves the no-op-`SET` churn loop intact, so
  the bus still never goes quiet.
