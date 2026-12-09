# P2 service plane: supervisor, state, logs, health, config

This is the P2 skeleton investigation. It records what was built, what was
measured on the host, what is deliberately unfinished, and how the device
acceptance run validates the same contracts on the night image. The design
decision behind the supervisor is [ADR-0005](../adr/0005-service-supervisor.md);
the reliability targets are in [the reliability contract](../reference/reliability.md).

## Question

Can the V5 service plane be implemented from source, without procd, such that
the P2 acceptance criteria are measurable before the device run:

1. a killed core service is respawned within 5 s;
2. state is published atomically with a generation and a freshness timestamp,
   and `SET` to published latency is <= 1 s;
3. `v5health` detects a stopped service within 1 s using the full process set,
   exact argv tokens, and self/ancestor exclusion;
4. a full-disk condition produces an alert within 2 s without losing the log
   cursor;
5. configuration can be written atomically, backed up, and restored after
   corruption;
6. operators get `status/restart/logs/config/diag` without any pattern-scan
   process lookup.

## Method

Everything ran on the host, no device access:

- host build of the same sources used for the target
  (`tests/unit/p2_host_build.sh`, gcc, Linux under WSL2);
- 157 C unit checks (`tests/unit/c/p2_unit.c`) over the pure logic: JSON,
  manifest parsing, argv identity, backoff, log framing, state schema and
  migration, health judgment and budget, config migration;
- 14 Python tests (`tests/unit/test_p2_services.py`) that build the binaries,
  run the C suite, drive the real daemons through Unix sockets, and assert the
  measured contracts; the report is written to
  (local workstation capture);
- cross-compile and binary inventory via `tools/build/build_services.sh`
  (aarch64 musl static-pie, pinned musl-cross toolchain);
- an install-mode test (`tests/unit/p2_install_check.sh`) that proves a staged
  rootfs tree has exactly one start path.

## Evidence

### Measured contracts (host, WSL2 Linux 6.18, 2026-11-09)

| Contract | Limit | Measured | Notes |
|---|---:|---:|---|
| kill -9 respawn, supervised child | <= 5000 ms | 217 ms | base backoff 200 ms; worst case is the capped 5000 ms crash-loop delay |
| supervisor crash -> healthy set | <= 5000 ms | 26 ms host | excludes init respawn; device value adds the init delay |
| children outliving supervisor | 0 | 0 | `PR_SET_PDEATHSIG(SIGTERM)`; duplicate count 0 after replacement |
| `SET` -> state.json publish | <= 1000 ms | 41 ms | coalescing interval 50 ms; file appears with new generation |
| health detect stopped service | <= 1000 ms | 243 ms | probe interval 250 ms in the test, 400 ms in the device manifest |
| disk watermark alert | <= 2000 ms | 21 ms | first check at start, then a 1 s watchdog independent of traffic |
| log rotation bound | <= max_bytes + 1 line | 2184 B current / 4056 B rotated | max 4096 B, keep 2, 120 JSON lines written |
| config restore after corruption | must succeed | ok | newest valid backup restored; corrupt file refused, not merged |

The device run repeats the timing measurements on the target hardware; the host
numbers prove the code paths, not the target's scheduling.

### Implemented modules

| Path | Role |
|---|---|
| `src/common/v5util.c` | atomic write, monotonic clock, file/dir helpers |
| `src/common/v5json.c` | bounded JSON writer and parser (depth 24) |
| `src/common/v5ipc.c` | line protocol client/server, best-effort state and log push |
| `src/common/v5proc.c` | exact argv identity, full `/proc` scan, self/ancestor exclusion |
| `src/common/v5manifest.c` | `.svc` parser, strict per-file failures |
| `src/common/v5backoff.c` | bounded exponential respawn backoff |
| `src/v5super` | lifecycle: start, reap, backoff, SIGHUP reload, control socket |
| `src/v5state` | schema v1, atomic publish, socket protocol, migration, latency fields |
| `src/v5logd` | JSON lines, bounded rotation, watermark guard, post-write check, alert path |
| `src/v5health` | L1/L2/L3 probes, judgment laws, restart budget, incident ledger |
| `src/v5cfg` | versioned JSON envelope, atomic write, backup/restore, migration |
| `src/v5ctl` | status, restart/start/stop, logs, health, config, diag, logline |

### State schema v1

One writer, atomic rename, generation continuity across restarts, and a
compatibility map for P1 readers:

    {"schema":"v5.state.v1","boot_id":"...","generation":42,"ts":"...",
     "ts_ms":1794155919146,"updated_at":"...","publish_us":3000,
     "facts":{"services.v5state.state":"running", ...},
     "services":{"v5state":{"state":"running","pid":812,...}},
     "network":{},"wifi":{},"modem":{},"health":{"overall":"ok",...}}

- sections are `services`, `network`, `wifi`, `modem`, `health`; a dotted key
  under a section becomes a nested object, and `facts` keeps the flat P1 map;
- protocol: `PING`, `GET`, `SET`, `DEL`, `DUMP`, `STATE`, `STATS`,
  `PUBLISH`, `QUIT`; P1 semantics (`SET key=value`, `DUMP`, `DEL`) are kept;
- migration: a P1 file (facts only) loads, keeps its values, and continues the
  generation (41 -> 42 verified);
- latency: `ts_ms` is the publish time, `publish_us` the previous publish
  duration, and `state_events.tsv` records generation/publish facts without
  values (a value may be a secret);
- writers coalesce publishes (`--publish-interval-ms`, default 50) and
  republish on a heartbeat so readers can judge freshness.

### Log, health, config

- `v5logd` writes one JSON object per line; plain payloads are wrapped in an
  envelope, valid JSON objects pass through. It keeps `bad_writes` and
  `alerts` counters, rotates before exceeding `--max-bytes`, refuses writes
  below `--min-free`, and on a low-disk condition writes an alert record to
  `/run/v5/logd_alert.json` and pushes `health.logd_disk` facts inside the
  2 s alert deadline. In-band commands are `V5 PING`, `V5 STATS`, `V5 QUIT` so
  a log payload can never be mistaken for a command.
- `v5health` probes: L1 exact-argv process count over the full `/proc` set
  (1 = ok, 0 = down, >1 = duplicate; observer and ancestors excluded),
  L2 state freshness plus socket liveness, L3 per-service socket probes and the
  disk watermark. It owns the restart budget (default 5 per 300 s per service)
  and appends transitions to an incident ledger; when the budget is exhausted
  it stops asking the supervisor and records `restart_budget_exhausted`.
- `v5cfg` stores `{"schema":"v5.cfg.v1","version":1,"data":{...}}`, writes
  atomically, keeps the newest three `<file>.bak.<epoch>` copies, migrates a
  legacy bare object, refuses a corrupt file, and restores the newest valid
  backup. The file being replaced by a restore is preserved as
  `<file>.pre-restore`, outside the backup rotation, so a repeated restore is
  stable rather than bouncing between two historical states.
- `v5ctl` reads sockets and `/proc` only: `status`, `restart|start|stop`,
  `logs` (tail/filter/stats), `health`, `config`, `diag`, `logline`. It never
  uses a pattern-scan process lookup; the governance test fails the build if
  the token reappears in source or rootfs scripts.

### Boot integration and install path

- Manifests: `rootfs/etc/v5/services/v5logd.svc`, `v5state.svc`,
  `v5health.svc`; the format is documented in
  `rootfs/etc/v5/services/README.md`.
- Proposed `inittab`: remove `::respawn:/usr/sbin/v5logd` and
  `::respawn:/usr/sbin/v5state`, add `::respawn:/usr/sbin/v5super`.
  Keeping the old lines while `v5super` runs would start two instances of each
  daemon; duplicate instances are a health fault, not a benign race.
- `install.sh` (work artifact) stages the six binaries, manifests, config
  defaults/schema, and helper scripts into a rootfs tree. It enforces exactly
  one start mode: `--inittab` activates the proposal and removes the `rc.d`
  pair; without it, `rc.d` scripts are installed and the target inittab must
  not contain the P1 direct respawn lines (it fails closed otherwise). `rcS`
  and `S98v5boot` are never modified.

### Manifest parser limit (v2 boot incident)

`v5manifest` stores every value in a `V5_PATH_MAX` (128-byte) field and
rejects a file whose value does not fit, with "key or value too long". The
rejection is per file: the supervisor keeps running the other services, so the
symptom is a silently missing service, not a boot failure.

The v2 image hit exactly this. `v5health.svc` carried a 302-character `args`
line spelling out every path and threshold; the parser refused the file,
`v5super` reported `services=2` (only `v5logd` and `v5state`), `v5health` never
started, and `/run/v5/health.json` was absent. The fix keeps manifests short by
relying on daemon defaults and listing only non-default tuning:

    v5logd   args = --min-free 64M --max-bytes 1M --keep 3
    v5state  args = --publish-interval-ms 50 --heartbeat-ms 5000
    v5health args = --incident-file /data/v5/incidents.tsv

Constraints to respect for every future service manifest:

- the complete `args` value, each argument token, and `exec`, `probe` and
  `depends` values must all be shorter than 128 bytes;
- v2 shipped with no test that parsed the real manifests; `tests/unit` now
  parses every `rootfs/etc/v5/services/*.svc` with the real parser (C) and
  re-checks the limits from the files themselves (Python), so a skipped
  service fails the build instead of the boot;
- raising the limit is `V5_PATH_MAX` arithmetic in shared code and needs a
  rebuild; it is deferred to the P2.1 hardening pass and is not part of the
  frozen image.

### Binaries (cross-compiled, aarch64 musl static-pie)

| Binary | Bytes | SHA-256 |
|---|---:|---|
| `v5state` | 237168 | `66971e9ce9c29358be3a49097469c935385befe9797e09f03ef5d093a6f51e64` |
| `v5logd` | 233104 | `064c08e85ea4643159524bf0913a4bcd68f3ab82cc5002ae0fd9281630f90300` |
| `v5super` | 237792 | `5a74aa6a24c691e8fa2ae4f2506e38257fbea78c91072ca30778097dca46e988` |
| `v5health` | 232680 | `29af12d1572003e0185ca9a350f5c99f8d69f50106bf456bcd5aa7a47679c76f` |
| `v5cfg` | 233704 | `09b3648398226cbd889a26fc2bb9325640b8d6f04711090a111c1c4752717a76` |
| `v5ctl` | 242224 | `0bcbf54923e9e790acfaf23562e664f73d9651e0713bce5a81dcb9e15b422a61` |

Each binary is under the 300 KB target and linked without a dynamic loader.
They are unstripped on purpose for the skeleton; `-s` is a packaging decision
for the release image.

## Device acceptance plan (S01/S02)

Two devctl command files live in the work directory:
`_local/work/p2-core/p2-s01-readonly.cmds` (observation only; no redirection)
and `_local/work/p2-core/p2-s02-mutate.cmds` (kill and measure; needs the
session token). S02 emits machine-readable markers:

| Marker | Meaning | Expected |
|---|---|---|
| `P2-GEN-BEFORE generation=N` | state generation before kills | integer |
| `P2-RESPAWN svc=v5health ... ms=X` | supervisor respawn | 150 <= X <= 5000 |
| `P2-RESPAWN svc=v5state ... ms=X` | supervisor respawn | 150 <= X <= 5000 |
| `P2-RESPAWN svc=v5logd ... ms=X` | supervisor respawn | 150 <= X <= 5000 |
| `P2-RESPAWN svc=v5super ... ms=X` | init respawn plus children | X <= 5000 |
| `P2-GEN-AFTER generation=N` | state generation after kills | N > before |
| `v5ctl status` | final service table | three services `running`, one pid each |
| `v5ctl diag` | exact-argv scan | rc 0, each service `MATCHES 1` |
| `v5ctl health` | semantic snapshot | `overall: ok` after recovery (degraded is a finding) |
| `v5ctl logs --stats` | log sink counters | `bad_writes:0`, free space above watermark |
| `v5ctl logline ...` + `v5ctl logs -n 3` | JSON line round trip | new `src:v5ctl` line visible |
| `cat /run/v5/incidents.tsv` | ledger | readable; entries only if a fault was observed |

Rotation itself is verified host-side (120 lines, bounded file plus
`messages.log.1`) rather than on the device, so the device run does not write
megabytes over the console.

## Skeleton versus complete

The S01/S02 matrices above are the acceptance **plan**. On the night window the
flown image was v2, which carries the long `v5health.svc` args line described in
[the manifest parser incident](#manifest-parser-limit-v2-boot-incident): the
supervisor initially started only `v5logd` and `v5state` (`services=2`) and no
`health.json` was produced. The corrected v3 image is host-validated but was not
flown because the serial link lost bytes on the 6 MB transfer; see
the night-window report (pre-beta archive).

A later runtime experiment (same v2 image, no flash) DID demonstrate three
supervised services: the three corrected `.svc` files were written to
`/data/v5/services`, `mount --bind` overlaid them on the read-only
`/etc/v5/services`, and SIGHUP on the existing `v5super` reloaded them.
`v5ctl diag` reported `MATCHES 1 / ok` for v5logd, v5state and v5health,
`/run/v5/health.json` (schema `v5.health.v1`) existed, `logs --stats` showed
`bad_writes:0`, and a `kill -9` of v5state was followed by a supervised
respawn. The overlay was then umounted and the two-service state restored;
see the night-window report (pre-beta archive).

That same run exposed an open defect: v5health repeatedly judged itself
`critical` and consumed its restart budget while `diag` stayed `ok` and the
process was always alive with a fresh PID. Its own L2/L3 probe appears to judge
the observer before its state settles (self-referential readiness race). A
startup grace or exclusion of the observer's unsettled state is required before
the health gate can be called green; do not claim `overall ok` from this run.

| Area | Skeleton now | Complete means |
|---|---|---|
| Lifecycle | manifest supervisor, backoff, SIGHUP, control socket | procd decision or a reviewed v5super hardening (watchdog, dependency ordering, adopt-on-restart) |
| State | schema v1, sections, migration, generation, latency fields | schema v2 review, consumer contract, persistence policy outside tmpfs |
| Logs | JSON lines, rotation, watermark, 2 s alert, counters | log-level policy, per-service routing, cursor for consumers |
| Health | L1/L2/L3, judgment laws, budget, ledger | per-service L3 probes beyond socket PING, alert delivery, soak evidence |
| Config | envelope, atomic write, backup/restore, legacy migration | schema enforcement (the P2 schema file is informational), per-service config ownership |
| Security | sockets 0660 root, no auth | group/owner model, client authentication, audit |
| Scope | three services (logd/state/health) | P3/P4/P5 services added through the same manifests |

No procd capability is claimed anywhere in this work. The image runs
`v5super`, and ADR-0005 is the record of that choice.

## Conclusion

The P2 skeleton meets its host-measurable contracts: respawn 217 ms against a
5 s limit, state publish 41 ms against 1 s, health detection 243 ms against
1 s, disk alert 21 ms against 2 s, and a supervisor crash that leaves no
orphans and no duplicates. The judgment laws are enforced by construction
(full `/proc` scan, exact argv, self/ancestor exclusion) and covered by unit
and integration tests. Boot integration is staged but not activated: the
proposed `inittab` and `install.sh --inittab` are the single reviewed path,
and `rcS`/`S98v5boot` stay untouched.

## Open items

1. Lead signature on ADR-0005 and the `inittab` change; then image v2 carries
   the proposal and the device run executes S01/S02.
2. Target-hardware numbers for the same contracts (host numbers are not a
   substitute); record them in this document after the night window.
3. procd capability spike (P2.2): if procd is adopted, translate manifests and
   retire `v5super`; `v5health` stays.
4. Restart-budget and alert-delivery policy for services beyond the initial
   three, and a consumer contract for `state.json` schema v2.
5. Config schema enforcement in `v5cfg` (today only JSON and version are
   validated) and an owner/group model for the sockets.
6. Manifest parser hardening: raise or replace the 128-byte value cap in
   `V5_PATH_MAX` so long `args` lines cannot silently drop a service, and make
   a rejected manifest a health-visible fault instead of a quiet omission.
   Both need a rebuild, so they are out of scope for the frozen image.
