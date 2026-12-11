# The log plane: one record for daemons, boot and the kernel

> **One sentence:** every supervised daemon's own output, every hostapd
> line, every explicit `v5_log_line`, the boot ring and any pstore record land in a bounded,
> timestamped record; a sink outage or a boot window spools instead of
> losing the line, and loss is a published fact rather than a silent zero. A
> crash - of a daemon, of the kernel, of a boot - is a named line at `crit`
> that is kept for thirty days, and a row in the incident ledger.

This page is the owner of the log **format, channels, rotation, retention,
spooling and query surface**. The service boundary stays in
[architecture.md](../architecture.md); the storage cap is
[storage-budget.md](storage-budget.md); the health rows are
[health-plane.md](../archive/reference/health-plane.md). The architectural decisions for crash
naming, kernel-ring following, severity-split retention, shutdown
classification and ledger intake live in
[ADR-0056](../archive/adr/0056-crash-retention-and-log-plane.md); the original choice to
ship a source-built sink instead of syslog is
[capability inventory](../reference/capability-inventory.md) row 19 and
[p2-service-plane](../investigations/p2-service-plane.md) c15.

## The channels

| channel | writer | format | bound | kept for | read by |
|---|---|---|---|---|---|
| `/data/v5/logs/messages.log` (+ `.1`..`.5`) | `v5logd` | `v5.log.v1` JSONL, every level | 2 MiB x 6 | the window alone, by size | `v5ctl logs`, GUI `/api/v1/logs` |
| `/data/v5/logs/important.log` (+ `.1`..`.31`) | `v5logd` | same, `warn` and `error` only | 2 MiB x 32 | 7 days (`warn`), 14 (`error`) | same |
| `/data/v5/logs/critical.log` (+ `.1`..`.7`) | `v5logd` | same, `alert`/`crit`/`fatal`: every crash, of a daemon or of the kernel, and an unclean boot | 2 MiB x 8 | 30 days | same |
| child stdout/stderr | `v5super` pipe, forwarded as `src=<unit>` | `v5.log.v1` via `v5_log_line`; a line that says it failed is a `warn` | sink bound | by its level | same |
| the kernel ring | `v5logd` follows `/dev/kmsg`, `src=kernel` with `klevel`/`kseq`/`kts` | `v5.log.v1`; `err` and worse as printed, a crash with its whole trace | the rate below, 300 lines a second | by its level | same |
| hostapd stdout/stderr | `v5hostapd.sh` -> `v5ctl logline`, `src=hostapd-mld`/`hostapd-2g`/`hostapd-5g`/`hostapd-guest` | `v5.log.v1` | sink bound | by its level | same |
| `/data/v5/logs/boot.log` (+ `.1`) | rcS/rc.d shell `log()` | plain text, `HH:MM:SS` | rotate at 256 KiB | by size | operator, boot tooling |
| `/data/v5/logs/dmesg.log`, `dmesg.late.log` (+ `.1`) | S05 / S98 | kernel ring text, twice a boot | rotate at 512 KiB | by count | operator |
| `/data/v5/crash/*` | S05 | kernel backend records: a dump as `<record-mtime>-<name>`, a console tail as `<boot-id>-<name>` | one copy per record, by content; the `crash` storage class, 8 MiB | by capacity | operator |
| `/data/v5/logs/v5mdfs.log`, `v5rpcd.log`, `v5mdboot.log` (+`.1`) | modem helpers | plain text | 8 MiB, 1 MiB tail, 30 s guard | by size | operator |
| `/data/v5/logs/uplink.log` (+ `.1`) | `v5uplink` | plain text, ISO 8601 | 1 MiB | by size | operator |
| `/data/v5/logs/v5disk.log` | `v5disk` | journal text | 256 KiB | by size | `v5disk status` |
| `/run/v5/incidents.intake` | `v5super`, `v5logd`, S05 | one line per crash: six tab-separated fields | drained by `v5health` each cycle | until read | nobody: it is a hand-over |
| `incidents.tsv`, `lag_audit.tsv`, `control.tsv`, `state_events.tsv` | `v5health`/`v5webd`/`v5state` | TSV | owned by their writers | SEV1 90 d / SEV2 30 d / SEV3 7 d | `v5ctl health`, GUI |
| `incidents.tsv.snapshot-*` | `v5health` | text | six at most, 32 KiB each: the D-state tasks with their stacks and the kernel ring's tail, written when a SEV1/SEV2 row goes down ([health-plane.md](../archive/reference/health-plane.md)) | by count | an operator, after a wedge |

A file the sink writes before the clock is stepped carries a 1970 stamp and
a 1970 mtime. Inside the `logs` class that made it older than every real-time
entry, and on the box on 2026-12-05 `important.log` (mtime 1970-01-01) was next
in line for the oldest-first trim while the class sat at its cap with the
modem logs. The three sinks are storage classes of their own since
([storage-budget.md](storage-budget.md)).

**pstore has to be mounted before it has any files.** BusyBox init does not
mount the pstore filesystem, so `/sys/fs/pstore` is an empty sysfs directory
even when the kernel has recovered a record: on 2026-11-25 a real panic record
sat in ramoops while every reading said "empty", and `/dev/mem` answered
EFAULT for the nomap range. S05 mounts it (`mount -n -t pstore pstore
/sys/fs/pstore`, idempotent and best-effort) before its copy loop. A dump is
named by the record's own mtime, so an older crash is not overwritten by a
newer one; a console record has no time of its own (its mtime is seconds into
the boot that reads it), so it is named by that boot's id - one console tail
per boot, of the boot that just ended.

**A record is saved once, and released.** The copy is verified by content
(`cmp` against every archived copy of that slot), then the record is removed
from the kernel zone: the next boot finds only what is new, so the panic
budget ([health-plane.md](../archive/reference/health-plane.md)) counts a panic once. Measured on
the box on 2026-12-02, the other way round: the storage pass had deleted the
archived copies while the records stayed in ramoops, every boot re-copied them
as new panics, and the budget's counter was itself in the trimmable class - so
it climbed at every boot and was also deleted before it could reach three. The
archive has a storage class of its own since, and so has the counter
([storage-budget.md](storage-budget.md)). The archive is `/data/v5/crash`, not
`/data/v5/logs/pstore` as it was before that day.

`dnsmasq` is a supervised child again: its `--log-facility=-` sends DHCP and
resolver messages to stderr, and `v5super` forwards them as `src=dnsmasq`.
The old `/data/v5/logs/dnsmasq.log` was unbounded and held open, so the
`logs` class could never reclaim it; it is not written any more.

`hostapd` is started by the WiFi bring-up, not by `v5super`, but it is in the
same record: `v5hostapd.sh` runs it in the foreground (no `-B`), owns the
pidfile, and sends every stdout/stderr line through `v5ctl logline`. The source
names distinguish the MLO process, the dual-BSS pair and the guest BSS. A line
whose text says `Failed`/`failed`/`error` is recorded at `warn`, so it also
lands in `important.log`; the pidfile still names the wrapper, which is what
`v5wifi-apply` replays and what a kill reaches.

## The kernel ring, followed

Until 2026-12-05 nothing wrote the ring after boot: `dmesg.log` at S05 and
`dmesg.late.log` at S98 each took it once, and the ring is 128 KiB - about
twelve minutes on this box. An oops on day three left nothing to read unless
it panicked, and then only its ramoops zone at the next boot.

`v5logd --kmsg PATH` follows it. The path is given by the manifest
(`/dev/kmsg`) and by S05v5logd for the bootstrap sink; without the option
nothing is read. The device is opened `O_NONBLOCK` - a reader that has caught
up blocks otherwise - and polled.

- **Kernel level to record level:** `0..2` -> `crit`, `3` -> `error`, `4` ->
  `warn`. `5..7` is not kept: the ring prints ninety-five notice lines a
  minute. Each line carries `src:"kernel"` and the kernel's own `klevel`,
  `kseq` and `kts` (seconds since boot).
- **A crash signature takes its context with it.** This kernel records an
  unprefixed message at debug (`CONFIG_MESSAGE_LOGLEVEL_DEFAULT=7`), so a
  register dump or a call trace is level 7 and its level would drop it. A line
  that carries one of the signatures - `Oops`, `Internal error`,
  `Kernel panic`, `kernel BUG`, `WARNING:`, `Unable to handle kernel`,
  `usercopy:`, `Out of memory`, `oom-kill`, `Killed process`, `Call trace:`,
  `INFO: task`, `soft lockup`, `hard LOCKUP`, the list corruptions,
  `Bad page state`, `refcount_t`, `SError`, `Hardware Error` - is `crit`, and
  up to 200 lines after it are kept as `crit` with `"ctx":true` until
  `---[ end`. Four lines follow that end mark as well: a hung-task dump prints
  one trace per task, and the next task's name and pid come between the last
  end mark and its own signature.
- **Storm bound:** 300 kept lines a second. Beyond it the lines are counted,
  and one `warn` line a second says how many. A ring that wrapped past the
  reader is counted too (`kmsg_overrun` in `V5 STATS`).
- **Cursor:** `dmesg.cursor` in the log directory holds `<boot id> <seq>`.
  The bootstrap sink and the managed one read one boot's ring without a gap
  or a repeat, and a sink that starts again reads only what is new. It moves
  forward only - the ring replays from its head for every reader, so a
  record the load already covered must not pull it back (on the box on
  2026-12-06 it did, and every kept line was written twice). The file is in
  the `dmesg` storage class, not the `logs` class the boot pass trims.
- **The ledger hears of it:** one row a minute for a signature, however many
  follow (`SEV1 system kernel.oops`, [health-plane.md](../archive/reference/health-plane.md)).

Not guaranteed: a sink that dies inside a capture window loses the rest of
that window; a sink that dies between the lines of one multi-line record may
repeat the lines it had already kept. Both need a crash and a restart of the
sink inside the same few hundred kernel lines.

## A crash has a name

Until 2026-12-05 `v5super` wrote `crashy exited status=11` at `info`: a bare
wait status, in the window that rolls in a day or two. On this kernel
`CONFIG_COREDUMP` is off, so that line was the only evidence a user-space
crash ever left. It is named and levelled now, by what the wait status says
and what the unit was asked to do:

| the unit | the line | level | kept |
|---|---|---|---|
| died by a signal while it meant to run | `crashy killed by SIGSEGV (11, core dumped) after 4120 ms; restarts=3` | `crit` | 30 days, ledger `SEV2 process <unit>` |
| exited non-zero | `oneshot exited 3 after 12 ms; restarts=0` | `error` | 14 days |
| a service that is meant to run exited 0 | `daemon exited 0 after ...` | `warn` | 7 days |
| was asked to stop, or a oneshot succeeded | | `info` | the window |

A child's own output has no level, so its words carry it (`v5_log_text_level`):
`failed`, `error`, `fatal`, `abort`, `segfault`, `assert`, `panic`, `cannot`,
`unable`, `denied`, `refused`, `corrupt`, `timeout`, `timed out`, and `exit N`
with N not zero make a `warn`. A counter at zero is not a failure
(`failed=0`, `fail 0`), and neither is an SSH session ending
(`exit before auth`). Measured on the box on 2026-12-05: 330 real failures in
three days, every one of them `info`.

The supervisor's own death is the one crash nobody saw: init respawns it and
says nothing. The next instance in the same boot says it - `crit`, and
`SEV1 process v5super` for the ledger.

## How the last boot ended

The boot after a stop is the only one that can say how the box went down,
and until 2026-12-05 it had nothing to read. S05v5logd reads what there is,
in this order, and puts it in the record:

| what the boot finds | level | what it says |
|---|---|---|
| a kernel panic record archived this boot | `crit` | the last boot ended in a kernel panic (the record's name follows) |
| `/data/v5/run/reboot.requested` - init was asked to stop, and `v5shutdown` ran | `info` | the last shutdown was requested |
| the update's pending job, on this slot (`mode=ab-apply`), or `apply`/`rollback` | `info` | the last reboot was the update chain's |
| the update's pending job for another slot | `crit` | the trial returned by itself |
| the reset key's staged request (`v5reset.requested`, performed by S08) | `info` | the last reboot was the reset key's |
| none of these | `crit` | no orderly shutdown before this one: panic, reset, power cut or a forced reboot |

The marker is the inittab `::shutdown` action ([v5shutdown](../../rootfs/etc/init.d/v5shutdown)):
it writes the marker, whole or not at all, then unmounts as the table used to.
A kernel panic is said whatever else the disk holds - a marker says how the
box meant to end, not how it did. Every archived record is a line as well: a
dump as `crit`, a console tail as `warn`.

The limits, so a `crit` is read for what it is. The update chain, the reset
key, `v5trial` and the panic budget reboot with `-f`, past init, so
`v5shutdown` never runs for them: their own word is read instead (the rows
above), and a trial that returned is a failure, said as one. **A reboot asked
for from the GUI (`v5webd`) or by an operator's `reboot -f` over SSH calls
`reboot()` itself and leaves no word: it reads as no orderly shutdown.** The
kernel's own `boot.reason=` token is on the command line, but its codes are
recorded nowhere in this tree, so it is not judged by. A boot that found the
marker and died before S05 would leave it for the boot after, which would then
read "requested".

## The record format: `v5.log.v1`

One JSON object per line:

    {"schema":"v5.log.v1","ts":"2026-11-22T12:00:00Z","ts_ms":1794...,
     "level":"info","src":"v5netd","pid":812,"msg":"converged ops=8/8"}

- `ts` is the producer's UTC ISO 8601 stamp, `ts_ms` the same instant in
  epoch milliseconds (the state plane's unit); `pid` is the producer, not
  the sink.
- `level` is one of `debug|info|warn|error|alert|crit|fatal`; a producer's
  `warning`/`ERR` is canonicalised, so `important.log` cannot miss a typo.
- A message is capped at **1536 bytes**, cut on a UTF-8 boundary, with
  `"truncated":true` when it was cut. The sink's line buffer is 4096; a
  foreign producer that still sends more is counted and drained to its
  newline, never silently disconnected.
- A plain (non-JSON) payload is wrapped by the sink with `src:"socket"`;
  a valid JSON object is passed through unchanged. Producers should use
  `v5_log_line`, not hand-built JSON, to get the fields above.
- Commands on the socket are `V5 PING`, `V5 STATS`, `V5 STREAM`, `V5 QUIT`;
  a payload that is exactly one of them is a command, by design.

## Loss is spooled, not dropped

When `v5_log_line` cannot get an `OK` - no socket yet, `ERR busy`, `ERR guard`,
a sink restart, or a timeout - the exact line is appended to
`<socket dir>/logspool/<pid>-<src>.jsonl` under `flock`, capped at 256 KiB
per process. `v5logd` ingests the spool at start and every second (only while
the disk guard is satisfied), appends each line through the same path as a
live line, then truncates the file. This is at-least-once: a crash between
append and truncate can duplicate a few lines, which is the right side of the
trade for a log.

The same mechanism closes the boot window: `v5super`'s first lines are
spooled before the supervised `v5logd` binds, then recovered. The sink no
longer unlinks `state.sock` (it never owned it), and `v5logd.svc` has **no
`depends = v5state`**: a bus failure must not take the log sink with it. The
only bus use is publishing the disk and loss facts, which retry.

`V5 STREAM` is the no-reply mode a supervisor uses to forward many child
lines over one connection; its `OK stream` is the one acknowledgement.

## What the sink guarantees

- **Atomic append:** the line and its newline are one `writev`; a short
  write is truncated back to the pre-write size, so a fragment can never be
  glued to the next record. The post-write check compares against the size
  this write should have produced, not merely the line length.
- **Rotation before the cap:** `max_bytes` per generation, `keep` generations,
  rotated `.1`..`.keep-1`.
- **Disk guard:** a write below `--min-free` (64 MiB) returns `ERR guard`; the
  producer spools it, and the alert path still writes.
- **Alert is a record:** `disk_low`/`disk_unknown`/`cleared` go to
  `messages.log`, `important.log`, the bounded alert file and
  `health.logd_disk`.
- **Lifecycle:** the sink writes its own `sink_start` line with the directory,
  socket, caps and spool path, so a restart is visible in the record.
- **Loss facts:** `health.logd_lost` (dropped + truncated; `bad_writes` is a
  subset detail in STATS) is published on change and at start; `ingested` is
  in `V5 STATS` but not a
  second fact, and there is no loss row: the table's headroom is a reviewed
  budget. Read the fact from `state.json`/the GUI; `logd.disk` is the only
  sink row ([health-plane](../archive/reference/health-plane.md)).
- `V5 STATS` returns `lines, bytes, rotations, dropped, alerts, bad_writes,
  alert_latency_ms, truncated, ingested, important, kmsg, kmsg_ctx,
  kmsg_skipped, kmsg_suppressed, kmsg_overrun, critical, expired,
  free_bytes, min_free`. `kmsg_skipped` is what the cursor covered: a sink
  that starts again says how much of the ring it did not read twice.
- **Three sinks by level.** Every accepted line goes to `messages.log`;
  `warn` and `error` are copied to `important.log`, `alert` and worse to
  `critical.log`. Each sink has its own generations, so neither the info
  stream nor a storm of warnings can push a crash out of its window.

## Retention and space

Size is the storm bound; time is what a level is kept for. The sink expires a
line of `important.log` or `critical.log` when its own `ts` is past its
level's band: **7 days for `warn`, 14 for `error`, 30 for `alert`, `crit` and
`fatal`**. `messages.log` is a window by size alone.

- The pass runs when the sink starts, the moment the clock is sane, and then
  once every 24 hours - and only while the clock is sane (the same threshold
  the ledger's retention uses). A generation is rewritten only when some line
  in it expired, so a quiet box writes at most one small rewrite a day; a
  generation left empty is removed. `expired` in `V5 STATS` counts the lines.
- A line stamped 1970 was written before the clock was stepped and has no age
  of its own: it takes the age of the first real date after it in the file
  (lines are appended in order, so it is at least that old), and is kept when
  there is none.

The caps ([classes.tsv](../../configs/storage/classes.tsv),
[storage-budget.md](storage-budget.md)): `messages` 14 MiB, `important`
64 MiB, `critical` 16 MiB, each a storage class of its own; `logs` is 64 MiB
for what is left of the directory, the modem logs first among them. The caps
are the worst case, not the expectation: on a healthy box `important.log`
held 59 lines in days (measured 2026-12-05). Retention beyond that is the
**incident ledger's** job (SEV1 90 d / SEV2 30 d / SEV3 7 d,
[reliability](../reference/reliability.md)), and a crash is in both.

## Query

    v5ctl logs                 # newest 20, timestamped from ts/ts_ms
    v5ctl logs -n 100 --level warn --src v5netd
    v5ctl logs --file /data/v5/logs/messages.log.1
    v5ctl logs --file /data/v5/logs/critical.log
    v5ctl logs --stats
    v5ctl logline --src boot "rcS complete"

The GUI answers `GET /api/v1/logs?file=&n=` with a bounded tail of any
`.log`/`.jsonl`/`.tsv` in the log directory (name-refused at `..`).

## What is deliberately not here

- **Shell boot lines as JSON.** `boot.log` stays plain text because it must
  exist before a JSON client; the content is bounded and the timestamp is
  UTC HH:MM:SS.
- **Modem daemon text logs** are bounded but not converted to `v5.log.v1`;
  their volume (18 MB in six minutes once) is why the guard exists.
- **Remote forwarding, compression, full-text search, time-range queries.**
  None of these is claimed; `v5ctl logs` is a tail, not a database.
- **Kernel changes.** `CONFIG_COREDUMP` (a user-space crash leaves its wait
  status and nothing else), the ramoops zone sizes (three dumps) and
  `CONFIG_MESSAGE_LOGLEVEL_DEFAULT` need a kernel generation of their own.
- **Soak.** The 30-day growth/retention trend is an R4.2 measurement, not a
  host test; it stays open.

## Evidence

- The gaps this page's 2026-12-06 changes close, measured read-only on the
  box: (local workstation capture) - the ring's
  turnover, the `exited status=11` line, the 330 failures at `info`,
  `important.log` at 59 lines with a 1970 mtime in a class at its cap.
- Host contracts and the loss/spool/stream cases:
  [test_p2_services.py](../../tests/unit/test_p2_services.py) (logd + super
  scenarios: the kernel ring through a pipe stand-in, the cursor across a
  restart, the retention bands, a crash named and kept, the intake to the
  ledger), [p2_unit.c](../../tests/unit/c/p2_unit.c) (levels, the ring's
  parse and capture window, the expiry rule, the intake line).
- Hostapd wrapper: [test_v5hostapd.py](../../tests/unit/test_v5hostapd.py)
  (line forwarding, pidfile, TERM) and the WiFi hygiene checks in
  [test_v5wifi_conf.py](../../tests/unit/test_v5wifi_conf.py).
- Boot wiring: [S05v5logd](../../rootfs/etc/rc.d/S05v5logd),
  [v5shutdown](../../rootfs/etc/init.d/v5shutdown),
  [S98v5boot](../../rootfs/etc/rc.d/S98v5boot), [boot-order.md](boot-order.md);
  [test_pstore_archive.py](../../tests/unit/test_pstore_archive.py) runs S05
  whole - the archived record said, the boot's reason, the marker read end to
  end - and [test_shutdown_marker.py](../../tests/unit/test_shutdown_marker.py)
  the shutdown action.
- The storage classes under the real plan:
  [test_v5disk.c](../../tests/unit/c/test_v5disk.c).
- The earlier measured alert (21 ms) and rotation bound:
  [p2-service-plane.md](../investigations/p2-service-plane.md).
