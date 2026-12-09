# The fact table that filled on the way to 13 services

> Every L3 producer writes into one fixed table in `v5state`, and a write past
> its cap is refused with an `ERR` that no producer reads. On the 2026-11-18
> drill of `alpha.30.dev.1` that cap was reached exactly, two producers lost
> their facts, and the box booted a *stuck clock*. This page records what the
> device showed, the chain that connects a full table to a 1970 date, and the
> three changes that came out of it.

## 1. What the boot showed

The drill's acceptance covered the new app and the applet removal, and those
passed: 29 registry rows existed, `service.urngd` came up `ok`, `/bin/ip` was
gone, `/sbin/ip -V` answered `iproute2-6.18.0`, and `ss -lntup` matched
[port-surface](../reference/port-surface.md) entry for entry. Two rows were
`unknown` and stayed there:

```
bearer.path  unknown  fact modem.bearer_rx,modem.bearer_tx absent
time.sync    unknown  fact time.synced absent
```

The clock was wrong in the way that makes the second row the expected one:

```
$ date -u
Thu Jan  1 00:06:08 UTC 1970
```

Both rows are *claims on facts*, so the next step was the state document:

```
$ tr ',' '\n' < /run/v5/state.json | ...
facts: 128          # exactly V5_STATE_MAX_FACTS
health 42  services 52  modem 11  network 7  hw 6  led 5  super 4  uplink 1  time 0
```

`time` had **no** keys at all, `modem` had 11 of 16, and the eleven it had were
the ones the many-push sends; the five that were missing - `ccmni_count`,
`data_if_up`, `bearer_rx`, `bearer_tx`, and `act` - are the ones sent by the
single pushes that follow it in `snapshot_publish`. The table was full, and
the losers are whoever wrote last.

## 2. The chain

```
  128 facts reached  ->  modem.data_if_up refused
                          |
                          +-> v5timed gates every query on bearer_up()
                          |     (modem.data_if_up), so it never asks a server
                          |     -> time.synced never published
                          |     -> the clock stays at 1970
                          |
                          +-> v5led's bearer input missing -> the panel cannot
                                show the bearer as up
                        bearer_rx/tx refused -> bearer.path unknown
```

Two rows went `unknown` and a third symptom - the date - has no row of its own,
which is why the drill is the only place this was going to show up: `time.sync`
alone reads like a network problem, and `bearer.path` alone reads like a modem
problem. Neither is.

It is also worth saying what was *not* wrong: the network was fine
(`ping 223.5.5.5` answered), DNS resolved `ntp.aliyun.com`, and the bearer held
`10.65.1.149/30`. A reader who starts from `time.sync` will spend an hour on
the venue's uplink.

## 3. The arithmetic

| contributor | keys |
|---|---|
| 13 service manifests x (pid, restarts, since_ms, state) | 52 |
| 29 health rows (`health.check.<id>`) | 29 |
| producers' own fixed keys (health counters 13, modem 16, network 7, hw 6, led 5, time 5, super 4, uplink 1) | 57 |
| **total** | **138** |

The sum is an **upper bound**, not a live count: a producer only holds the
keys its current state has (time's five exist after a sync, `modem.act` while
the keep loop answers), and the live set on this boot is the 128 that fit. What
the bound is good for is the margin: the change added four service keys and one
row, so the previous image's demand was five keys lower - and its own rows were
all `ok`, `time.sync` and `bearer.path` among them, which is only possible if
those five keys still fit. **The table was five keys from saturation before
this change**, and the change is what made the next boot lose facts. That is
the shape of a threshold without a schedule: nothing in the tree said how close
the table was.

## 4. What changed

1. `V5_STATE_MAX_FACTS` is 320 (`src/v5state/v5state.h`; raised from 256 on
   2026-11-23 when `v5modemd` added the `modem.sim` key). The gate's
   conservative demand is 171, so 1.5x is 257; 320 keeps the reviewed margin.
   The live set at the original drill was 138, and is 139 with `modem.sim`.
2. A capacity refusal now names the key it refused - `last_error = "full:<key>"`,
   carried by the `STATS` reply - so the next saturation says what it lost
   instead of only counting it.
3. `tests/unit/test_state_capacity.py` recomputes the demand from the tree (one
   fact per row, four per manifest, plus the reviewed producer counts) and fails
   when 1.5x demand passes the cap. With the old cap it fails at 138; the next
   row or service is a gate failure rather than a boot.

The re-run on `alpha.30.dev.2` (the same image plus those three changes) is the
counter-evidence: **138 facts live of 256** - the number the test predicts -
`modem` holding all 16 keys, `time.sync` `ok` after one step via
`ntp1.tencent.com` (stratum 2, offset 5 ms), `bearer.path` `ok` with moving
counters, and `overall: ok` 29/29. Evidence:
(local workstation capture).

### The runtime alarm (2026-11-21, audit A3)

Those three changes left the refusal visible only to whoever asked `STATS`.
`state.json` now carries the bus's own `rejected` count and `error` beside the
facts; a refusal bumps the generation (so the generation-gated snapshot re-reads
it, ADR-0033); and the registry's `table.rejected` row (`stats:rejected` = `0`,
SEV2) turns the count into a health claim. That is the schedule for the symptom
the section below used to say was missing: a table that fills *after* a good
sync reads down while the clock is still stale, instead of waiting for the next
reboot.

## 5. What this does not decide

- **The table is still one bounded resource with no owner per producer.** A
  producer that grows silently is caught by the reviewed counts in the test, not
  by the daemon; a producer that *needs* more keys than the table has room for
  still has no way to say so.
- **The health plane's own facts compete with the plane it judges.** 42 of the
  138 keys are `v5health`'s. Growing the registry is the cheapest way to push
  the table towards its cap, and the row that would notice is one of the rows
  being starved. The 1.5x headroom buys ~30 more rows; after that the shape
  needs a decision (per-producer quotas, or a bigger table with a real budget),
  not another doubling.
- **The symptom check has a schedule; the remedy still does not.** The
  `table.rejected` row reports the count and the `full:<key>` error, but nothing
  retires or re-homes the losing producer automatically - an operator (or a
  later quota design) decides. What this buys is detection: the box can no
  longer lose writes silently after a good sync.

## 6. Evidence

- (local workstation capture) -
  the 27-ok/2-unknown snapshot and the row details quoted above.
- (local workstation capture) - the
  128-key document, grouped as in section 1.
- (local workstation capture) - the same box on
  `alpha.29`: `overall: ok`, 28 rows, `time.sync` and `bearer.path` both `ok`.
