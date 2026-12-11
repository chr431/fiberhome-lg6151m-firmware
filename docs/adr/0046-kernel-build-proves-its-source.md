# ADR-0046: a kernel build proves its source - the recipe is tracked, the tree is a cache, and every stage checks a content identity

> Status: **proposed 2026-11-28**; landed in part on 2026-11-29. Eight decisions
> were put to the Lead after that day's investigation and answered the same
> day; they are marked *Lead, 2026-11-28* below. What is in the tree, what
> it proved, and what is not landed yet is the status block of the
> [reference](../reference/kernel-build-governance.md). This ADR becomes
> `accepted` when phase 1 of the plan has landed with its acceptance proofs
> on record.

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 2 keeps the kernel and its tracked patches shared, so a build still proves its source.

## Context

**The near-miss.** On 2026-11-28 a half-done fix for two uplink faults was
built into a kernel that came within one signing window of p25. The session
had applied the two new patches to the *pristine base tree* in place, built
that tree in the running generation's build directory, labelled the result
`g19`, and packed it with `image_build.py`. Nothing refused any of it:

- the base tree and a generation tree differ by a directory name and nothing
  else: `kernel_build.sh` checks only that a `Makefile` exists;
- `--kernel-src`, `--kbuild` and `--gen` are three arguments that must agree,
  and no tool compares them;
- a build directory accepts any tree: `update_image_build.sh` reuses one by
  design, and `kernel_build.sh`'s "must be empty" is bypassed by calling
  `make` directly;
- an output carries no record of the tree that produced it, so the wrong
  kernel sat beside a `SHA256SUMS` from the right one;
- the only oracles, the composed DT hash and the patch series, live in host
  tests that never see a build tree.

The revert showed that the chain can be closed by hand, and what that costs.
The generation's tree, unchanged since 2026-11-27, rebuilds p25's kernel byte
for byte (`Image c32d1cdc...`, `DTB cda415cc...`) once two clock readings are
pinned. It took three builds and hand-made shims
((local workstation capture)).

**What is sound.** From a packed boot image onwards the chain holds. The
bundle carries a signed manifest of sizes and hashes and refuses two
different DTBs; the box verifies the bundle; `boot_audit.py` compares the
box's p25 with the local image. The gap is the head of the chain, tree to
output, and one lookup: `deploy.py` learns which generation slot A runs by
finding the last `boot-g<N>` in the prose of `flash-state.tsv` and joining a
path to it.

**A proof taken for a gate.** [ADR-0041](0041-g18-one-field-profile.md) says
the question "tracked source equals built source" is closed. What closed on
2026-11-24 was a one-time reproduction. The
[audit](../investigations/kernel-config-audit-2026-11-24.md) it answers still
lists "a gate that would run that proof on every build does not exist yet"
as an open item.

**The base tree.** `/root/v5-kernel` is one directory on one WSL disk. A V4
script made it (`lg6151m-public/tools/labkernel/scripts/prep_tree.sh`):
linux-6.18.44, 569 overlaid files and 535 patches in OpenWrt's order, with a
failed patch counted and then forgotten and every `.rej` deleted. The tree
also carries what that script added for the lab: a board DT edited by hand on
2026-11-08, and, by deduction, the `dtb-$(CONFIG_ARCH_MEDIATEK)` line that
makes the board DTB build at all (nothing in the repository adds it, and the
DTB builds). No V5 tool can remake the tree, and no tracked file describes
that line.

**The build directory is a live asset.** `pmic_overlay.py` takes three
controller modules out of `/root/v5-kbuild-g19` at every image build and
checks them by vermagic, which is `6.18.44-v5` for every build of this tree.
The carried modules [ADR-0041](0041-g18-one-field-profile.md) builds are
installed inside that directory, and nothing tracked knows they are there.
The near-miss overwrote 2,397 of its objects.

**Whole-tree version control was tried and set aside.** On this host the
step that was to measure a git import of the tree had not finished after
about ten minutes on 2026-11-28 and was called off; no import was measured.
A tree under git would also change kbuild's own version string.

## Decision

1. **The recipe is tracked; the tree is a cache.** A kernel change exists in
   exactly one place, the repository: `sources.lock` for the base,
   `board/lg6151m` for the DT, `patches/kernel/` for the series and
   `configs/kernel/` for the config. A source tree is derived from those and
   is disposable. Rolling a tree back means deriving it again from an
   earlier commit, never repairing it.
2. **Identity is content.** A tree, a build directory, an output and a
   generation are known by digests computed from what they contain (the
   reference defines them), never by a path or a label.
3. **Checked at the entry, recorded on the exit, refused everywhere else.**
   `kernel_build.sh` and `image_build.py` prove the tree before the first
   compiler runs and write its identity next to what they produce. A failed
   check is a stop. *Lead, 2026-11-28: hard stops, no bypass switch.*
4. **The base is re-derived, then registered.** Phase 1 ports the V4 recipe
   into a tracked tool that does not tolerate a failing patch, re-derives the
   base from the two pinned tarballs, and compares it with `/root/v5-kernel`.
   Every difference must be attributed and recorded. The registered base is
   the re-derived tree plus that record. *Lead, 2026-11-28: re-derive first
   and archive after; differences are allowed once attributed.*
5. **A generation is a row.** `configs/kernel/generations.tsv` owns the
   binding of a label to a recipe digest, a DTB, an `Image` and a first
   deploy. `--gen` must match it, so a different recipe is a new generation.
   *Lead, 2026-11-28.*
6. **The clock is an input.** Every new build sets `KBUILD_BUILD_TIMESTAMP`
   to the commit time of its tree's commit, so one recipe builds one
   `Image`. g19 is grandfathered as a legacy generation and judged by a
   comparator that knows the two stamps. *Lead, 2026-11-28.* (Pinned to the
   tree's commit rather than to whatever `HEAD` is when the build runs,
   2026-11-29: a commit that does not touch the recipe must not change the
   `Image`.)
7. **A managed layout.** Trees live under `/root/v5/kernel/` and build
   directories under `/root/v5/kbuild/`, named by role and generation.
   *Lead, 2026-11-28.*
8. **Modules come from the build that made the `Image`.** A module ships only
   from a build directory whose identity equals the identity of the `Image`
   in the same image. vermagic stays as the on-box guard, not as the proof.
9. **The toolchain is measured.** `kernel_build.sh` compares the compiler and
   the linker it is about to use with `toolchain.lock`, which gains their
   real versions, and records both in the output's identity.
10. **Scope.** Phase 1 is all of the above, in the order and with the proofs
    the reference gives. *Lead, 2026-11-28.*
11. **Room on the build host.** The kernel root holds the family of the current
    generation - its tree and every build directory named after it - and one
    generation in progress; every other stamped family is stale. `prepare`
    removes what is stale before it cuts and refuses a root that cannot hold a
    generation next to what stays; what is nobody's by its stamp is never
    removed. Decision 1 made the tree a cache; this is what keeps the cache
    bounded (reference, section 4.6). *Lead, 2026-12-01.*

## Consequences

- The near-miss's command line stops at its first check: the base tree fails
  the series check, the label fails the registry, the build directory fails
  its stamp.
- "It rebuilds the kernel on the box" becomes one command with one verdict.
  From the first generation built under this ADR the verdict is a hash
  equality, not a judgement.
- A kernel change is a patch in the repository before any generation uses
  it, and the patch is cut by a tool that proves the patch reproduces the
  edit.
- The base stops being a single copy only when its re-derivation is
  accepted. Until then `/root/v5-kernel` is still the one copy, and the
  reference's interim guards apply to it.
- Every existing generation tree and build directory is replaced by a
  managed one. g19's replacement must reproduce byte for byte before the old
  directories are removed.
- The series gains one member: the DTB build hook, which today exists only
  in the base tree.
- `uname -v` on a new generation shows a commit time, not a link time.
- Each new tool costs a row in `tools/TOOLS.tsv` and one host test that
  proves its refusal ([ADR-0045](0045-test-discipline.md)). No rule is added
  to `AGENTS.md`, which is at 194 of its 200 lines.

## Alternatives

- **The kernel tree in this repository.** Invariant 6 forbids source trees in
  git. About 80,000 files would enter every lint, the `v5t` mirror and each
  CI checkout, and a Windows checkout could rewrite line endings in a tree
  that has to build byte-identically.
- **The kernel tree in its own git repository.** The step that was to
  measure such an import did not finish in about ten minutes on this host,
  and was called off. A tree under git would keep a second history of the
  kernel beside `patches/kernel/`, and kbuild's `setlocalversion` reacts to
  a `.git`, which changes the release string and with it every module's
  vermagic.
- **A read-only attribute on the base and nothing else.** It stops the edit.
  It does not make the base reproducible, registered or backed up.
- **Warn first, enforce later.** The failure this ADR exists for is silent by
  nature; a warning is one more line in a log.
- **A `--allow-unmanaged` switch.** An output that bypassed the checks could
  still be signed, and every later stage would have to know the mark.
- **More columns in `VERSIONS.tsv` instead of a registry.** Every reader of
  that table changes, and a generation would stay a label inside a note.
- **Judge the base re-derivation by file equality.** The V4 recipe tolerates
  failed patches, so equality is not to be expected. Attribution is the
  standard that can be met and reviewed.
- **Leave the clock alone.** Then "reproduces the box" keeps meaning "differs
  in two places I can explain", which is what this ADR replaces.
