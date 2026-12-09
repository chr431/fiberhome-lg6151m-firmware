# 2026-11-18: the health plane read a status client as a second daemon

## Timeline

All times UTC, boot `e71f623df388492` (uptime in ms from the ledger row):

| time | uptime | what |
|---|---|---|
| 2026-11-18T16:57:55Z | 732,920 ms | `service.v5state` turns `ok -> down`, detail `unit v5state matches=2`; the row had held `ok` for 694,265 ms |
| 16:57:55Z | 732,940 ms | the plane's `restart:v5state` verb fires (SEV3 `verb` row) |
| 16:57:55Z | 732,960 ms | `service.v5health` turns `ok -> down`, `unit v5health matches=2`; the row had held `ok` for 697,265 ms |
| 16:57:56Z | 734,250 ms | `service.v5state` `unknown -> down`, `matches=2`; the restart verb fires again |
| 16:57:56Z | 734,290 ms | `service.v5health` `unknown -> down`, `matches=2` |
| 17:00:40Z | 897,950 ms | both rows return `down -> ok`, `matches=1`, 165,031 ms after going down |

## Impact

Four SEV1 rows in one minute (two components, two transitions each), and two
`RESTART v5state` requests sent to the supervisor. The supervisor respawned
the state daemon while its facts were still being consumed; the box stayed
functional, but for ~165 s the health plane reported two of its own core
services down, and the ledger's own record of the interval was the only
truth. No user-visible outage was observed; the risk was that a restart at
the wrong moment drops the fact table (`/run/v5/state.json` is tmpfs) and
every consumer's facts with it.

## Root cause

`v5health`'s process check observed `argv[0]` only (`unit v5state`). Any
command whose executable was named `v5state` - a `v5state dump` or a status
client - counted as a second instance, so `matches=2` read as "the unit is
down". The same class had already been recorded for `v5netd` on 2026-11-17
([netd-device-adoption](../investigations/netd-device-adoption.md), the
`matches=2` paragraph), where a client of the status socket was the second
match.

Two further faults compounded it: the check had no observer exclusion yet, so
the plane's own invocation could match itself; and the row's verb was an
immediate `restart:`, so a false observation produced a real action. The
first `restart` then spawned a genuinely second process briefly, which made
the next observation `matches=2` again - a false positive feeding itself.

## Response

The ledger's coalescing and dwell kept the episode to four rows; the row
recovered by itself at 17:00:40 when the extra process exited. The restart
budget (`verb_budget`) bounded the action at two attempts rather than a loop.

## Prevention (landed)

- **Manifest-exact identity.** `v5health` now reads each `*.svc` manifest's
  `exec` + `args` into a roster and matches the running `cmdline` against it
  (`v5_proc_roster_count`, `src/common/v5proc.c`), instead of counting
  `argv[0]`. A status client with different arguments no longer matches, and
  the code says so where it matters (`v5health.c`, the `proc_slot < 0` case:
  "falling back to argv[0] is the defect this row retired").
- **Observer and ancestor exclusion.** `v5_proc_scan` skips its own pid and
  its ancestors, and has an explicit `include_observer` mode for the one check
  that must see itself.
- **The verb follows the observation's quality.** A row with no identity
  reads `unknown` (no action) rather than `down`; the `v5netd` row's verb was
  removed for the same class ([netd-device-adoption](../investigations/netd-device-adoption.md)).

The remaining exposure is a real second instance with byte-identical
arguments, which only a supervisor bug could create; the supervisor's takeover
path kills by full cmdline for that reason.

## Evidence

- Device ledger rows quoted above, read 2026-11-21 from
  `/data/v5/incidents.tsv` (boot `e71f623df388492`); the four SEV1 rows are the
  only SEV1s in the file.
- `tests/unit/c/p2_unit.c` covers the roster matcher and the judge
  (`v5_health_judge_proc`) including the `matches=2` verdict.
- The same class, earlier: [netd-device-adoption](../investigations/netd-device-adoption.md).
