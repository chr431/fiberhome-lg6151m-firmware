# ADR-0056: every crash is named, the kernel ring is followed, and logs are kept by severity
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0056-crash-retention-and-log-plane.md`; see [what `docs/archive/` means](../README.md).

> Status: **accepted 2026-12-06** by the Lead. Recorded retroactively after the logging
> and crash-retention round landed (`a98bc5a`..`7d56bcb`) and was verified on
> the box running `5.0.0-alpha.44.dev.5` (slot b). It amends
> [ADR-0018](../../adr/0018-health-plane.md) rules 4 and 7 for the `--intake` ledger
> path, while preserving [ADR-0005](../../adr/0005-service-supervisor.md) and
> [ADR-0017](../../adr/0017-storage-budget.md) without changing their mechanisms.

## Context

For an unattended soak, an error or a crash must leave a record that outlives
the rolling window it was written in. Read-only measurements on the box on
2026-12-05 and 2026-12-06 ((local workstation capture)
and (local workstation capture)) exposed five structural gaps
across the log sink, the supervisor, the boot sequence, the health ledger and
the storage table:

1. **User-space crashes and failures had no durability or name.** `v5super`
   logged signal deaths as `exited status=11` at `info` inside `messages.log`
   (which rolls in roughly two days), on a kernel with `CONFIG_COREDUMP` off
   where that line was the only evidence a crash ever left. Child stdout/stderr
   failures (330 measured in three days) were all emitted at `info`, and a
   restart of `v5super` itself inside a boot left no record.
2. **The kernel ring was never followed after boot.** `S05v5logd` and
   `S98v5boot` each dumped `dmesg` once; the 128 KiB ring wraps in roughly
   twelve minutes, so a kernel oops or warning on day three disappeared unless
   it panicked. In addition, this kernel uses `CONFIG_MESSAGE_LOGLEVEL_DEFAULT=7`,
   so stack traces and register dumps are printed at debug level.
3. **A boot could not tell how the previous boot ended.** An orderly shutdown,
   an update-chain reboot, a reset-key reboot, a kernel panic and a power cut
   or forced reboot looked identical to the boot that followed.
4. **Crashes outside check transitions never entered the incident ledger.**
   [ADR-0018](../../adr/0018-health-plane.md)'s check table sees state facts and process
   presence, not a signal death reaped by `v5super`, a kernel oops in the
   ring, or an unclean boot detected at `S05v5logd`.
5. **Time-sensitive logs lost the storage eviction race.** Because the board's
   MT6685 RTC restarts at power-on ([ADR-0018](../../adr/0018-health-plane.md)), pre-NTP
   files carry a 1970 mtime. `important.log` (10 KiB, 59 lines, 1970 mtime)
   shared the `logs` storage class (at 64,548 KiB of 65,536 KiB alongside
   41 MiB of modem logs) and stood next in line for oldest-first deletion.

The exact formats, byte bounds, retention intervals, storage caps and query
commands live in [logging.md](../../reference/logging.md),
[health-plane.md](../reference/health-plane.md) and
[storage-budget.md](../../reference/storage-budget.md). This ADR owns the
cross-component architectural decisions.

## Decision

### 1. Three severity-split sinks with line-date retention (`v5logd`)

`v5logd` splits accepted `v5.log.v1` records across three generation-rotated
files instead of a single rolling stream: `messages.log` (every level, bounded
by size alone), `important.log` (`warn` and `error` only) and `critical.log`
(`alert`, `crit`, `fatal` — every daemon crash, kernel crash and unclean
boot). Expiration in `important.log` and `critical.log` is evaluated against
each record's own UTC `ts` field rather than file mtime; lines written before
the clock steps (1970) inherit the age of the first real-date record that
follows them in the same file, and are kept if none exists yet. Bounds and
day counts are owned by [logging.md](../../reference/logging.md).

### 2. Continuous `/dev/kmsg` following with crash-signature context (`v5logd --kmsg`)

`v5logd` follows `/dev/kmsg` non-blockingly when given `--kmsg PATH` by its
service manifest or by [S05v5logd](../../../rootfs/etc/rc.d/S05v5logd), preserving
[ADR-0018](../../adr/0018-health-plane.md) rule 4's explicit grant pattern:

- Kernel levels `0..2` map to `crit`, `3` to `error`, `4` to `warn`, and
  `5..7` are dropped by default; userspace writes carry `LOG_USER` (`8..15`),
  which the parser masks to `0..7` so userspace `<3>` diagnostics are kept as
  `error` rather than discarded as malformed.
- A line matching a kernel crash signature opens a bounded `crit` capture
  window (`"ctx":true`, up to 200 lines until `---[ end` plus four trailing
  lines for multi-task hung-task dumps) so level-7 register dumps and call
  traces survive without recording ordinary debug noise.
- Output is rate-limited to 300 kept lines/s (emitting a `warn` summary on
  suppression and counting ring wraps as `kmsg_overrun`).
- A forward-only `dmesg.cursor` (`<boot id> <seq>`) in the `dmesg` storage
  class hands the ring across the `S05v5logd` bootstrap-to-managed handover and
  across `v5logd` restarts without gaps or duplicate lines (including
  continuation lines of covered multi-line records); `kmsg_skipped` reports
  covered records in `V5 STATS`, and an unreadable or mismatched cursor emits a
  `warn` line instead of silently replaying.

### 3. Crash naming and semantic levelling at the lifecycle owner (`v5super`)

`v5super` remains strictly lifecycle-only ([ADR-0005](../../adr/0005-service-supervisor.md))
and never judges service health, but translates `waitpid` status and the
unit's target state into named signals and log levels (`crit` for a signal
death while wanted, `error` for non-zero exit, `warn` for an unexpected zero
exit, `info` for a requested stop or clean oneshot). Child stdout/stderr lines
forwarded over `V5 STREAM` are levelled by keyword (`v5_log_text_level`) with
explicit exemptions for zero-error counters (`failed=0`, `fail 0`) and normal
SSH pre-auth closes (`exit before auth`). A `v5super` respawn inside the same
boot is detected and logged at `crit` by the instance that replaces it.

### 4. Orderly shutdown marker and boot-ending classification (`inittab`, `v5shutdown`, `S05v5logd`)

`inittab ::shutdown` invokes [v5shutdown](../../../rootfs/etc/init.d/v5shutdown)
to atomically write `/data/v5/run/reboot.requested` before unmounting
filesystems. At the next boot, [S05v5logd](../../../rootfs/etc/rc.d/S05v5logd)
mounts `pstore`, archives any new records once (verified by content before
releasing the kernel zone), and classifies how the previous boot ended in
strict priority order:

1. Newly archived kernel panic record -> `crit` (and each archived record is
   logged by kind).
2. `/data/v5/run/reboot.requested` -> `info` (orderly shutdown requested).
3. Update chain pending job for this slot (`mode=ab-apply`, `apply`,
   `rollback`) -> `info`.
4. Update chain pending job for another slot -> `crit` (trial returned by
   itself).
5. Staged reset-key request (`v5reset.requested`, performed by `S08`) -> `info`.
6. None of the above -> `crit` (unclean stop: panic, reset, power cut, or
   forced reboot).

Known boundary: reboots triggered directly via `reboot()` in the GUI
(`v5webd`) or `reboot -f` over SSH bypass BusyBox `init`, leave no marker, and
intentionally read as unclean at the next boot.

### 5. Unidirectional crash intake to the health ledger (`/run/v5/incidents.intake`)

Amends [ADR-0018](../../adr/0018-health-plane.md) rules 4 and 7:

- `v5super`, `v5logd` and `S05v5logd` append one six-field TSV line per crash
  event to `/run/v5/incidents.intake` (`v5_incident_intake` or `printf`).
- `v5health` remains the sole writer of `incidents.tsv` and reads only the
  intake path explicitly handed to it by `--intake PATH` in its service
  manifest (preserving rule 4).
- `v5health` claims the intake file via atomic rename, parses and drains it at
  startup and each cycle, applies per-component rate limiting matching the
  check table, and records malformed lines as a `SEV3 system intake` row
  ([health-plane.md](../reference/health-plane.md)).

### 6. Dedicated storage classes for the sinks and cursor (`configs/storage/classes.tsv`)

The three sink streams (`messages`, `important`, `critical`) are promoted to
independent storage classes evaluated before `logs`, keeping `v5disk`'s
single-owner eviction mechanism ([ADR-0017](../../adr/0017-storage-budget.md)) intact.
`critical` carries `evict_order 0` so crash records never yield to the space
reserve (R1.6), while `dmesg.cursor` sits in the `dmesg` class rather than
`logs`. `v5disk`'s class-table capacity (`storage_core.h`) is raised (16 -> 24
rows) and refuses any table it cannot load in full instead of silently
truncating trailing classes.

## Consequences

- **Durable soak forensics without a kernel rebuild.** Daemon signal deaths,
  `v5super` respawns, level-7 kernel oops traces, pstore archives and unclean
  boots all survive normal rolling log turnover and appear in both
  `critical.log` and `incidents.tsv`.
- **Existing plane boundaries stay intact.** `v5super` still never judges
  health, `v5health` remains the single writer of `incidents.tsv`, and
  `v5disk` keeps one table-driven deletion mechanism.
- **Bounded edge cases are explicit.** A `v5logd` crash mid-capture window
  loses the remainder of that window; a crash between lines of one multi-line
  `/dev/kmsg` record can repeat already-kept lines on restart; a boot that
  dies after `v5shutdown` writes its marker and before `S05v5logd` consumes it
  causes the subsequent boot to read "requested".
- **Storage budget headroom narrows by design.** Separating `messages` (14 MiB),
  `important` (64 MiB) and `critical` (16 MiB) adds 94 MiB to the sum in
  [classes.tsv](../../../configs/storage/classes.tsv), remaining inside the `/data/v5`
  ceiling enforced by `storagecheck.py`.

## Alternatives

- **Enlarge `messages.log` or rely on `logrotate` / file mtime.** Rejected: an
  info or warning storm still evicts crash lines, and file mtime fails
  whenever records are written before NTP sync (1970 mtime).
- **Poll `dmesg` periodically or rebuild the kernel for `CONFIG_MESSAGE_LOGLEVEL_DEFAULT`.**
  Rejected: polling misses crashes inside a 12-minute wrap window and duplicates
  lines; changing the kernel profile triggers a new kernel generation
  ([ADR-0041](../../adr/0041-g18-one-field-profile.md)) for something userspace context
  capture solves cleanly.
- **Let `v5super`, `v5logd` and `S05v5logd` append directly to `incidents.tsv`,
  or add an IPC push protocol to `v5health`.** Rejected: concurrent writers
  break `v5health`'s single-writer retention/coalescing invariants
  ([ADR-0018](../../adr/0018-health-plane.md) rule 7), while a socket requires `v5health`
  to be up during `S05v5logd` early boot. Rename-to-claim over a tmpfs file is
  lock-free, works from shell scripts at `S05`, and needs no daemon readiness.
- **Keep the sink files in the `logs` class with a larger cap.** Rejected: any
  shared glob puts pre-NTP `important.log` and `critical.log` at the front of
  oldest-first eviction behind newer modem logs.
- **Decode vendor `boot.reason=` kernel command-line tokens.** Rejected: the
  board's vendor bootloader codes are undocumented in this repository, so
  judging shutdown cause from explicit V5 state (`pstore`, `v5shutdown`,
  `v5update`, `v5reset`) is deterministic and testable.

## What this ADR does not decide

- Kernel changes (`CONFIG_COREDUMP`, ramoops zone sizing, or
  `CONFIG_MESSAGE_LOGLEVEL_DEFAULT`) — deferred to a future kernel generation
  ([ADR-0041](../../adr/0041-g18-one-field-profile.md)).
- Emitting an orderly-shutdown marker from `v5webd` `reboot()` or operator
  `reboot -f`.
- Remote log forwarding, on-disk compression, or full-text search.
- The 30-day soak growth/retention measurement (R4.2), which stays open.

## Evidence

- Read-only baseline on the box before the round:
  (local workstation capture) and
  (local workstation capture).
- Five builds, five deploys, cursor experiments and final end-to-end
  verification on `5.0.0-alpha.44.dev.5` (slot b, injected `SIGSEGV` into
  `v5hwmon` and userspace `<3>` `/dev/kmsg` record):
  (local workstation capture).
- Host contracts and unit suites:
  [p2_unit.c](../../../tests/unit/c/p2_unit.c),
  [test_v5disk.c](../../../tests/unit/c/test_v5disk.c),
  [test_p2_services.py](../../../tests/unit/test_p2_services.py),
  [p2_scenarios.py](../../../tests/unit/p2_scenarios.py),
  [test_pstore_archive.py](../../../tests/unit/test_pstore_archive.py),
  [test_shutdown_marker.py](../../../tests/unit/test_shutdown_marker.py).
