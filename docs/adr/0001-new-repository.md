# ADR-0001: New V5 repository

Status: **accepted 2026-11-08**

> V6 applicability: revised for V6 by ADR-0060 - the repository becomes a shared-platform home, with V5 Core on `release/5.0` and V6 on `main`.

## Context

V5 replaces the V4 service model, network writer, deployment model, and documentation structure. Keeping V5 in the V4 repository would mix two architectures in one history, make review and bisect noisy, and force the V4 vercheck/deploy rules to gate V5 work.

## Decision

Create a new repository `fiberhome-lg6151m-v5` (private during P0 bootstrap; public visibility is a separate review decision). Keep the V4 repository as the V4 maintenance and rollback baseline. Keep shared device tools in `tools/devkit/` for now; extract a separate `lg6151m-devkit` repository only if V4 needs the same tools.

## Consequences

- V5 has clean history, CI, releases, and CODEOWNERS.
- V4 and V5 share less tooling; cross-repo compatibility needs an explicit matrix.
- The V4 vercheck/deploy rules do not apply to V5, but V5 must define equivalent gates before any device write.
- The V5 repository must not copy the V4 192-document corpus; it links to V4 history instead.

## Alternatives

- Same repository with a `v5/` subtree: rejected because the V5 root differs and the V4 vercheck zone would fail closed.
- Long-lived `v5` branch: viable but weaker release isolation; rejected in favor of a new repository.
- Orphan branch: rejected because shared history and review are lost.
