# ADR-0006: P2 service-plane acceptance with a deferred procd spike
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0006-service-plane-acceptance.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-09** (Lead).

## Context

ADR-0005 accepted `v5super` for the P2 skeleton because procd/ubus/hotplug
are not packaged. The night-window run exposed a self-judgement defect:
`v5health` excluded itself from its own required-manifest process set and
restarted itself until its budget was exhausted.

## Decision

- The P2 service plane is accepted for alpha.7 with the exact-argv
  observer-attestation fix: only `v5health`, only for its own manifest,
  counts `getpid()` as the expected instance. Full /proc, exact argv,
  ancestor exclusion and duplicate detection remain intact.
- `v5super` remains the sole lifecycle owner; procd/ubus/hotplug stay a
  deferred P2.2 spike. [Architecture](../../architecture.md) is reconciled to
  this decision.
- M2 is **not** claimed: p50/p99 render timing, 30-day Soak, real package
  runtime and 10 device-side injections remain night-window evidence. The
  accepted alpha.7 scope is host-verified service semantics, exact judgment
  discipline, supervised respawn, config restore, bounded logs and a frozen
  parity draft with explicit exceptions.

## Consequences

The release carries no procd; migration later translates the same manifest
keys. Socket client auth and full config-schema validation remain open.
