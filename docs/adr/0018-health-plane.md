# ADR-0018: one health plane - a registry of checks, four values, and bounded verbs

Status: **accepted 2026-11-16**

> V6 applicability: V5 userspace only - historical for V6; `v5health` and `configs/health/checks.tsv` are V5 userspace.

## Context

Three supervision roles exist and each already has an owner: `v5super` keeps
processes alive and never judges ([ADR-0005](0005-service-supervisor.md)),
`v5state` keeps the fact bus, and `v5health` owns "semantic health (L1/L2/L3),
the restart budget and the incident ledger". What `v5health` actually knows is
five hardcoded observations in one C file: a `STATUS` on the supervisor socket,
a `V5 PING` on the log socket, a manifest match by exact argv, `statvfs` on
`/data`, and the age of `state.json`. It runs every 400 ms, folds them into
`health.overall`, appends to `incidents.tsv`, and may ask the supervisor to
restart a service inside a per-service budget.

That shape was enough for a skeleton. Four measurements on 2026-11-16 show what
it costs now.

1. **A dead bearer was invisible.** With the SIM pulled out of a running box,
   `wwan0` kept its address and its metric-0 default route, the modem answered
   `+CME ERROR: 10` on the AT channel, and the box kept sending every packet
   into it. `state.json` carried `network:{}` and `modem:{}`: there was no fact
   to go stale, nothing to judge, and no row in the ledger
   ([investigation](../investigations/sim-absent-and-bearer-supervision.md)). A
   plane that only knows the processes it was told about cannot see a claim
   about the outside world.
2. **A criterion latched.** `health.logd_disk` read `critical` and
   `health.logd_free_bytes` read `0` while `/data` had 712 MB free, because the
   alert path is the only writer of those keys. A judgement with no recovery
   path is indistinguishable from the failure it described - a false red, which
   the honesty rule forbids as much as a false green.
3. **The ledger flooded.** `incidents.tsv` holds 942 rows, **531 of them inside
   the single minute 02:03**, all `system overall_changed`, while the folded
   value changed about nine times a second. There is no dwell, no coalescing,
   no rate limit and no retention: the file grows until something deletes it.
4. **There was no third value.** `overall` is computed once per cycle as
   `ok|degraded|critical`, so a check that cannot be evaluated is folded as
   green, and a bouncing input produces both a useless aggregate and a full
   ledger.

The reliability contract already asks for the opposite:
[R2.1](../reference/reliability.md) (one state source), R2.2 (detection latency,
event-driven where the kernel gives an event), R2.6 (L1/L2/L3 labels, "an
L1-only component must not be shown green"), R1.1-R1.3 (one ledger with
severity, duration and retention) and R4.1 (a coverage table: every resident
process or function is supervised or equivalent). What is missing is not another
daemon. It is a **shape**: one place where a criterion is data, one set of
values it may take, one discipline for recording transitions, and one bound on
what it may do.

## Decision

### 1. Three roles stay; there is no fourth process

`v5super` keeps lifecycle, `v5state` keeps the bus, `v5health` becomes the
**judge**: it reads a registry, observes, folds, records and - rarely - asks. No
new daemon, no per-subsystem watchdog, no change to the boot order.

### 2. A check is data: `configs/health/checks.tsv`

One row per check, installed to `/etc/v5/health/checks.tsv` the way the storage
classes are installed from [classes.tsv](../../configs/storage/classes.tsv). A
TSV with a `#` default header, so most rows stay short:

| column | meaning | default |
|---|---|---|
| `id` | stable `<area>.<subject>[.<facet>]`; also the state key | required |
| `kind` | `process` \| `resource` \| `claim` | required |
| `level` | `L1` \| `L2` \| `L3` (R2.6) | required |
| `expect` | `present` \| `absent` \| `ok` \| `lt:<bytes>` \| `eq:<value>` | `ok` |
| `observe` | `fact:<key>` \| `proc:<unit>` \| `argv0:<token>` \| `statvfs:<path>` \| `delta:<fact>:<ms>` \| `event:<netlink\|uevent\|inotify>` | required |
| `producer` | the component that publishes the fact; `-` for a local observation | `-` |
| `cadence` | `event` or a period in ms | `1000` |
| `max_detect_ms` | the latency this check promises a consumer (R2.2) | `cadence` |
| `staleness_ms` | age at which the fact becomes `unknown` | `3 * cadence` |
| `dwell_ms` | how long a transition must hold before it is recorded | `2000` |
| `coalesce_ms` | identical transitions inside this window are counted, not appended | `60000` |
| `sev` | `SEV1` \| `SEV2` \| `SEV3` of entering `down` (R1.2) | required |
| `verb` | `none` \| `restart:<service>` \| `withdraw:<set>` | `none` |
| `verb_budget` | `<n>/<window_s>`; the plane stops acting when it is spent | `2/3600` |
| `excludes` | `upstream` when a `down` here must exempt service outages (R3.4) | `-` |

Two rules make the table trustworthy, and both are structural rather than
convenient:

- **A fact with no producer is not a check.** `fact:` and `delta:` rows must
  name the component that publishes the fact. A criterion the judge would have
  to obtain by reaching into someone else's device is rejected, not implemented
  (rule 4).
- **Every check promises a number.** `max_detect_ms` is what a display may
  quote; a check without an event source carries its polling period as that
  promise instead of pretending to be instant.
- **A process row judges an identity it can name.** `proc:<unit>` is the exact
  cmdline the unit's manifest declares (`exec` + `args`), and `argv0:<token>` is
  the weaker first-token form, allowed only for a process no manifest declares.
  A row that can name neither reads `unknown`. Counting a shared argv[0] is how
  one `v5netd status` client read as a second instance and cost the daemon two
  restarts (2026-11-17).

> **Amendment (2026-11-23, the first boot of dev.21): an `age:` row reads the
> wall clock once per touch.** The row judged "wall clock now minus mtime".
> The box has no RTC: it boots at the epoch, and the first NTP answer steps
> the clock by fifty-six years, so every marker touched before that step read
> that old. `stats.reader` went down at seventeen boots of seventeen on
> record, each a SEV2 that was no incident - and, since the wedge amendment,
> a snapshot at every boot; `web.serve`, which now carries the GUI's restart,
> was caught inside its dwell in two of them
> ([wedge-2026-11-23](../investigations/wedge-2026-11-23.md)).
> A clock is the producer's stamp, not the judge's ruler: the judge now
> places each new touch on the monotonic clock and ages it from there. A
> step changes nothing until the producer touches again, and a producer that
> stopped before a step is still caught at its bound. A stamp the current
> clock cannot have written - a marker from before a step the plane slept
> through - is `unknown` until the next touch, never `down`. Rule 3's word
> for a stamp with no age in this clock is `unknown`, and a false SEV2 at
> every boot is the false red rule 7's ledger must not carry. The clocks are
> read *after* the marker is looked at, not before: sampled first, with a
> state-bus round trip in between, a rewrite that lands in that window
> carries an mtime newer than "now" and the look calls it foreign (four such
> looks in seventy-five seconds, measured). Nothing in the table changes;
> the semantics of one observe form do.

> **Amendment (2026-11-24): the hardware sentence above was wrong; the
> decision stands.** The board does have an RTC - a cell of the MT6685
> companion chip - but it restarts at power-on, so the box still boots at
> the epoch and the judge's clock, the rules and the table are unchanged
> ([rtc-hardware](../investigations/rtc-hardware.md)).

### 3. Four values, and one fold

A check is `ok`, `degraded`, `down` or `unknown`. `unknown` is neither a
failure nor a success: it means the fact is missing, the observation failed, or
the fact is older than `staleness_ms`. The fold is fixed:

```
overall = down      if any check is down
          degraded  else if any check is degraded
          unknown   else if any check is unknown
          ok        otherwise
```

So one unknown check cannot turn a healthy box red, and it can never make it
green either - R2.6's "L1-only must not be shown green", applied to every level.
The bus carries `health.check.<id>` per check plus `health.overall` and a count
per value, so a display can render "1 unknown" instead of guessing.

> **Amendment (2026-11-21, audit A15): the third line is level-scoped.** An
> `unknown` from an **L3** row contributes `ok` to the top signal; L1 and L2
> contribute it as `unknown`. L3 is the experience claim, and a row like
> `bearer.path` is unknown precisely because nothing was asked of an idle
> standby bearer - a healthy configuration read `overall: unknown` for ever
> (device 2026-11-21 00:23: 34 ok / 0 down / 1 unknown). Silence from an L1/L2
> row is not a non-claim but a defect, so it still holds the fold. Down and
> degraded count at every level, and `health.count.unknown` keeps counting
> every unknown - only the top signal stops letting an idle L3 row hold it.

### 4. Facts come from producers; the judge never opens a device

`v5health` may read the files it is given and talk to the two sockets it already
talks to. It may not open `/dev/ccci_*`, `/sys/kernel/debug`, or any node whose
single opener belongs to another component.

The rule is not tidiness. The modem's RPC channel is owned by `v5rpcd`, and
`v5mdboot` holds `/dev/ccci_monitor`, which is single-opener and whose release
path stops the modem ([v5modem-up.sh](../../src/lg6151m-modem/lg6151m-modem-up.sh) sections
0-2). A judge that can wedge the modem is a judge that can cost a boot. The
bearer's semantic facts - SIM, registration, call - can therefore only be
published by whoever holds that channel: today `v5rpcd`, which replaced
`ccci_rpcd_com`, and per [the boundaries table](../architecture.md) section 3 the
target owner of the modem domain is `v5modemd`. The judge consumes the facts
either way; it never reads the channel.

> **Amendment (2026-11-23, the 10:36 wedge): the judge may be given one more
> file, and a serious incident leaves the box as it was.** The box wedged,
> `web.serve` said down at 10:37:13, and the reboot took the only copy of
> what was wrong - no stack of the task that held the lock, no kernel ring
> ([wedge-2026-11-23](../investigations/wedge-2026-11-23.md)). So when a row
> enters down at SEV1 or SEV2, the judge writes one snapshot beside the
> ledger: every task in D state with its kernel stack and wchan, and the tail
> of the kernel ring (rule 7's ledger gains an attachment; one per two
> minutes, six kept, [snapshot.h](../../src/v5health/snapshot.h)). The ring
> is `/dev/kmsg`, and rule 4 holds: the manifest hands it over with
> `--kernel-ring`, the judge opens nothing it was not given, and that one
> has no single opener and belongs to no component - the rule's reason is
> untouched. Without the option the snapshot says "not given, not read".

### 5. Detection is declared, because not everything has an event

Where the kernel gives an event, a check declares `event:` and its
`max_detect_ms` is single-digit milliseconds: carrier is `netlink`, a USB
attach is `uevent`, a file is `inotify`. Where nothing gives an event, the check
declares a period and the latency becomes part of the contract instead of a
guess.

The SIM forced the wording. Measured on this board: the DT carries
`spmi@12804000/md1_sim1_hot_plug_eint` with `status = okay`, but no driver is
bound, `/proc/interrupts` has no such line, and pulling the card leaves no
kernel message; the Quectel status URCs are not implemented either
(`AT+QSIMSTAT?` and `AT+QSIMDET?` both answer `+CME ERROR: 4`). SIM state today
is poll-only, and this ADR records that as a promise of seconds rather than
papering over it with a faster poll on a shared channel.

### 6. Verbs are bounded, and there are exactly three

- `restart:<service>` - through the supervisor socket, inside the budget
  [ADR-0005](0005-service-supervisor.md) already gives health. It is the only
  lifecycle verb, and it belongs to the judge rather than the supervisor for
  0005's reason: the supervisor never decides health.
- `withdraw:<set>` - a render, not an action: the address, route or fact that
  the check's `down` retracts. "A pulled card leaves a dead default route"
  becomes impossible by construction, because the route is derived from the fact
  instead of installed once at boot.
- **No dial.** A redial belongs to the modem chain and its attempt counter
  (`/data/v5/run/cell-attempts`); a health loop that redials would spend the
  boot guard's budget on a fault it cannot fix. This plane may publish that a
  dial is justified. It may not dial.

Each verb has a budget and a cooldown. When the budget is spent the plane
publishes `verb_exhausted` and keeps reporting without acting - the shape the
supervisor already uses for restarts, extended to every action the plane owns.

### 7. The ledger is edge-triggered, with dwell, coalescing and retention

A row is written when a check's value changes, and only if the new value holds
for `dwell_ms`; identical transitions inside `coalesce_ms` increment a counter
on the previous row (`repeat=N`) instead of appending; a per-source rate limit
(default 12 rows/min) is enforced, with a `suppressed=N` row when the source
recovers. Every row carries what R1.1 asks for - `ts, severity, category,
component, duration_ms, evidence_ref, detail` - plus `boot_id` and `uptime_ms`,
because the box has no RTC and absolute epochs cannot be compared across a
reboot ([board-facts](../reference/board-facts.md) section 5).

Retention is the writer's job (R1.3: SEV1 90 d, SEV2 30 d, SEV3 7 d). That also
closes a collision found today: the ledger lives under `/data/v5/logs`, so the
storage budget's `logs` class deletes it by mtime long before SEV1's retention
is over ([storage-budget](../reference/storage-budget.md)).

Amendment 2026-11-21 (audit R2): a row written while the clock is still the
epoch says so - `ts=boot+<seconds>`, a value the ledger's own parser rejects -
rather than dating itself `1970-01-01`, which made the retention audit count
those rows as the oldest in the file. For a mixed ledger the band is
undecidable; the audit says so instead of guessing an age.

> **Amendment (2026-12-06, [ADR-0056](../archive/adr/0056-crash-retention-and-log-plane.md)):**
> crash events outside check transitions (`v5super` signal deaths and
> self-restarts, `v5logd` kernel crash signatures, and `S05v5logd` panics and
> unclean boots) now enter the ledger through `/run/v5/incidents.intake`, read
> only from the `--intake PATH` explicitly granted in the manifest (preserving
> rule 4), claimed atomically by rename and rate-limited per component
> ([health-plane.md](../archive/reference/health-plane.md)).

### 8. A component never judges itself

The judge's own health is judged by its neighbours: the supervisor's restart
budget says whether it stays up, and the age of `state.json` says whether it is
still publishing. That rule replaces the "self-judgement readiness loop" that
[checklist](../reference/checklist-state.tsv) row 16 leaves open, and it is
[AGENTS.md](../../AGENTS.md) section 7's third failure mode - the observer is
inside the observation - made structural.

*(2026-11-21: "the age of state.json" is now judged as the state plane
answering a `DUMP` per tick, and `bus.snapshot` keeps watching the file's
heartbeat - [ADR-0033](../archive/adr/0033-generation-gated-snapshot.md). An unchanged state
is not an unstale one.)*

### 9. Coverage is a gate, not a promise

`tools/check/healthcheck.py`, part of `make check`, verifies the registry the
way [storagecheck.py](../../tools/check/storagecheck.py) verifies the storage
table: every `.svc` manifest has a row, every `restart:<service>` names a
manifest that exists, ids are unique, `level` and `sev` come from the closed
sets, `fact:`/`delta:` rows name a producer, and no row is missing
`max_detect_ms` or `sev`. R4.1's coverage table then exists as a build
artifact rather than as a claim.

### 10. A restart seeds; it does not announce

On start the plane seeds every check's current value and writes one
`plane.started` row. Otherwise every supervisor restart would republish every
transition it can see - rule 7's flood, caused by recovery instead of by a
bouncing input.

## Consequences

- **The bearer gets rows, not a daemon.** `bearer.control` (L1, `md1:4` and the
  three processes), `bearer.registration` (L2, a fact from `v5rpcd`) and
  `bearer.path` (L3, a `delta:` on `wwan0` receive counters over a window -
  never one ping, because a bearer takes about ninety seconds to start
  forwarding, [boot-check-window](../investigations/boot-check-window.md)). Its
  route becomes a `withdraw:` render of the L2 fact.
- **A criterion can say "unknown".** Every consumer - `health.json`, the state
  bus, later the GUI and the LED - must render it as its own value. More work
  per consumer, less per criterion.

  > **Amendment (2026-12-01, the Lead's decision): the panel renders verdicts,
  > not the fold.** `v5led` had made the wifi lamp the panel's only beacon,
  > blinking on `health.overall down`: on a box whose wire was up and whose
  > WiFi was serving, a card pulled for a test read as a WiFi fault for four
  > minutes. The fold is worst-wins over every row, and the reference already
  > says a reader who wants "is the box serving" reads the rows. A lamp now
  > says what its own verdict says - the wifi lamp `wifi.ap`, the signal
  > columns the bearer's verdicts, the WAN lamp the wire's - and no lamp
  > carries the fold; a row with no lamp of its own is read in `health.json`
  > and the ledger. The panel still judges nothing: it reads one more fact,
  > `health.check.wifi.ap`
  > ([health-plane](../archive/reference/health-plane.md), the panel policy).
- **The registry is reviewed like code.** A new subsystem adds a row and a
  producer, and the gate fails if it forgets; a threshold change is a reviewed
  diff in a table rather than a rebuild.
- **`v5health` grows a parser and a scheduler and must stay non-blocking.**
  Every observation it makes is local, bounded and cheap, because a slow one
  would push the 400 ms cycle and make every `staleness_ms` a lie. The slow work
  lives in the producers.
- **Two new thresholds can be wrong for a while.** `dwell_ms` and
  `coalesce_ms` default to 2 s and 60 s, chosen too slow rather than too fast,
  and are expected to be re-measured against R1.2's severity bands.
- **Nothing about boot order, the dial, the storage guard or the firewall
  changes.** The plane observes and renders; it does not own the boot chain.

## Alternatives rejected

- **A watchdog per subsystem - the bearer's own daemon.** It duplicates the
  cadence the plane already runs, duplicates the ledger, and reimplements
  budget, dwell and `unknown` per daemon. That is exactly how the latched
  `logd_disk` and the 531-row minute happened: a component deciding its own
  truth. It also violates R2.1's single source by construction.
- **Put the actions in `v5super`.** [ADR-0005](0005-service-supervisor.md) is
  explicit that the supervisor never decides health; judging and acting must
  stay separable or a bad threshold becomes a restart loop with no ledger entry.
- **Let each consumer judge the facts.** The GUI, the LED and the API would each
  grow their own thresholds - duplicate truth one layer up, which R2.1 and R2.4
  forbid by name.
- **Let the judge probe the modem directly.** It would contend for a
  single-opener channel the boot chain depends on, and one hung probe would
  stall the cycle that produces every other fact.
- **Keep the hardcoded checks and add the bearer as a sixth one.** Cheapest for
  one check, and it leaves every future criterion with the same three defects:
  no `unknown`, no dwell, no coverage gate.

## What this ADR does not decide

The producer assignment for future facts (the bearer's L2 producer is named here
because the channel forces it; the rest are named when their rows land), the
`withdraw:<set>` syntax, and the values of `dwell_ms`/`coalesce_ms` beyond the
defaults above. Those belong to the table and to the check that reads it.
