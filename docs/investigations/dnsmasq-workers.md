# "dnsmasq ran as several instances": its own TCP workers, counted, and a restart that was a kill

> **Symptom.** The health plane files `service.dnsmasq ok -> down`, detail
> `unit dnsmasq matches=2` (also 3, 5, 17, 31), SEV2, `overall` turns red,
> and the row's verb restarts the resolver. Twice in the 24 h soak on
> `5.0.0-alpha.38` the LAN then had **no DNS and no DHCP for 146 s**, while
> the supervisor started twenty replacements that each died with `failed to
> create listening socket ... Address in use`.
>
> "What spawns the extras is open" was the last word in
> [wedge-2026-11-23](wedge-2026-11-23.md); this closes it. Evidence:
> (local workstation capture) (`03-ledger-and-modem-log.txt`,
> `incidents.tsv.snapshot.txt`, `04-dnsmasq-config.txt`,
> `05-dnsmasq-snapshots.txt`, `06-dnsmasq-restart-window.txt`).

## Nobody spawns a second instance

The count is right and its meaning was wrong. dnsmasq 2.93 **forks one
process per TCP query**: `dnsmasq.c`, `tcp_request()` - a parent side that
records the pid in `tcp_pids[]`, and a child that serves the connection and
exits (`config.h`: `MAX_PROCS 30`, "default max no children for TCP
requests"; `CHILD_LIFETIME 150`, the alarm that ends a child whose connection
stays open). A fork does not exec, so every worker carries the daemon's argv
byte for byte - and the roster's identity is exact argv equality. The ledger
says the rest:

| matches | what it was |
|---|---|
| 2 | the daemon and one TCP query in flight |
| 3 | the daemon and two |
| 31 | the daemon and all thirty slots busy (2026-11-24T16:12:12Z and 16:49:22Z) |

The shape repeats on seven boots in the ledger, 2026-11-22 to 11-24
(`boot+142s matches=2`, `boot+296s matches=2` on one of them): something on
the LAN holds a TCP DNS session open long enough for a 5 s row to see it.
With the verb budget exhausted the count returned to 1 by itself in 27-62 s
- the worker's own lifetime. No second spawner exists: the supervisor starts
a unit only when its `pid == 0`, and the box ran one supervisor.

## What the false down then cost

The row's verb is `restart:dnsmasq`, and the restart was worse than the
verdict. From the box's log, 2026-11-25T14:19:05Z:

| time (Z) | line |
|---|---|
| 14:19:05 | `restart requested for dnsmasq` |
| 14:19:08 | `killing dnsmasq pid=1898` - **no `stopping` line before it** |
| 14:19:09 | `dnsmasq exited status=9`, `started dnsmasq pid=10095` |
| 14:19:09 | `failed to create listening socket for 192.168.10.1: Address in use`, `exited status=512` |
| ... | the same pair every 0.5-10 s, twenty times |
| 14:21:35 | `dnsmasq[10260]: started, version 2.93` |

Three defects, each one line of code:

1. **The roster counted workers as instances.** `matches == 1` is the
   `present` judge, and a fork keeps the argv. The judge could not tell a
   worker from a twin, so a healthy resolver with one TCP query open read as
   two daemons.
2. **A restart never asked the unit to stop.** `v5_super_request_restart()`
   set the state to `STOPPING` itself, with a comment that `plan()` sends the
   SIGTERM on the next tick - but `plan()` sends it from the `RUNNING`
   branch, which the request had just left. The next action was the
   deadline's SIGKILL. Every restart the plane or a SIGHUP reload ever asked
   for was a kill `stop_timeout_ms` later, for every unit.
3. **A killed dnsmasq leaves its workers holding the sockets.** SIGKILL
   reaches one process. The workers are not reaped by the supervisor (they
   are not its children), they keep the bound UDP and TCP 53 descriptors, and
   `bind-dynamic` lets the replacement start and fail rather than refuse. The
   workers leave when their own alarm fires - `CHILD_LIFETIME`, 150 s: the
   measured 146 s and 152 s.

dnsmasq is blameless in the last two: on SIGTERM it ends every worker itself
(`EVENT_TERM`: "Knock all our children on the head") and exits. It was never
sent one.

## What changed

- **An instance is a match whose parent is not also a match**
  ([v5proc.h](../../src/common/lg_proc.h), `v5_proc_classify`). One `/proc`
  walk, one `ppid` read per match, for both the roster and `v5ctl status`.
  A worker whose parent is gone is an instance again - an orphan that
  outlived its unit *is* something to report - and a match whose parent
  cannot be read counts as an instance: the rule errs towards reporting. The
  row's detail names the workers when there are any
  (`matches=1 workers=2`), so the next reader sees what the count is made of.
- **A restart asks first**
  ([v5super_core.c](../../src/v5super/v5super_core.c)). The request leaves
  the state `RUNNING` with `want_running = 0`; `plan()` turns it `STOPPING`,
  arms the deadline and queues the SIGTERM. The SIGKILL is still what the
  deadline adds, once.
- **A unit can take its process group with it** (`kill_group = 1` in a
  manifest, [dnsmasq.svc](../../rootfs/etc/v5/services/dnsmasq.svc) is the
  one unit that says so). The supervisor starts every unit in a session and
  a group of its own; SIGKILL - at the deadline, after an exit, or when the
  supervisor stops - now also reaches `-pid`. SIGTERM still goes to the unit
  alone, so a unit that can shut its workers down in order does. Off by
  default, because what a unit's children are for is the unit's own business
  until it says otherwise: `v5webd`'s apply jobs and `v5modemd`'s redial are
  not this shape, and their behaviour is unchanged.
  The group number is safe to signal after the unit is gone: a pid number is
  released for reuse only when its last reference drops, and a process group
  holds one (`kernel/pid.c`, `free_pid`).

## Host proof

- The C suite: the classification on synthetic walks, then for real - a
  forked child that keeps the test's own argv, and a walk beside it that
  finds one instance and one worker
  ([p2_unit.c](../../tests/unit/c/p2_unit.c)).
- The restart as a state machine, step by step: SIGTERM, nothing inside the
  grace, SIGKILL at the deadline and once, a second restart in flight stacks
  nothing, a stopped unit is a plain start.
- A scenario against a real supervisor and a unit with dnsmasq's shape - a
  worker that keeps the unit's argv and ignores SIGTERM
  ([p2_scenarios.py](../../tests/unit/p2_scenarios.py), `super_workers`):
  the restart is asked (`stopping forker pid=<n>`), a unit that honours the
  term is never killed, **the replacement is running 5.3 ms after the
  request** where the kill path took 3 s, the old worker is gone after a
  restart and after a kill, and a second unit without the flag keeps its
  worker - the default is the same as before
  ((local workstation capture)).

## Device proof (`alpha.39.dev.1`, 2026-11-26 23:05 local)

Twice under the device lock, each with a TCP DNS session held open from the
workstation so that a worker was alive (`18-restart-test.txt`,
`19-kill-test.txt`):

- **`v5ctl restart dnsmasq`.** With the worker alive the row read `ok` and
  `v5ctl diag` listed one instance. The log, inside one second:
  `stopping dnsmasq pid=1942` - `exited status=0` - `exiting on receipt of
  SIGTERM` - `started dnsmasq pid=2797`. No `killing`, no bind failure; UDP
  DNS answered 2 s after the request; the held session was closed **0.3 s**
  after it. On `alpha.38` the same request produced `killing dnsmasq` 3 s
  later and then 146 s of `Address in use`.
- **`kill -9` of the unit.** Two processes carried the argv, the worker
  (2909) the unit's child, and the row still read `ok`. The log: `exited
  status=9`, `killed dnsmasq's process group 2797 (the unit exited)`, and
  the replacement `started` one second later with no bind failure anywhere
  in the log; the held session closed 0.3 s after the kill, where the
  orphan used to hold the socket for up to 150 s.

The plane filed no `service.dnsmasq` row for either.

## Open items

1. **A unit without `kill_group` still orphans its children when it is
   killed**, as it always did. That is a property to choose per unit, not a
   default to flip: an apply job killed midway and one left to finish are
   different failures.
2. **Why a client holds thirty TCP DNS sessions at once** (the 11-24 boot)
   was not looked for; the resolver no longer pays for it either way.
3. **The restart verb itself stays on the row.** A true duplicate - two
   parents - is still a restart, and is now a graceful one.
