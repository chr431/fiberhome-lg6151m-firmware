# V5 service manifests

One `*.svc` file per supervised service. The supervisor (v5super) reads this
directory at start and on SIGHUP; the health plane does not read it at run
time any more - each manifest must have a row in `configs/health/checks.tsv`,
and `healthcheck.py` fails the build when one is missing (ADR-0018).

Format: `key = value` lines, `#` starts a comment. Unknown keys are an error
for that file only: the other services still load, and the failure is logged.

| Key | Meaning |
|---|---|
| `name` | unique service name, `[a-z0-9_.-]` |
| `exec` | absolute executable path (argv[0]) |
| `args` | whitespace-separated arguments |
| `respawn` | `always` (default), `on-failure`, `never` |
| `backoff_base_ms` / `backoff_max_ms` | bounded exponential respawn delay (default 200 / 5000) |
| `stable_ms` | uptime that resets the backoff sequence (default 20000) |
| `stop_timeout_ms` | SIGTERM to SIGKILL budget (default 3000) |
| `restart_budget` / `budget_window_s` | **not keys**: the parser refuses them (a manifest naming one fails to load). The plane's restart budget is the check registry row's `verb_budget` |
| `probe` | `socket:/path`: the service is READY when the path accepts a connection (ADR-0036); without a probe it is ready at fork |
| `depends` | comma-separated names that must be ready first (running **and** ready; ADR-0036) |
| `required` | `1` (default); the registry's `sev` column now decides severity |
| `kill_group` | `0` (default). `1`: when this unit is killed, dies, or the supervisor stops, its whole process group goes with it. For a unit that forks workers which keep its argv (`dnsmasq` is the one shipped unit that does). SIGTERM is still sent to the unit alone, so it can shut its own workers down in order |

Identity is exact argv equality over a full `/proc` scan. A process whose
arguments merely mention a service path is not that service. A process an
instance forked **is** that service - a fork keeps the argv - but it is the
instance's worker, not a second instance, and the health plane counts
instances: a match whose parent is also a match is a worker
([lg_proc.h](../../../src/common/lg_proc.h), `lg_proc_classify`).

Readiness is bounded: a probe unanswered after 10 s releases the
dependents anyway with a WARN log and `probe_released`, because one
broken daemon may not deadlock the boot (ADR-0036 rule 3). The status
JSON and the `services.<name>.ready` fact carry the state.

## Parser limits (hard)

A manifest value must be shorter than `LG_PATH_MAX` (128 bytes): the parser
rejects the whole file with "key or value too long" and the service is skipped
while the supervisor keeps running the rest. The limit applies to the complete
`args` value, to every single argument token, and to `exec`, `probe` and
`depends` values.

Keep `args` short by relying on daemon defaults and listing only non-default
tuning (for example `args = --incident-file /data/v5/incidents.tsv`). The v2
image failed exactly here: `v5health.svc` had a 302-character `args` line and
the service never started. `tests/unit` parses every shipped `.svc` with the
real parser and fails the build on any value that would be refused.

The number of manifests is a fixed bound too (`LG_MANIFEST_MAX_SERVICES` in
`src/common/lg_manifest.h`, 20 since 2026-11-18): the supervisor's arrays are
sized once, and a directory over the bound makes `v5_manifest_load` refuse the
whole directory with "too many services". The C suite compares the real
directory's file count with what the parser loaded, so adding a twenty-first
manifest fails the build instead of the boot.
