# ADR-0063: generations are separated by git ref, not by directory or build flag

Status: **accepted 2026-12-12**.

## Context

V5 is frozen, and V6 is a different system. `release/5.0` carries V5 whole -
userspace, `tools/`, `tests/`, `docs/`, and the sources and build inputs that
produce its images - and the release tags (`v5.0.0` and the ones after it) mark
the points it was frozen at. V6 does not replace that tree line by line: it
replaces the userspace (OpenWrt base, `procd`/`netifd`/`uci`, SquashFS plus
OverlayFS) and keeps the hardware and kernel work, as ADR-0060 decided.

ADR-0060 called that common part a "shared hardware/platform layer" and read it
as assets "shared across generations". That wording leaves the repository's
shape open, and the obvious reading - one tree carrying both generations - has
three costs:

1. **Dead code on `main`.** V5's userspace would stay on `main` after `main`
   stops shipping it: the `src/` directories outside the platform layer,
   `rootfs/`, and the `configs/` trees only V5 reads.
2. **Gates judging what `main` does not ship.** `make check` includes gates
   whose object is V5 userspace, so a green `main` would not be a statement
   about the tree `main` builds.
3. **A second question per fix.** Every V5 fix would also ask whether it must
   land on `main`, and every `main` change whether it must land on V5. The
   answer would be decided per fix, by memory, in both directions.

The freeze is a property of a ref, not a promise about a directory: the tags
that ship V5 already exist, and a tree that keeps changing cannot stand behind
them.

## Decision

1. **Generations are separated by git ref.** `main` carries V6, the platform
   layer, and the governance that covers both (docs, `tools/`, `tests/`).
   `release/5.0` carries V5 as a self-contained full snapshot: userspace,
   tools, tests and docs together, so that a checkout of that ref builds and
   documents V5 without anything from `main`. Release tags (`v5.0.0`,
   `v5.0.1`, ...) are immutable freeze points; a defect in a shipped tag is
   fixed by a later tag, never by moving one.

2. **After the freeze there is zero automatic flow between the two refs.** A
   V5 fix is developed on `release/5.0`; V5's maintenance policy and its
   end-of-life belong to that ref, not to `main`. A defect that also exists on
   `main` gets a separate forward-port PR written against `main`'s code, and
   the two changes reference each other. No cherry-pick and no merge carries a
   change across, because the trees no longer share the userspace a fix is
   written against.

3. **"Shared platform layer" means lineage, not parallel maintenance.** The
   platform sources on `main` descend from the code V5 proved and evolve for
   V6 only. There is no V5-compatibility build switch: a change that would
   need one is either a platform change V6 wants anyway, or a V5-only change
   that belongs on `release/5.0`. ADR-0060 introduced the term and read
   "shared" as assets held in common; this ADR narrows it to the same code,
   with one owner and one direction of change.

4. **A V5-only slice leaves `main` only with the gate that replaced it.** The
   directory contract below is the target end state, not a description of
   today. A slice leaves in the change that also lands the gate replacing what
   its tests proved, and never before that replacement exists. Until then
   `main` still carries the slice and its gates.

5. **Squash merge only, on a linear history.** A PR lands as one squash commit
   on `main`; there are no merge commits, and history is linear. This
   supersedes the charter's "merge commits only" wording, which no longer
   described the remote's ruleset.

### The directory contract of `main`

| Path | Domain | On `main` |
|---|---|---|
| `openwrt/` | V6 | Stays, and holds only the overlay's sources and feed: no generated trees, no second copy of the kernel patches or DTS, and no second `VERSION`. |
| `src/` platform layer: `common`, `libmipc`, `v5modem`, `v5modemd`, `v5mdboot`, `v5mdfs`, `v5rpcd`, `v5fan`, `v5pmic`, `v5hwmon`, `v5led`, `v5keyd` | Platform layer | Stays; the names lose the `v5` prefix. |
| `src/` remaining 22 directories | V5 userspace | Leaves. |
| `patches/kernel`, `patches/wifi`, `board/lg6151m` | Platform layer | Stays; the single source. |
| `configs/boot` | Platform layer | Stays. |
| `configs/kernel` | V5's kernel build governance | The hardening decisions migrate into the V6 kernel profile first; the rest leaves. |
| `configs/` remaining: `net`, `wifi`, `busybox`, `health`, `storage`, `time`, `reset`, `update` | V5 userspace | Leaves. |
| `rootfs/` | V5 userspace; three files carry a capability V6 supplies itself (`rootfs/usr/sbin/v5slot`, `rootfs/usr/sbin/v5wifi-eeprom.sh`, `rootfs/etc/v5/keys/update.pub`) | Leaves. |
| `tools/devkit`, `tools/check`, `tools/test`, `tools/checklist` | Shared tools | Stays; adapted and renamed for V6. |
| `tools/build` | Mixed | The V5 builders leave; `bootimg.py`, `mtk_sign.py`, `fetch_inputs.py`, `release.py`, `sbom.py`, `cve_refresh.py` and `tools/verify_release.py` are reworked for V6. |
| `packages/*.tsv`, `releases/baseline` | V5 views and the onboarding baseline | Replaced by V6 views; the baseline leaves. |
| `docs/archive/` | Historical record | Stays; frozen by tree hash. |

## Consequences

- **One question per fix.** A V5 fix has one home, `release/5.0`; a V6 change
  has one home, `main`. Nobody has to decide which tree a change belongs to or
  keep the two in sync; a defect that exists on both is two changes, each
  authored and reviewed against the ref that carries it.
- **`make check` judges what `main` ships.** Once the V5-only slices have left,
  every gate in `make check` has an object on `main`, so a green `main` is a
  statement about the tree `main` builds rather than about a tree it no longer
  ships.
- **Given up: one branch for two generations.** A single checkout no longer
  contains both systems. A V5 maintainer works from `release/5.0`, and each
  ref's docs are about the generation that ref carries.
- **The cost is forward-porting.** A defect present in both generations is two
  changes, and the `main` one cannot be a cherry-pick: it must be re-expressed
  against V6's userspace and re-proved there. A fix with no V6 expression is
  recorded on `release/5.0` alone, with a note saying so.
- **The separation is not instantaneous.** Until the V5-only slices have left,
  `main` still carries them and their gates; the contract above is the target
  each removal moves toward, and a removal that arrives early would delete
  coverage without a replacement.
- **History stays readable.** Linear history with one commit per PR makes
  `git log` on `main` the PR list, and leaves `release/5.0`'s history as the V5
  line, unchanged by V6 work.

## Alternatives

- **Keep V5 userspace on `main` behind build flags.** Rejected. A flag is a
  second configuration, so every gate and every build would have to run twice
  to mean anything, and the platform code would keep a V5 constraint it no
  longer has a consumer for. Two userspaces in one tree also keep the sync
  question in its worst form: one set of gates judging whichever configuration
  it happened to run for.
- **Run V5 from a subdirectory of `main`.** Rejected. Two generations in one
  tree still share one gate set and one `make check`, so the gate would still
  judge what the other generation ships; and the V5 snapshot would be mutable
  by any `main` PR, which makes the freeze a convention rather than a property
  of the ref.
- **Abandon the repository and start a new one.** Rejected. It discards the V5
  history, the provenance chain ([ADR-0015](0015-image-provenance.md),
  [ADR-0046](0046-kernel-build-proves-its-source.md)), the A/B slot tooling
  ([ADR-0050](0050-dual-v5-ab-slots.md)) and the gates that already work.
  ADR-0060 rejected the same alternative when it chose to evolve this
  repository, and a second repository would need its own copy of the platform
  layer - the duplication this ADR exists to prevent.
