# ADR-0003: p39 and full-disk restore exception

Status: **accepted 2026-11-08**

> **Amended by [ADR-0050](0050-dual-v5-ab-slots.md) (accepted 2026-12-02).** The
> normal write set is now the **inactive** slot's pair (`p38`/`p39` from A,
> `p25`/`p26` from B) plus `p1[2060..2069]`, and both slots carry V5, so the
> read-only `p39` rule below no longer describes normal operation. The full-disk
> restore exception is unchanged.

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 4 carries the A/B write boundaries over.

## Context

`p39` is the official B-slot rootfs and the rollback floor. The V4 full-disk restore image writes every partition, including p39. Treating that image as a normal V5 recovery path would contradict the read-only rule.

## Decision

- Normal V5 write set: p25, p26, p1[2060..2069]. p39 is read-only.
- Full-disk restore is a disaster exception only: both slots unbootable, serial recovery failed, written Lead authorization, image SHA-256, p39 before/after hashes, four-fold gate after restore, separate archive and incident report.
- P7.3 must not depend on full-disk restore unless the exception is explicitly exercised in the night drill.

## Consequences

- Routine recovery uses p26 rollback, p25 rewrite, or B-slot boot by bootctrl only.
- Full-disk restore remains documented but is not a release gate.

## Status

Accepted 2026-11-08. The night drill is still required to prove the procedure; acceptance of the policy is not evidence that the drill passed.
