# ADR-0005: Service supervision without procd in the P2 skeleton

Status: **accepted 2026-11-09** (Lead signature). Signed off after host
verification and the P2 device-acceptance plan; device results are recorded in
[the P2 investigation](../investigations/p2-service-plane.md).

> V6 applicability: V5 userspace only - historical for V6; `v5super` exists because V5 has no procd, and V6's lifecycle owner is procd.

## Context

[The architecture](../architecture.md) names procd as the process-lifecycle
owner and treats a shell watchdog as forbidden. P1 shipped a BusyBox-init
rootfs whose `inittab` respawns `v5logd` and `v5state` directly; there is no
procd, no ubus, and no hotplug in the image, and [ADR-0002](../archive/adr/0002-openwrt-mt6990-base.md)
still leaves the procd capability spike open.

P2 needs a lifecycle owner now, because its acceptance criteria are measured in
time: a killed core service must come back within 5 s, `SIGHUP` must reload the
service list, and `v5health` must own the semantic judgment and restart budget
rather than a shell loop. Building procd is a package-baseline task with its own
budget; it also does not provide state, log, or health semantics, so P2 would
still need most of what it is asked to deliver.

## Decision

P2 ships a small supervisor, `v5super`, and keeps procd out of the image:

- one manifest per service in `/etc/v5/services/*.svc`; `v5super` starts,
  reaps, and respawns children with bounded exponential backoff
  (base 200 ms, cap 5000 ms, reset after `stable_ms` of uptime);
- `SIGHUP` reloads the manifest directory (add, remove, restart changed);
- a line-protocol control socket offers `STATUS`, `START`, `STOP`, `RESTART`,
  `RELOAD`; `v5ctl` and `v5health` are its only clients;
- children receive `PR_SET_PDEATHSIG(SIGTERM)`, so a supervisor crash cannot
  leave orphan instances behind; the replacement supervisor owns a clean set;
- exactly one start path exists in an image: either the `inittab` respawn of
  `v5super` (recommended) or the `rc.d` pair `S05v5logd` + `S06v5super`.
  Installing both would create duplicate instances, which `v5health` reports as
  a fault by design;
- `v5health` owns semantic health (L1/L2/L3), the restart budget, and the
  incident ledger. `v5super` never decides that a service is unhealthy; it only
  keeps it running.

procd is deferred, not replaced: it remains the P2.2 spike candidate, and the
migration is a translation of the same manifest keys (name, exec, args,
respawn policy, backoff, stop timeout) into procd service stanzas, with
`v5health` unchanged because it judges processes and state, not init.

## Consequences

- The image carries one small C supervisor instead of procd + ubus + hotplug.
  There is no ubus API, no hotplug event bus, and no procd watchdog yet.
- Every supervised service must be described by a manifest; a service that is
  not in `/etc/v5/services` is not started and is not judged.
- A supervisor crash restarts the whole supervised set. This is deliberate: an
  orphaned instance plus a fresh one is the duplicate fault the judgment laws
  exist to prevent, and a bounded restart is observable in `state.json`.
- procd adoption later is a contained change: replace `v5super`'s start path,
  translate manifests, keep `v5health`, `v5state`, and `v5logd` unchanged.
- This ADR must not be read as "procd works". It does not claim procd
  features, only a skeleton lifecycle owner.
- **A service is isolated from the supervisor's console** (amendment
  2026-11-22, audit A5). The child setsid's, chdir's to `/`, sets umask 022 and
  points stdio at `/dev/null`; before this it kept the supervisor's fds, which
  under BusyBox init are the serial console - a daemon that forgot to redirect
  wrote management traffic into the recovery channel (`dnsmasq.svc`'s own note
  says so). Logging is the log socket's job, not stdio's. Not done, and
  deliberately: uid drop, rlimits and cgroup accounting - the image's services
  are root by design today, and a uid policy is a separate decision with its
  own file-ownership consequences.
- **A restart is a request to stop, and a unit may take its process group
  with it** (amendment 2026-11-26). `RESTART`, and the restart a changed
  manifest gets on `SIGHUP`, used to set the state `STOPPING` themselves and
  so skipped the branch of `plan()` that queues SIGTERM: every restart ever
  asked for was the deadline's SIGKILL, for every unit. The request now
  leaves the unit `RUNNING` with `want_running = 0` and `plan()` does the
  stopping. Beside it, a manifest key `kill_group = 1` - dnsmasq is the one
  shipped unit that sets it - makes a SIGKILL, an exit or the supervisor's
  own stop reach the unit's whole process group (the supervisor puts each
  unit in a group of its own), so a unit that forks workers which keep its
  argv cannot leave them behind holding its sockets. Off by default: what a
  unit's children are for stays the unit's own business until it says so
  ([dnsmasq-workers](../investigations/dnsmasq-workers.md)).

## Alternatives

- **procd in P2.** Rejected for this phase: the package baseline and ubus
  integration are not built, the P2.2 spike is not funded, and procd does not
  replace the state/log/health work P2 must deliver anyway.
- **Shell start scripts plus a cron/watchdog loop.** Rejected by the
  architecture rule and by the judgment discipline: pid-file and pattern-scan
  liveness checks are exactly the false-positive source the rules forbid.
- **runit or s6.** Rejected as a third-party lifecycle dependency with its own
  packaging, license, and migration story; procd remains the planned target.
