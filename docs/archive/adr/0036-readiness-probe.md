# ADR-0036: readiness is a probe; `depends` is a real gate
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0036-readiness-probe.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-21** (Lead; remediates audit A1).

## Context

The supervisor's `RUNNING` means "fork() returned" (`v5_super_on_spawned`,
`v5super_core.c:225-239`), and the dependency gate trusts it: a service
listed in another's `depends =` starts once the target *process exists*,
not once it can serve anyone. The manifest format has carried
`probe = socket:/path` since it was written and validates it precisely
(`v5manifest.c:207-216`, `v5_service_is_socket_probe`), but no supervisor
code path ever read it - the helper had test callers only. The
services README itself points socket liveness at the registry's
`bus.snapshot` row, i.e. observation after the fact.

This was not theoretical. On 2026-11-19 a drill watched `uplink.login`
read unknown for 420 seconds because one-shot publishers started before
`v5state` could take their facts (`src/common/v5ipc.h:23-28`). Exactly one
producer adopted the compensation the IPC layer offers
(`v5_state_push_when_ready`, `v5uplink.c:913`); every other push is
fire-and-forget. **Every `depends =` in every manifest was a false
guarantee**, and correctness rested on each author remembering a
compensation pattern.

## Decision

1. **A process state and a readiness state are different facts.** The
   lifecycle enum keeps its meaning (`RUNNING` = the child exists and has
   not exited). A separate `ready` flag says whether the service can serve:
   a service with no probe is ready the moment it is spawned (today's
   behaviour, unchanged); a service with `probe = socket:PATH` is ready
   when `PATH` **accepts a connection** - a connect, not a `stat`: a stale
   socket file with no listener answers `ECONNREFUSED`, and that must not
   read ready.
2. **`depends` gates on readiness.** `deps_ready()` requires the target to
   be `RUNNING` **and** `ready`. A dependent no longer starts beside a
   dependency's half-initialised state; it starts beside a socket that
   answers.
3. **The wait is bounded, and the bound fails open with evidence.** While a
   probe is pending the supervisor tests it on its existing wake cadence
   (<= 200 ms). At `V5_PROBE_TIMEOUT_MS` (10 s) the service is released as
   ready-anyway with a WARN log and `probe_released` set: one broken daemon
   may not deadlock the boot, and the failure is said out loud instead of
   hidden behind a start order. Fail-closed forever was rejected because
   the supervisor also starts the services a broken box needs to be
   *repaired* (its own management channel included).
4. **Readiness is observable.** The status JSON and the `services.<name>.ready`
   fact carry it (0/1), so a `depends` that had to be released is visible
   from the bus, not only the log.
5. **The manifests say what they mean.** Every daemon that pushes facts to
   `v5state` declares `depends = v5state` - the probe makes that a real
   gate now. This is the publisher-side half of the 2026-11-19 incident;
   `v5_state_push_when_ready` stays as the compensation for publishers
   that run outside the supervisor (rcS one-shots), unchanged this round.

## Alternatives

- **Fail-closed forever**: a service whose socket never appears would block
  every dependent for the whole boot, including the recovery channel.
- **Derive the probe from the args** (scan for socket paths): magic that
  guesses; the manifest key exists because the contract should be written.
- **Flip `v5_state_push_when_ready` to the default instead**: addresses the
  incident class at the IPC layer but keeps `depends` a lie for every other
  resource (a service's first *accept* is not its first *push*, and the next
  resource class would bring the bug back). The two are complements; the
  probe is the general gate.

## Consequences

- A service with a probe now has a visible starting window (forked but not
  ready). Its dependents start later than before - up to 10 s later if it
  is broken. The boot log names both the ready transition and the timeout.
- The supervisor's core gains no socket code: `v5super_core.c` exposes
  `v5_super_probe_pending` / `v5_super_on_probe` (host-testable), and the
  main loop does the connect. Existing lifecycle semantics, backoff,
  restart budget and the takeover path are untouched.
- `probe = socket:` remains opt-in per manifest. A service that declares
  none keeps "ready at fork" - honest, because the manifest did not claim
  more.
