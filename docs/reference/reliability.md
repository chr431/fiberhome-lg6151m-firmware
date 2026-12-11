# V5 Reliability Contract

> This document is the **acceptance contract**. The Lead splits tasks and
> reviews deliverables against it.
> Every change must map to a requirement here; every completion claim must
> carry device-side evidence.
> Precedence of criteria: **measured evidence > design doc > verbal claim**.
> Never substitute "should" or "in theory".

## 0. Terms and General Principles

- **Device**: LG6151M (see [access.md](../access.md) for the access contract).
- **Firmware**: V5 root filesystem plus state, logs, configuration, and services under `/data/v5/`.
- **Incident**: any event that causes or may cause service unavailability or degradation.
- **Evidence**: persistent, auditable, machine-readable records on the device (`tsv`/`log`), not screenshots or prose.
- **Honesty first**: prefer showing "unknown/stale" over a false green.
- **False-state drill**: every criterion change must include a live fault-injection record ("inject fault -> criterion turns red -> recover -> returns green"); a change without a drill record is incomplete (continuing `AVAILABILITY_DESIGN §8.4`).

## 1. Runtime Metrics -> Engineering Requirements

### M1 Incident Traceability
> Every reliability incident must be persisted in logs; severe incidents kept > 7 d, normal incidents/events > 1 d.

| ID | Requirement | Acceptance Evidence |
|---|---|---|
| R1.1 | Unified incident ledger `/data/v5/logs/incidents.tsv` (append-only, one line with `ts/severity/category/component/duration/evidence_ref/detail`), normalizing all sources: watchdog FAIL transitions, NE, KE/panic, boot anomalies, daemon restarts, netcfg repairs, planned/unplanned reboots, service outages (from M3) | File exists, stable schema, >= 5 source categories with real rows |
| R1.2 | Severity tiers: **SEV1** = KE/panic/NE/boot failure/service outage > 20 s; **SEV2** = daemon restart / outage 5–20 s / network repair storm; **SEV3** = degraded transition / normal event | Single-point tiering rule (one script function), every row has correct severity |
| R1.3 | Tiered retention: SEV1 >= **90 d**, SEV2 >= **30 d**, SEV3 >= **7 d** (all above the 7 d / 1 d contract floor); normal rotation must not break retention | `retention_audit` prints oldest age and row count per tier; SEV1 oldest age > 7 d passes |
| R1.4 | Provable and self-checked retention: `retention_audit` command on `tools/` or device outputs `oldest_age_days/rows/bytes` per tier and PASS/FAIL against contract thresholds | Report file + unit test |
| R1.5 | Pre-crash evidence preserved: panic/KE context (pstore/ramoops/core_meta/last N syslog lines) remains traceable after reboot; reboot cause classifiable (planned/unplanned/watchdog/power-loss) | Power-loss drill reads back last death cause |
| R1.6 | Disk guard: when `/data` free space drops below threshold, prune in order SEV3 -> SEV2 -> SEV1; **SEV1 is never auto-deleted**, and a self-protection event is logged to the ledger | Fill drill |

### M2 Monitoring Honesty
> GUI displays and device LEDs must reflect actual device state; when device state updates, indicator lag < 3 s.

| ID | Requirement | Acceptance Evidence |
|---|---|---|
| R2.1 | Single state source: all component states published via `/data/v5/run/state.json` (atomic rename write) + `state_events.tsv` (transition stream); GUI/LED/API all read it, no independent calculation | File exists; GUI and LED read same `version` |
| R2.2 | Transition detection latency: actual state change to detected <= **1 s** (detection latency and event source declared per [ADR-0018](../adr/0018-health-plane.md); criteria without an event source must declare polling interval and display `unknown`) (critical paths event-driven: netlink/uevent/inotify; non-critical <= 1 s poll). **Legacy 30 s watchdog + 10 min sampler does not qualify and must be refactored** | Each component declares detect mechanism and measured detect latency |
| R2.3 | GUI render lag: status element refresh <= **1 s** (legacy status 3 s / others 8 s do not qualify); page must show data freshness, and > 3 s stale must display "stale/unknown" instead of green | Lag audit p99 < 3 s |
| R2.4 | LED render lag <= **1 s**, with readback check after every GPIO write; LED state must be driven by `state.json` (LEDs never judge state independently) | Lag audit + readback check log |
| R2.5 | Lag audit: every transition records `t_change/t_detect/t_publish/t_render` into `lag_audit.tsv`; GUI reports its rendered `version` and local timestamp | Ledger + p50/p99 stats |
| R2.6 | Honesty tiers: criteria tagged L1/L2/L3; **L1-only components must never show green** (`sys.ssh` is a known blind spot requiring L2 or explicit yellow) | Component criteria table + drill |
| R2.7 | False-state drill: inject 20 real state changes (kill service / drop link / edit config); assert GUI and LEDs turn red/green within 3 s and record to ledger | Drill report |

> 2026-12-01 (Lead decision): each panel LED speaks only for its own criterion; no
> single LED carries `health.overall` (previously the WiFi LED was the sole
> fault beacon). Therefore R2.7's "LED changes within 3 s" applies only to the
> LED owning the injected change: bearer -> 4G/5G LED, uplink -> WAN LED, AP ->
> WiFi LED; changes without a dedicated LED (e.g., killing `v5webd`, disk full)
> are judged by the GUI and incident ledger. See [health-plane](../archive/reference/health-plane.md)
> panel policy and [hw-surface-bringup](../investigations/hw-surface-bringup.md)
> report 5.

### M3 Service Stability
> For devices connected via WiFi/Ethernet/RNDIS, firmware-induced outages: `< 5 s` < 5/day, `> 5 s` < 1/day, `> 20 s` < 1/7 d.
> Scheduled reboots and upstream ISP outages are excluded.

| ID | Requirement | Acceptance Evidence |
|---|---|---|
| R3.1 | **Definition**: client-side "service outage" = gateway reachability on that access path (one of ICMP->gateway / DNS query->gateway / TCP:80 / TCP:22, as applicable) fails >= 2 consecutive times at <= 1 s sampling (debounce, minimum detectable outage ~ 2 s). Duration = first failure to first success | Definition documented and implemented in sampler |
| R3.2 | Dual-ended measurement: device-side (per-interface self-observation) + client-side (PC active probing over WiFi/Ethernet/RNDIS), logged independently; **client-side is the acceptance metric**, device-side is for attribution | Data in both ledgers |
| R3.3 | Outage ledger `/data/v5/logs/svc_outages.tsv` (`start/end/dur/path/probe/severity/attrib/excluded`) + daily rollup `svc_daily.tsv` (bucketed `<5s / 5-20s / >20s`) | File + at least one real capture |
| R3.3a | Client-side sampler: [`tools/test/svc_probe.py`](../../tools/test/svc_probe.py) - 1 s cadence, 2 consecutive failures = outage (R3.1), WAN probe attributes upstream, `--reboot-ts` excludes scheduled reboot windows by marker, daily rollup recomputed from ledger (restarts do not recompute); no root required | This file + `tests/unit/test_svc_probe.py`; first live capture 2026-11-17 (12 probes, 0 failures, local workstation capture) |
| R3.4 | Auditable exclusion rules: scheduled reboot window (`reboots.log` + boot completion `+-2 min`) and upstream ISP outage (WAN down while LAN up) must set `excluded=1` with reason and are excluded from acceptance counts | Excluded rows visible with reason |
| R3.5 | Attribution: every `> 5 s` outage must be attributed to a specific component (`GUI/dnsmasq/hostapd/dropbear/kernel/upstream/unknown`) with an evidence chain | 100% attribution coverage (`unknown` explicitly marked) |
| R3.6 | Remediation: every firmware-caused outage class must be fixed or materially reduced, with before/after comparison data | Fix record + before/after comparison |
| R3.7 | Acceptance report: any 7 d / 30 d window can generate `acceptance_report` with three-bucket counts and PASS/FAIL | Sample report |

### M4 Self-Sustaining Operation
> With one scheduled reboot per day, runs > 30 d without manual intervention.

| ID | Requirement | Acceptance Evidence |
|---|---|---|
| R4.1 | Daemon coverage audit: every resident process/function is in `SVC_TABLE` or has equivalent supervision; every recovery path is bounded (<= 60 s); no "manual rescue only" state | Coverage table + gap list (all gaps closed) |
| R4.2 | No resource leaks: `/data` growth, `/tmp`, fds, memory, and log rotation are bounded over 30 d; daily checkpoints record trends | Checkpoint ledger + trend verdict |
| R4.3 | 30 d soak rig: automated daily checkpoint (uptime / reboot cause / three-bucket outage counts / resources / alerts), auto-generating daily reports and drift alerts | Rig + running sample |
| R4.4 | Fault-injection campaign: >= 30 injections (kill daemon / drop link / fill disk / clock jump / network storm / power cut), all auto-recover and log to ledger; failures must be fixed | Injection ledger + pass rate |
| R4.5 | No-intervention declaration: list any remaining manual actions (if any), and eliminate or automate them | Declaration doc |

## 2. Development Discipline Metrics -> Engineering Requirements

| ID | Requirement | Acceptance Evidence |
|---|---|---|
| D1 Privacy | Personal/private data (credentials/IDs/phone numbers/MACs/public IPs) stay local, never read into sessions or committed to the public repo; zero occurrences of private upstream network terms (see `AGENTS.md` invariants) | `tools/check/leak_check.py` clean on worktree + full history |
| D2 Tool reliability | Standing tools/scripts must have guardrails (idempotent, timeouts, rollback, verification); new tools must be self-tested; no one-off experiments left as live assets | Tool inventory + selftest records |
| D3 Docs & hygiene | Clean up before delivery: consistent registries (`v5check` green), no dead code/temp files/stale docs, doc index updated, consistent terminology | `v5check` + `doccheck` + manual final review |

## 3. Definition of Done

A task is complete only when all of the following hold:
1. **Code/scripts deployed to device** and verified consistent via V5 deploy tools;
2. **Device-side evidence exists** (ledger row / audit report / drill record) produced after the change;
3. **False-state drill** (for criteria changes) or **before/after comparison** (for performance changes);
4. **Registry bumped** (`VERSIONS.tsv`) and `make check` green;
5. **Docs updated** as needed with zero private data;
6. Lead review passed.

## 4. Collaboration Rules (for all subagents)

1. **Device lock**: any **device-writing** action (deploy/reboot/config change/kill process) must first acquire `_local/device.lock` (atomic `mkdir`, containing owner/time/purpose) and release on completion; locks held > 15 min may be taken over with a logged reason. Read-only queries (`cat`/`ls`/`grep`) need no lock.
2. **Deploy only via `deploy.py push`** (`MSYS_NO_PATHCONV=1`); use `put` for binaries/arbitrary files. Manual pushes are violations. Run `deploy.py doctor` afterward.
3. **Do not edit others' files**: stay within the task card's declared write scope; report to Lead if another file needs changes.
4. **Commit protocol (v1.1 amended, 2026-11-01)**: V5 deployment requires committed files registered in `VERSIONS.tsv`, so streams may commit their own work provided they strictly follow:
   - `git add` / `commit` **only your own files**; never `git add -A` or `git add .`;
   - always use path-scoped commits: `git commit -m "<stream>: <summary>" -- <path1> <path2> ...`;
   - new scripts must update `VERSIONS.tsv`, `tools/VERSIONS.tsv`, and `docs/architecture.md` (as applicable) together;
   - `make check` must be green before committing; if red due to another stream's partial work, wait 60 s and retry or escalate to Lead — **never fix someone else's rows**;
   - concurrent `index.lock` collisions are normal: wait 2 s and retry (<= 5 times);
   - fast-forward commits only; no `git push` (Lead pushes), no rebase/reset/checkout of others' changes.
5. **Do not reboot the device unprompted** (daily 04:00 scheduled reboot already runs); any necessary reboot must hold the lock and be noted in the report.
6. **Never write private data into files or conversations**; redact IPs/MACs when cited.
7. **Report format**: on completion, submit to Lead: "What was done / Where evidence is (path + line) / Which R-items verified / Open risks".
8. **Report failures directly**: if something cannot be done, report "Cannot do + evidence", never gloss over it.
