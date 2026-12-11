# Kernel build governance: trees, build directories, generations, and the identities that bind them

> **Conclusion.** A kernel change lives in the repository and nowhere else. A
> source tree is derived from the repository and thrown away, never repaired.
> Every tree, build directory, output and generation carries an identity
> computed from its content; every build entry checks it; every output
> records it; a failed check stops the build. The decision is
> [ADR-0046](../adr/0046-kernel-build-proves-its-source.md).
>
> **Status: landed on 2026-11-29, in part.** T1 to T5 and T7 to T10 are in
> the tree with the registered base, the generation registry and a host
> test per refusal. g19 went through them first: its DTB byte for byte,
> its Image but for its two build-id notes, every object the same but for
> its debug information. g20 is the first generation built under the ADR:
> built twice, byte-identical; against g19, every object the same but for
> the build stamps. It went on the box the same day with
> `5.0.0-alpha.41.dev.1` (audit 44 ok / 0 down / 2 unknown at 62.0 s), and
> the boot's `uname -v` is the tree's commit time. Not landed yet: T6
> (`kernel_patch.py cut`) and the move of the old directories (section 9.4).
> Section 13 says what each step proved. The findings are those of
> 2026-11-28; their raw record is
> (local workstation capture), the landing's is
> (local workstation capture). Times and sizes marked
> *estimate* were not measured.

## 1. Terms

| term | meaning |
|---|---|
| base | linux-6.18.44 plus the fork's 569 overlaid files and 535 patches: the tree that `patches/kernel/` applies to |
| generation tree | base, the tracked board DT and every patch in `patches/kernel/`, assembled by a tool and read-only |
| scratch tree | a generation tree a person edits to develop a patch; its only exit is `kernel_patch cut` |
| build directory | kbuild's `O=` directory: the objects, `Module.symvers` and the built modules of one generation |
| recipe | the tracked inputs that decide a kernel: base, DT, series, config and toolchain |
| generation | one `Image` and one DTB, hence one p25 ([ADR-0041](../adr/0041-g18-one-field-profile.md)); here, one row of the registry |
| identity | the digests of section 4.2 |

## 2. Findings (2026-11-28)

1. **A source tree has no identity.** `tools/build/kernel_build.sh:27` is
   the only look the build takes at `--src`: a `Makefile` must exist. The
   base tree and a generation tree differ by a directory name.
2. **Three arguments that must agree are never compared.**
   `tools/build/image_build.py` takes `--kernel-src`, `--kbuild` and `--gen`
   independently (lines 184 to 207 and 305 to 330). `--gen` is required with
   `boot` and `update-kernel` (lines 133 to 144), but it is a label the
   caller types.
3. **A build directory accepts any tree.** `tools/build/update_image_build.sh`
   reuses its `BUILD` and rewrites only `.config` (line 90). `kernel_build.sh`
   refuses a non-empty directory (line 37), which a direct `make O=` never
   sees.
4. **An output does not say what made it.** `update_image_build.sh` writes
   `"revision": "unknown"` (line 172). `image-build-<version>.json` records
   output hashes only. `kernel_build.sh` writes `SHA256SUMS` beside files
   that a hand copy can replace (line 57).
5. **The oracles stop at the host test.** `tests/unit/test_board_dts.py:36`
   holds the composed DT hash and `test_kernel_patches.py` parses the
   series. Neither is ever run against a build tree or a built DTB.
6. **"Closed" was a proof, not a gate.** ADR-0041's context says "tracked
   source equals built source" is closed. What ran on 2026-11-24 was a
   one-time reproduction; the
   [audit](../investigations/kernel-config-audit-2026-11-24.md) it answers,
   section 6 item 2, still lists a gate on every build as not existing.
7. **The generation lookup is prose.** `tools/devkit/deploy.py` finds the
   last `boot-g<N>` in `flash-state.tsv` and joins a path to it
   (`derive_boot`, lines 83 to 100). The label is right as long as the note
   is.
8. **Modules are tied to the kernel by a string every build shares.**
   `tools/build/pmic_overlay.py` checks `kernel.release` (lines 72 to 76) and
   each module's vermagic (lines 89 to 93); both read `6.18.44-v5` for any
   build of this tree. `tools/build/wifi_overlay.py` pins five modules by
   hash to `wifi-modules-g18` (lines 37 to 45) and explains where they came
   from in a comment (lines 69 to 82).
9. **The build directory is a live asset.** Three PMIC controller modules
   are taken from it at every image build. The carried modules ADR-0041
   builds are installed by `kernel_build.sh:56` into `$OUT/modules`, and
   because `image_build.py` passes a relative `--out` they land *inside the
   build directory*: `out/release/kernel/modules` in the repository is empty.
   Nothing tracked knows they exist. The near-miss overwrote 2,397 objects of
   that directory.
10. **Two clock readings, one claim.** The P1 runbook says a rebuild is "byte
    for byte"; ADR-0041 and the audit say "except two build-id notes".
    Measured: two builds of one tree differ in the final `UTS_VERSION` (the
    Makefile's `date`), in the mtime of the three entries of the built-in
    initramfs (`gen_init_cpio` reads `time(NULL)`) and in the GNU build-id
    derived from them. In nothing else.
11. **The toolchain lock is a table of names.** `toolchain.lock` rows 3 to 6
    carry no hashes and two rows still say "pin in P1". `v5check.py` checks
    the table's shape; nothing measures the compiler.
12. **The generation procedure is not in the repository.** Each round wrote
    its own `_local/evidence/<date>-*/build_gNN.sh`. The P1 runbook's example
    names the base tree as `SRC` (section 3) and patches `$SRC` in place;
    its inputs table (section 1 and the `kmod_carry` line in section 2) and
    [build-environment.md](build-environment.md) (sections 1 and 3) name trees
    and a tool, `tools/labkernel`, that this repository never tracked.
13. **The base is one tree, partly undocumented.** It was made by a V4
    script, `lg6151m-public/tools/labkernel/scripts/prep_tree.sh`: overlays
    in OpenWrt's order, then 535 patches, a failed patch counted and
    forgotten, every `.rej` deleted. It carries two lab leftovers. One is a
    board DT edited by hand, which every `prepare` log has noted since. The
    other, by deduction, is the `dtb-$(CONFIG_ARCH_MEDIATEK)` line the DTB
    build needs: `grep` finds it in no patch and no file under `board/`, and
    the DTB builds. The first `kernel_base.py compare` confirms it.
14. **Two smaller defects.** `kernel_build.sh:34` runs `mrproper` in the
    *source* tree, and the script's only test is `shellcheck`.
15. **The fork's own series does not apply at fuzz 0** (2026-11-29, the
    first `kernel_base.py derive`). 16 hunks in 10 of the 535 patches need
    patch(1)'s fuzz (2 at most), 189 sit at an offset, and the re-derived
    tree is the lab tree's equal in every file but two. Strictness belongs
    to the series this repository owns; the fork's is applied as OpenWrt's
    build applies it, and a hunk that fails is a stop, which the V4 recipe
    was not.
16. **Two patches of the series overlap in their context.** 0004 and 0006
    both change `ccci_hif_dpmaif.c`, and 0006's context is 0004's line: 0004
    does not reverse alone on a correct tree. It reverses after 0006 does.
    And not with `patch --batch -R`: asked "Unreversed patch detected",
    batch mode answers yes, applies the patch *forward* and exits 0 - a tree
    that lacked the patch passed the check (caught by the test, never by a
    build).
17. **kbuild has no goal for `usr/gen_init_cpio` alone.** The legacy clock's
    second pin is applied where the first build leaves the tool, and the
    link is done again with the build counter back at its start.
18. **The vendor signer was one unmanaged directory (history).** `/root/lab-kernel`
    held the fork tree, `sign_flow.py` and the MTK test keys, and a
    Python 3.10 that `sign_flow.py`'s compiled library needs. On 2026-11-29
    it was gone: nothing derived it, nothing registered it, and
    [boot-image-signing.md](boot-image-signing.md) named its paths as facts.
    It is restorable from what is pinned - the fork tarball by its
    `sources.lock` digest and CPython 3.10.14 from python-build-standalone -
    and that is how it was restored. Since 2026-12-09 the signer is
    `tools/build/mtk_sign.py`; the vendor tool is no longer in the build path.
19. **The host decides whether a build finishes.** Two g19 builds were
    killed on 2026-11-29 by Windows ("low virtual memory", event 2004) with
    32 compiles in flight and `vmmemWSL` at 11.4 GB, while the commit charge
    was 33 of 36 GB. `JOBS` is an input of a build's cost, not of its
    result.

What held: the bundle's signed manifest and its DTB equality check
(`update_bundle.py`), the box's own verification, and `boot_audit.py`'s four
identity checks. Nothing below changes them.

## 3. Principles

- **P1. The recipe is tracked; the tree is a cache.** The repository is the
  only place a kernel change exists. A tree is derived and disposable.
- **P2. Identity is content.** Paths and labels are for people; digests are
  for tools.
- **P3. Checked at the entry, recorded on the exit.** A check that runs after
  the compiler has spent five minutes is a report, not a gate.
- **P4. A failed check is a stop.** No switch, no warning mode (Lead,
  2026-11-28).
- **P5. A generation is immutable.** Same label, same recipe, same `Image`.
  Anything else is a new generation.
- **P6. A proof is a gate or it is a story.** What was shown once by hand is
  written down as a tool's refusal test or it is not closed.

## 4. The model

### 4.1 Inputs and their owners

| input | owner | digest |
|---|---|---|
| base | a `sources.lock` row for a derived archive, plus `configs/kernel/base-derivation.tsv` | `B` |
| board DT | `board/lg6151m/` (tracked DTS, its pin) | `D` |
| series | `patches/kernel/*.patch` | `S` |
| config | `configs/kernel/` merged by `config_merge.py` for one profile | `C` |
| toolchain | `toolchain.lock`, measured at build time | `T` |

### 4.2 Identities

All digests are lowercase SHA-256. A short form is its first 12 characters.

| digest | definition |
|---|---|
| `S` series | SHA-256 of one line per patch in name order, `<sha256 of the patch>  <file name>` |
| `D` DT | SHA-256 of the DTS composed exactly as `test_board_dts.py` composes it: computed on every check, never copied into a second constant |
| `C` config | SHA-256 of `config_merge.py`'s output for the profile |
| `B` base | SHA-256 of the registered base archive |
| `T` toolchain | SHA-256 of two lines: the first line of `aarch64-linux-gnu-gcc --version` and of `aarch64-linux-gnu-ld --version` |
| `K` recipe | SHA-256 of `base <B>`, `dt <D>`, `series <S>`, `config <C>`, `toolchain <T>`, one per line in that order |

- A **generation tree** is identified by `(gen, K)`, in `.v5-tree.json`.
- A **build directory** is identified by `(gen, K, path)`, in `.v5-kbuild.json`.
- An **output** is identified by `(gen, K, image sha256, dtb sha256)`, in
  `kernel-build.json`.
- `K` changing is what makes a new generation necessary. `T` is part of `K`:
  a compiler update builds a different kernel from the same sources.

### 4.3 Records

| file | written by | read by | holds |
|---|---|---|---|
| `.v5-tree.json` | `kernel_generation.py prepare` | `kernel_build.sh`, `image_build.py`, `kernel_modules.py` | `gen`, `K` with its five parts, the repository commit the recipe was taken at, a content digest of the whole tree |
| `.v5-kbuild.json` | `kernel_build.sh`, `update_image_build.sh` (through `kernel_generation.py stamp`) | `kernel_modules.py`; the two writers | `gen`, `K` with its five parts, the path of the tree, the commit and its time |
| `kernel-build.json` | `kernel_build.sh` (through `kernel_generation.py record`) | `image_build.py`, `update_image_build.sh`, `deploy.py` | `gen`, `K` with its parts, the clock, `build_timestamp`, `uts_version`, the banner's user and host, image and DTB size and sha256, requested and resolved config digests |
| `image-build-<version>.json` | `image_build.py` | `deploy.py` | today's fields plus a `kernel` block copied from `kernel-build.json` |
| `update-image.json` | `update_image_build.sh` | `image_build.py`, `deploy.py` | today's fields; `source` becomes `gen`, `K` and the repository commit |
| `configs/kernel/generations.tsv` | `kernel_generation.py register` | `image_build.py`, `deploy.py`, `v5check.py` | section 4.4 |

### 4.4 The generation registry

`configs/kernel/generations.tsv`, one row per generation:

| column | content |
|---|---|
| `gen` | `g<N>`, unique |
| `status` | `staged` (built, not deployed), `current` (what slot A holds), `retired` |
| `clock` | `commit` (built under this ADR) or `legacy` (built before it) |
| `base`, `dt`, `series`, `config`, `toolchain`, `recipe` | the six digests |
| `image_sha256`, `dtb_sha256` | of the unpacked kernel |
| `uts_version` | the string `uname -v` prints |
| `cpio_mtime` | a legacy row only: the mtime of its built-in initramfs, the second pin of its clock |
| `boot_img_sha256` | of the signed p25 image, as first signed; `deploy.py` requires the image it is handed to hash to it |
| `tree_commit` | the repository commit the recipe was taken at |
| `first_deployed` | date, or empty while `staged` |
| `notes` | free text |

Rules, all enforced by `v5check.py` (T10):

- a row's clock, digests, hashes and `uts_version` are immutable once
  written: `v5check` compares each row with `HEAD`'s;
- `recipe` is the hash of the five parts beside it. A row without a recipe
  (every digest `-`: a generation whose recipe is not on record) is retired
  and legacy, or it is nothing;
- `--gen g<N>` is accepted only when the tree's `K` equals the row's `recipe`,
  or when no row exists yet (a new generation being staged);
- exactly one row is `current`, and it is the generation the newest p25 row
  of `flash-state.tsv` names;
- every `g<N>` that appears as a version in `VERSIONS.tsv` has a row.

A row is written by the tool and never typed: `register` from a
`kernel-build.json`, `signed` and `deployed` after a deploy, `declare` once,
for a generation built before this ADR.

**Bootstrap (2026-11-29).** Two rows were written from evidence by
`declare`:

- `g19`, `current`, `legacy`. Its digests were computed by the tool at the
  commit that adds the DTB hook to the series, because the tree of that
  series is the tree g19 was built from. `image_sha256`, `dtb_sha256` and
  `boot_img_sha256` are the hashes of the g19 files on this workstation,
  the boot image being the one `flash-state.tsv` records; its two clock
  pins are `uname -v` as the box printed it and the cpio mtime read from
  the Image. The reproduction through the tools (section 9.3) then built
  exactly those two hashes.
- `g18`, `retired`, `legacy`, unpinned: its recipe is not on record, so its
  digests are `-` and no tool will build it again; `image_sha256`,
  `uts_version` and `boot_img_sha256` were read from `_local/build/g18/`.

### 4.5 Hand-offs and what each checks

| from | to | checked | by |
|---|---|---|---|
| repository | generation tree | every patch of the series applies at fuzz 0 in order; the composed DT equals the tracked one; the tree is clean | T2 |
| generation tree | build | tree verified; `--gen` equals the tree's and the registry's; build directory empty or stamped with the same `K`; toolchain equals the lock; the clock is the tree's commit time, or a legacy row's two pins | T3 |
| build | outputs | `kernel-build.json` written with the hashes of the files beside it | T3 |
| outputs | boot images | the packed kernel's identity equals `kernel-build.json` and the registry row | T4, T5 |
| outputs | modules | the build directory is stamped for the generation, its recipe is the registry's, and its `Image` is the row's | T8 |
| boot images | bundle | unchanged: certificate, sizes, hashes, DTB equality; plus, before `create`, the boot image is the registry's for its generation and the image-build record carries that generation | T9 |
| bundle | box | unchanged | existing |
| box | audit | unchanged: p25 and p26 hashes | existing |

### 4.6 Room on the build host

A generation is 20 to 24 GB on the build host: its tree (1.7 GB), its build
directory (8.4 GB with debug information), the update kernel's build
(`<build>-update`) and the WiFi modules' source root (`<build>-wifi`). Until
2026-12-01 nothing removed them, and thirteen directories of them, 66 GB,
filled the host's disk in the middle of a kernel build. The rule is
decision 11 of [ADR-0046](../adr/0046-kernel-build-proves-its-source.md),
and `kernel_generation.py` keeps it (T2):

**The kernel root holds the family of the current generation and one
generation in progress; nothing else that is stamped.**

- A generation's *family* is its tree under `kernel/` and every directory
  under `kbuild/` named after it: the build itself and its satellites
  (`g<N>-update`, `g<N>-wifi`). A directory is known by its stamp
  (`.v5-tree.json`, `.v5-kbuild.json`); a satellite without one belongs to
  the stamped directory it is named after.
- *In progress* is the generation being prepared, or else the highest one
  above the current.
- Every other stamped family is **stale**. `prepare` removes what is stale
  before it cuts, each directory named with its size; `prune` lists the same
  verdicts and removes only with `--apply`. An older build wanted again is
  prepared at its `tree_commit` (a worktree of that commit, when `HEAD` has
  moved: the tree's clock is the commit's time): on this host 25 s and one
  build, byte for byte (g25, 2026-12-01).
- What is never removed: the current family; the one in progress; a tree
  whose manifest says `base`; a stale family with a directory written in the
  last half hour (*in use*: a build running, a tree being cut); and anything
  that is **nobody's by its stamp** - no stamp, a stamp that names another
  generation than the directory's own, a symlink, a file. It is named, and
  removed by hand once it is known what is in it.
- *Budget.* Once the stale families are gone, what stays - the current
  family, what is in use, what is nobody's - plus one generation at full
  size (24 GiB) must fit `V5_KERNEL_BUDGET_GB` (60 GiB), or `prepare`
  refuses. The budget is the host's to raise, on a disk that has the room.
- Without exactly one `current` row nothing is judged: `prune --apply`
  refuses, and `prepare` says so and cuts.

What is bounded is the root's size, not the free space: in WSL `df` answers
for the virtual disk (920 GB free while the host drive behind it had 1 GB,
2026-12-01), and a virtual disk only grows. Under this rule the root holds
at most two families - 50 GB, and the budget's refusal names the day that
is no longer true. `list` prints every directory with its size and verdict,
and the totals.

## 5. Tools

Every new tool is a module under `tools/build/`, gets a row in
`tools/TOOLS.tsv`, and one host test that proves its refusal
([ADR-0045](../adr/0045-test-discipline.md)).

### T1 `kernel_base.py`: derive, compare, register

    python3 tools/build/kernel_base.py derive   --fork <tarball> --kernel <tarball> --out <dir> [--on-failure stop|record]
    python3 tools/build/kernel_base.py compare  --a <tree> --b <tree> --report <json>
    python3 tools/build/kernel_base.py register --tree <dir> --derivation configs/kernel/base-derivation.tsv
    python3 tools/build/kernel_base.py extract  --to <dir>
    python3 tools/build/kernel_base.py verify   --dir <dir>

- `derive` checks both tarballs against `sources.lock`, extracts the kernel,
  copies the overlays in OpenWrt's order (`generic/files`, `mediatek/files`,
  `mediatek/files-6.18`) and applies the patches in OpenWrt's order
  (`generic/backport-6.18`, `pending-6.18`, `hack-6.18`,
  `mediatek/patches-6.18`), each directory by name, as OpenWrt's own build
  applies them: `patch -p1` with its default fuzz, never asking a question
  (finding 15). The default is `stop`: the first patch that does not apply
  ends the run and leaves no tree. `record` is for the one-time comparison
  with the old base only: it writes `patch-failures.txt` and continues,
  which is what the V4 script did. `derive.json` records every patch
  patch(1) placed by judgement, with its fuzz and its offsets, and every
  `.orig` and `.rej` the series leaves is removed: neither is source.
  Nothing of the V4 lab steps is derived: no board DT, no DTB hook, no
  config.
- `compare` lists every path by mode and digest and reports three groups:
  only in A, only in B, content differs.
- `register` writes a deterministic archive (sorted names, owner 0, mtime 0,
  zstd; a second archive of the same tree hashes the same), its sha256 as a
  new `sources.lock` row, and the archive to `_local/sources/`. It refuses
  unless `configs/kernel/base-derivation.tsv` gives every difference of the
  compare report exactly one row and every row a difference (section 9.2),
  and once a base is registered.
- `extract` verifies the archive's sha256, extracts to `--to`, makes the
  result read-only and writes `.v5-tree.json` with role `base` and `B`.
- `verify` recomputes the whole-tree content digest and compares it with the
  manifest. It is the deep check: run at `prepare`, not at every build.

The digests, the registry's columns and its reader are
`tools/build/kernel_identity.py`, the one owner: no tool keeps a second copy.

Refuses: a tarball whose sha256 is not the lock's; a patch that does not
apply under `stop`; an archive whose sha256 does not match the row; a base
already registered; an unattributed or a stale row.

### T2 `kernel_generation.py`: prepare, verify, register

    python3 tools/build/kernel_generation.py prepare --gen g<N> [--root DIR] [--replace]
    python3 tools/build/kernel_generation.py verify  --dir <tree> [--gen g<N>]
    python3 tools/build/kernel_generation.py check    --gen g<N> --recipe <K>
    python3 tools/build/kernel_generation.py toolchain
    python3 tools/build/kernel_generation.py stamp    --kbuild <dir> --tree <tree>
    python3 tools/build/kernel_generation.py record   --kbuild <dir> --out <dir> --requested <config> --clock <clock>
    python3 tools/build/kernel_generation.py declare  --gen g<N> ...   # a generation built before this ADR
    python3 tools/build/kernel_generation.py register --gen g<N> --build <kernel-build.json>
    python3 tools/build/kernel_generation.py signed   --gen g<N> --boot-img <file>
    python3 tools/build/kernel_generation.py deployed --gen g<N>
    python3 tools/build/kernel_generation.py list
    python3 tools/build/kernel_generation.py prune   [--root DIR] [--apply] [--budget-gb N]

- `prepare` requires a clean repository at `HEAD` and the registered base's
  archive, hash-checked against the lock. It extracts the base to
  `/root/v5/kernel/g<N>` (24 s measured), installs the tracked DT, applies
  the series at fuzz 0 in name order, runs the checks of `verify`, makes
  the tree read-only, computes `K` and the digest of the whole tree, and
  writes `.v5-tree.json`. Any failure removes the directory. An existing
  directory is refused; `--replace` discards it and prepares again, which
  is what rolling a tree back is.
- `verify` is the entry check of every build (T3, T4, T5). It refuses when:
  the manifest is missing (the base tree, a scratch tree, a hand-made copy);
  a `.rej` exists under the tree; the series does not reverse at fuzz 0, in
  reverse order on a scratch copy of the files it touches, which proves the
  tree contains exactly the tracked change (finding 16); the tree's DTS
  does not hash to the composed `D`; the tree's `K` differs from the
  repository's current `K` (the recipe moved under it: prepare again); or
  any entry of the tree differs from the manifest's digest (6 s for the
  98,000-entry tree, by `sha256sum` many at a time).
- `check` is the registry's word on a `(gen, K)`: no row (a generation being
  staged), or the row's clock and, for a legacy row, its two pins. Another
  recipe under the same label is refused.
- `stamp` and `record` serve the two build scripts: the first claims a build
  directory for a tree, or recognises the claim; the second writes
  `kernel-build.json`.
- `register` turns a `kernel-build.json` into a row, or completes a declared
  one, and refuses a label that already names another `K` or a value that is
  written once. `signed` records the signed p25 image, once. `deployed`
  makes a row `current`, retires the one that was, and dates it. `declare`
  writes the row of a generation built before this ADR, once, from the
  files named on its command line.
- `list` prints trees, build directories and registry rows side by side, each
  directory with its size and its verdict under 4.6.
- `prune` is the room rule of section 4.6 on its own: the verdict of every
  directory under the root, and with `--apply` the removal of what is stale.
  `prepare` does the same before it cuts, then refuses when what stays and one
  generation at full size do not fit `V5_KERNEL_BUDGET_GB`.

Refuses: each case above, naming the first patch, file or digest at fault.

### T3 `kernel_build.sh`

    bash tools/build/kernel_build.sh --src <generation tree> --gen g<N> --out <dir> \
         --config <merged config> --profile <profile conf> --build <O= dir> [--fresh]

In order, before the first `make`:

1. `kernel_generation.py verify --dir "$SRC" --gen "$GEN"`. `--gen` is
   required.
2. The label: `check` finds the row's recipe to be the tree's, or no row.
3. Toolchain: the `gcc` and `ld` version lines must equal `toolchain.lock`'s
   rows. `T` is computed and recorded.
4. Build directory: empty, or holding a `.v5-kbuild.json` whose `gen`, `K`
   and tree match. Anything else is refused with the stamp it found.
   `--fresh` replaces a *stamped* directory and refuses to wipe one that is
   not stamped and not empty.
5. The clock. It is an input of the recipe, so it is not the caller's:
   `KBUILD_BUILD_TIMESTAMP`, `_USER`, `_HOST` and `_VERSION` set in the
   environment are refused. A commit-clock generation builds at its tree's
   commit time (the manifest's, written as the SBOM's `--created` writes
   it). In this tree that one variable also sets the mtime of the built-in
   initramfs, so one recipe builds one `Image`. A legacy row builds by the
   two pins in its row: a `date` first on `PATH` answering with its
   `uts_version`, then `usr/gen_init_cpio` wrapped to stamp the cpio with
   its `cpio_mtime`, the link done again with the build counter back at its
   start (section 9.3).

After the build: `kernel-build.json` beside `SHA256SUMS`; modules installed
under the absolute `$OUT/modules`; `--mrproper` is gone, since a generation
tree is read-only and the tool never writes to it.

Refuses: an unverified tree; a label of another recipe; a toolchain that
differs from the lock; a stamped directory of another recipe; an unstamped,
non-empty directory; a clock set by the caller.

### T4 `image_build.py`

- Before a plan is printed or a stage runs, `kernel_generation.py verify`
  runs on `--kernel-src`, and `--gen` must equal the manifest's `gen` and
  the registry row's `recipe`. A `PlanError` names the refusal.
- `--gen` is required by the `kernel`, `boot`, `update-kernel` and
  `pmic-modules` stages.
- The `kernel` stage passes `--gen` and no longer `--mrproper`; its outputs
  include `kernel-build.json`.
- The `update-kernel` stage requires `out/release/kernel/kernel-build.json`
  and hands it to T5, so the update kernel proves the same tree and takes
  the same clock.
- The `pmic-modules` stage passes `--gen` to `pmic_overlay.py`, which takes
  its build directory through T8.
- `image-build-<version>.json` gains the `kernel` block.

### T5 `update_image_build.sh`

`GEN` and `KERNEL_BUILD_JSON` are required. Before anything is made the
tree is verified against `GEN`, and the kernel stage's record must be that
generation's, built from the same recipe at the commit clock, with the DTB
and the base config the stage is handed. A legacy row's update kernel is
the one already signed: the managed path builds commit-clock rows only.
The build-directory rule and the clock of T3 apply (`FRESH=1` replaces a
stamped directory). `update-image.json`'s `source` becomes the generation,
the recipe, the commit and the clock - not a path and `unknown`.

### T6 `kernel_patch.py cut` - not landed

    python3 tools/build/kernel_patch.py cut --tree <scratch tree> --file <path> [--as <NNNN-slug>]

- The pre-state of the file is the base's copy with every earlier patch of
  the series applied to it, replayed on one file. The patch is the unified
  diff of pre-state against the scratch tree's file, in the repository's
  patch header format.
- It proves itself: the new patch applied to the pre-state must equal the
  scratch file byte for byte; the whole series must then apply at fuzz 0 in
  a scratch prepare.
- A changed series changes `S`, hence `K`: the next build needs a label the
  registry does not have, which is how a kernel change becomes a generation
  without anyone remembering to decide that.

Refuses: a tree without a manifest (the edit has no base to diff against);
a patch that does not reproduce the edit; a series that no longer applies.
Until it lands a patch is cut by `diff` against a tree `prepare` made, and
`verify` on the next `prepare` is its proof.

### T7 `kernel_repro.py compare`

    python3 tools/build/kernel_repro.py compare --a <Image> --b <Image>
    python3 tools/build/kernel_repro.py compare --build-a <dir> --build-b <dir>

Between two Images it classifies every differing byte:

- **stamp**: the GNU build-id notes (the 20 bytes after each note named
  `GNU` of type 3; the g19 Image carries two); the mtime field of every
  entry of the embedded initramfs cpio (newc headers read up to
  `TRAILER!!!`); the `UTS_VERSION` strings when of equal length.
- **other**: everything else.

Verdicts: `reproduced: byte-identical`; `reproduced: N build stamps differ`
(each printed with both values); `not reproduced: M bytes outside the stamp
regions`, exit 1; `incomparable`, exit 1 - a stamp differs in length, so
everything after it is displaced. That last case is a legacy-clock image
against a commit-clock one: the temporary string grows from `# SMP ` to
`#1 SMP <time>` and the link moves what follows it.

`--build-a/--build-b` compares the two build directories instead, object by
object. Every file is judged except what `ar`, the linker or a command line
derives from the objects (`.a`, `.cmd`, `vmlinux*`, `Image`, `System.map`,
the version headers). Two objects that differ only in sections named
`.debug*` or `.line*`, or in `.note.gnu.build-id`, are the same object: the
debug information names the build directory and the build-id hashes it, and
a path is not part of a kernel (measured 2026-11-29: the same g19 built in
two directories differs in 40 bytes of `vmlinux`, its two build-id notes,
and in nothing once the debug sections are gone). The same goes for two things a build writes
into files that are not the kernel: the path of its tree, which the host
tools name their sources by (`scripts/dtc/*.o`, two bytes apart between
two builds of one tree), and a build-id embedded in an object, which is
the vDSO's in `vdso-wrap.o`. What is left must be byte-identical, except
the stamp carriers - `init/version.o` (the temporary string),
`init/version-timestamp.o` (the final one), `usr/initramfs_data.o`,
`usr/initramfs_data.cpio` and `usr/initramfs_inc_data` (the initramfs) -
and each of those must differ in its stamp alone. A directory older than
the stamps still tells its tree in the `Makefile` kbuild wrote.

Two records of 2026-11-29, both `reproduced`: the managed g19 against the
build that is on the box, `0 stamp carrier(s) differ`; g20 against the
managed g19, `5 stamp carrier(s) differ, 12965 object(s) the same but for
their build stamps`.

g19's two clock pins (`#1 SMP Fri Nov 27 11:55:48 CST 2026`, cpio mtime
1795751516) are in its registry row, so nobody rediscovers them.

### T8 `kernel_modules.py`: modules come from the build that made the Image

    python3 tools/build/kernel_modules.py check-build --gen g<N> --kbuild <dir>
    python3 tools/build/kernel_modules.py ship --gen g<N> --module <name> --out <overlay root>

Three requirements, each a refusal: the build directory is stamped; the
stamp's recipe is the registry row's for `--gen`; the `Image` in the
directory hashes to the row's `image_sha256`. `ship` then stages the module
under `lib/modules/<release>/kernel/` with the vermagic check and writes
`v5-modules-<name>.json` with the module's hash and `K`. `pmic_overlay.py`
requires `--gen` and runs the same three before it reads anything from the
directory; its vermagic and symbol-closure checks stay. The five WiFi pins
in `wifi_overlay.py` stay (they are tracked hashes, of a module set built
by hand before this ADR).

Refuses: an unstamped build directory; a stamp of another recipe; an
`Image` that is not the row's; a module that fails vermagic.

### T9 `deploy.py`: the label from the ledger, the truth from the registry

`derive_boot` keeps reading the generation the newest p25 row names. Before
the lock is taken, the boot image's name must be `boot-g<N>.img`, the
registry must have that generation with a signed image on record, and the
file must hash to it; and the `kernel` block of `image-build-<version>.json`
beside the rootfs, when there is one, must be that generation's. The bundle
format does not change.

### T10 `v5check.py`: the registry's shape

The rules of section 4.4, in `make check`, and the comparison of each row
with `HEAD`'s.

## 6. Enforcement matrix

| check | runs in | when it fails |
|---|---|---|
| tarball sha256 equals `sources.lock` | T1 | stop, nothing written |
| the series applies at fuzz 0; the fork's patches as OpenWrt applies them | T2; T1 | stop; the directory is removed |
| the series reverses at fuzz 0 on the tree, in reverse order; the tree's digest is its manifest's | T2 (called by T3, T4, T5) | stop, before `make` |
| composed DT equals the tree's DTS | T2, T3, T4 | stop, before `make` |
| tree `K` equals the repository's `K` | T2, T3, T4 | stop: prepare again |
| `--gen` equals the manifest and the registry | T3, T4, T5 | stop |
| build directory empty, or stamped with the same `K` | T3, T5 | stop; `--fresh` to replace |
| toolchain equals the lock | T3 | stop |
| the clock is not set by the caller | T3, T5 | stop |
| packed kernel equals `kernel-build.json` | T4, T5 | stop |
| module's build is stamped, of the row's recipe, with the row's `Image` | T8 (`pmic_overlay.py`) | stop, nothing staged |
| boot image equals the registry's signed image; the image-build record is that generation's | T9 | stop, before the lock |
| registry shape, and nothing immutable moved against `HEAD` | T10 | `make check` fails |
| a stamped family that is neither the current one's nor the one in progress (4.6) | T2 (`prepare`, `prune --apply`) | removed; what stays and one generation at full size must fit the budget, or `prepare` stops |

No row has a switch.

## 7. Tests

Per ADR-0045 each tool proves its refusal once, in a venue the test builds
(`tests/unit/_kernel_venue.py`): two tarballs, a sources.lock and a
toolchain.lock that agree with them, two scripts answering for the cross
compiler and linker, a git commit, and a `make` that shouts if it is reached
where it must not be, or answers as kbuild would where it may.

| test module | proves |
|---|---|
| `test_kernel_base` | a tarball that is not the locked one; a patch that does not apply stops the derive and leaves no tree; the fork's series applies with fuzz; a difference without a row, and a row without a difference, refuse the registration |
| `test_kernel_generation` | a tree that verifies is read-only; `prepare` removes what 4.6 calls stale and keeps the rest; `verify` refuses a tree that lacks a patch and names it, one whose DTS is not the composed one, one without a manifest, an edit outside every hunk, a recipe that moved; one patch does not reverse alone; `prepare` refuses a dirty repository; `register` refuses a label of another recipe |
| `test_kernel_build` | the base tree, a stamped directory of another recipe, an unstamped one and a clock set by the caller are all refused before `make`; a commit-clock build records the tree's commit time; a legacy row builds by its two pins |
| `test_kernel_repro` | stamps alone are `reproduced`; a byte elsewhere, another size, or a carrier beyond its stamp is not; another length is `incomparable`; an object that differs in debug information alone is the same object |
| `test_kernel_modules` | `ship` stages from a stamped build of the generation; an unstamped directory, another recipe, another `Image`, another vermagic each refuse with nothing staged |
| `test_kernel_room` | the current family and one in progress stay, an older one is stale; a dry run touches nothing; `--apply` removes a stale family with its `-update` and `-wifi` satellites and nothing else - a satellite stamped for another generation, a hand-made directory, a symlink and a file stay and are named; a family written a moment ago is in use; without exactly one current row nothing is judged and an apply is refused; a directory whose stamp moved since it was listed stays; `prepare` refuses when what stays and a generation do not fit the budget |
| `test_kernel_registry` | two rows current, none, a current row that is not the slot's, a ledger generation without a row, a recipe that is not its parts' hash, an unpinned row not retired, and an edit of what is written once each fail |

The existing tests that changed with the tools: `test_image_build` (the
refusal at `--kernel-src`, `--gen` for the kernel stage, the record handed
to the update-kernel stage), `test_pmic_overlay` (a generation's build
directory), `test_deploy` (the registry's image). `test_board_dts`'s
`AS_BUILT` pin stayed and is the `D` the tools compute.
`test_kernel_patch` comes with T6.

## 8. Documents that change at landing

| document | change |
|---|---|
| [p1-build.md](../archive/runbooks/p1-build.md) | section 3 is the managed path - `prepare`, then `kernel_build.sh --gen` - and the base tree is no longer an input |
| [image-build.md](../runbooks/image-build.md) | `--gen` is the registry's label; the rule that modules come from the build that made the `Image` is T8's to enforce |
| [build-environment.md](build-environment.md) | names the managed layout, not the V4 lab's directories |
| [boot-image-signing.md](boot-image-signing.md) | the signer's tree is derived from the pinned tarball, and how to restore it when it is gone |
| [ADR-0041](../adr/0041-g18-one-field-profile.md) | one erratum in Context: the proof of 2026-11-24 was one-time; the gate is ADR-0046 |
| `tools/TOOLS.tsv`, `tests/TESTS.tsv` | one row per new tool and test module |
| `sources.lock`, `toolchain.lock` | the base row; real versions for the cross compiler and binutils |
| `configs/kernel/generations.tsv`, `configs/kernel/base-derivation.tsv` | the registry and the attribution of the base |
| `project-state.md`, `CHANGELOG.md` | a bullet and an entry for the landing, in the same change; the checklist is frozen at 75 rows and has no row for a build gate |
| `AGENTS.md` | no new rule; it is at 194 of its 200 lines |

## 9. Migration

### 9.1 Order

1. T1: re-derive, compare, attribute, register (9.2).
2. The series gains the DTB hook as its next patch; T2 and T3 land; the
   registry is bootstrapped (4.4).
3. g19 is reproduced through the managed path (9.3); the layout is migrated
   (9.4).
4. T4 to T10, each with its tests.

### 9.2 Re-deriving the base, and what counts as accepted

Inputs: the two pinned tarballs. The fork's is
`openwrt-mt6990-lg6851f-main.tar.gz`, sha256 `68e1be16...`; a later codeload
download is *not* byte-identical to it (one taken on 2026-11-28 hashes to
`287dc0c5...`), so the pinned copy is the only admitted input.

Procedure: `derive --on-failure record`, then `compare` against
`/root/v5-kernel`. Every line of the report gets a row in
`configs/kernel/base-derivation.tsv`:

| kind | meaning | example |
|---|---|---|
| `leftover` | something the V4 lab steps added | the board DT of 2026-11-08; the DTB hook line |
| `patch-failure` | a patch the V4 run did not apply, or applies today and did not then | to be read off `patch_failures.txt` of 2026-11-01 if it survives, else marked undated |
| `environment` | a different `patch` or `tar` writing different bytes | line endings, modes |

Accepted (Lead, 2026-11-28) when every difference has a row and the tree
prepared from the registered base as g19 reproduces `Image c32d1cdc...` and
`DTB cda415cc...` through the legacy clock.

**Result (2026-11-29).** The derived base has 97,847 entries against the
lab tree's 97,848 and differs in two, both `leftover`: the hand-edited
board DT and the DTB hook line. No patch failure, no environmental
difference. Both have their row, the hook is patch 0015, and the archive is
registered as `kernel-base-6.18.44-mt6990` (sha256 `9a01129e...`,
232,401,888 B; a second archive of the tree hashes the same). The
reproduction is section 9.3's.

### 9.3 g19, the legacy generation

g19 was built with the clock unset. To reproduce it the final version string
needs `Fri Nov 27 11:55:48 CST 2026` where the Makefile asks for `date`, the
built-in initramfs needs mtime 1795751516, and the temporary version header
must stay `# SMP `, which `KBUILD_BUILD_TIMESTAMP` would change. That is the
procedure of 2026-11-28 (three attempts; the record is in the evidence
directory); `kernel_build.sh` does it for a legacy row, from the pins in
its row.

**Result (2026-11-29).** `kernel_build.sh --gen g19` on the tree `prepare`
made gave the box's DTB byte for byte and the box's `Image` in every byte
but 40: its two GNU build-id notes. `kernel_repro.py compare` says
`reproduced: 2 build stamps differ, nothing else`. The 40 bytes have one
cause. The build-id is the linker's hash over the whole `vmlinux`, debug
information included, and the debug information names the build directory
(`DW_AT_comp_dir`: `/root/v5/kbuild/g19` here, `/root/v5-kbuild-g19` for
the build that is on the box). With the debug sections removed the two
`vmlinux` files differ in those 40 bytes and in nothing else; every object
is the same object but for its debug information and its build-id
(`usr/initramfs_data.o` included), and the image and the modules contain no
absolute source path (measured). So the tree, the recipe and the
registered base are right, and a path is not part of a kernel - but it is
part of a build-id. The managed layout is what makes a build-id repeatable
from now on: one directory per generation, under `/root/v5/kbuild/`.

### 9.4 Layout

| today | under the plan |
|---|---|
| `/root/v5-kernel` | `/root/v5/kernel/base` (extracted, read-only); the directory is removed once 9.2 is accepted |
| `/root/v5-kernel-g19` | `/root/v5/kernel/g19` |
| `/root/v5-kbuild-g19` | `/root/v5/kbuild/g19` |
| `/root/v5-kbuild-g19-update`, `-wifi` | `/root/v5/kbuild/g19-update`, `g19-wifi` |

A clean field build took 4 min 56 s on this host on 2026-11-28 (32 cores);
the tree is 1.7 GB and the build directory 8.4 GB with debug info. The old
directories are removed only after the managed g19 has reproduced the two
hashes. **Not done:** the managed g19 reproduced the DTB's hash and the
Image's but for its two build-id notes (9.3), so by that rule the old
directories stay until the Lead judges those 40 bytes. Object by object
there is nothing left to judge: the two builds have no stamp carrier that
differs. `/root/v5-kernel`
(the lab base) is no longer an input of anything; `/root/v5-kernel-g19`
and `/root/v5-kbuild-g19` are the tree and the build of the generation on
the box.

## 10. Rollback at each layer

| to undo | do | cost |
|---|---|---|
| one kernel change | `git revert` the commit that changed the patch, prepare again | one `prepare` |
| a tree | `prepare --gen g<N> --at <commit> --replace` | one `prepare` |
| a dirty or damaged tree | the same: it is never repaired | one `prepare` |
| a build directory | `kernel_build.sh --fresh` | one clean build |
| an image | build again from the commit; with the clock pinned the result is the same bytes | one build |
| what slot A holds | deploy the earlier signed bundle, as today | one deploy |

## 11. Interim guards, until section 13 has landed

Manual, reversible, none of them a tool:

The tools of section 5 now make these checks; what is left is what they do
not cover.

1. Never pass `/root/v5-kernel` as `--src` or `--kernel-src`. The tools
   refuse it (it has no manifest), and it is no longer an input of
   anything.
2. The entry check is one command, and it is the build's own:
   `python3 tools/build/kernel_generation.py verify --dir <tree> --gen g<N>`.
   Do not build around it (`make O=` by hand): a build directory made that
   way carries no stamp, and no module will ship from it.
3. Before taking a module from a build directory by hand, check that its
   `arch/arm64/boot/Image` hashes to the registry's; `pmic_overlay.py`
   does this for the image.
4. A build that must finish on a loaded host: `JOBS=10`, and let go of the
   page cache while it runs (the evidence directory's `lowmem.sh` is the
   shape; no tool has a switch for it). The result does not depend on
   `JOBS`; whether the build survives does (finding 19).

## 12. Non-goals and open items

Not in this plan: the kernel tree in git in any form; `CONFIG_MODVERSIONS`;
a change to the bundle manifest or the signing flow; a kernel build in CI,
which has neither the tarballs nor the toolchain (CI checks the registry's
shape); the module ABI beyond vermagic and symbol closure, which is what
`T` in `K` and one build directory per generation make sufficient.

Open:

- Whether the re-derived base reproduces g19: it does, but for the two
  build-id notes (9.2 and 9.3).
- Where pinned tarballs live: `_local/sources/` since 2026-11-29 holds the
  two inputs and the registered archive; the older copies are history.
- Whether `docs/archive/runbooks/p1-build.md` section 2.1's `HOSTCFLAGS` shim is still needed:
  `kernel_build.sh` does not pass it and the tree builds.
- The update kernel's initramfs is already deterministic; whether its
  busybox and usign inputs need the same identity treatment is a separate
  question.
- **The build-id and the build directory.** A build-id repeats only in the
  directory it was made in. `-ffile-prefix-map` for the build directory in
  `kernel_build.sh` would make it independent of the directory, at the
  price of changing every build-id once. That is a decision for the Lead:
  it changes bytes in the `Image`.
- **`KBUILD_BUILD_USER` and `KBUILD_BUILD_HOST` are not pinned.** The
  banner carries them (`root@<host>` on this workstation, as g19's did);
  the build refuses them set in the environment and records them in
  `kernel-build.json`, but another user or another machine builds another
  banner. Pinning them is the same kind of decision as the clock, and
  changes bytes of the banner; it was never put to the Lead.
- **T6** (`kernel_patch.py cut`) and **the layout move** (9.4) are not
  landed.
- The five WiFi modules are pinned by hash to a set built by hand
  (`wifi-modules-g18`); their provenance is a comment in
  `wifi_overlay.py`, not a registry row.
- **The signer.** `tools/build/mtk_sign.py` is the signer; the cert1 block
  and the IMAGE test key come from the fork tarball, hash-checked when
  restored. The vendor `sign_flow.py` and its Python 3.10 pin are legacy and
  no longer in the build path. Signing is still a session's own step, outside
  `image_build.py` and outside the chain of records: the signed image reaches
  the registry through `kernel_generation.py signed`, by the hash of the file.

## 13. Landing plan and acceptance

Each step is one pull request on a `feat/` or `docs/` branch, host-side only.
The plan itself does not touch the device: the first generation built under
this ADR is itself a generation, with its signing window and its soak. The
Lead then asked for that generation in the same round, and it is g20: g19's
recipe (an equal tree digest) under the commit clock, built by these tools.
It went on the box on 2026-11-29 with `5.0.0-alpha.41.dev.1`, so its soak
runs from that deploy.
Times are *estimates*.

| step | content | accepted when | time |
|---|---|---|
| 1 | ADR-0046 and this document | the doc gates pass | done 2026-11-28 |
| 2 | T1; the compare report; `base-derivation.tsv`; the `sources.lock` row; the DTB hook patch | every difference has a row; the base row is in the lock; `test_kernel_base` refuses | done 2026-11-29 |
| 3 | T2, T3, the registry and its bootstrap, T10 | the refusals of the matrix run on fixture trees; g19 prepared from the registered base reproduces both hashes; the g19 and g18 rows exist | done 2026-11-29, with one reservation: the `Image` reproduces but for its two build-id notes (9.3) |
| 4 | T4, T5, T7, T9; the document changes of section 8 | the near-miss's own command line is refused at `--kernel-src`; two builds of one commit are byte-identical; `compare` returns `reproduced` on g19 with its two stamps | done 2026-11-29: the command line is refused at `--kernel-src` (`test_image_build`); g20, built twice in the same directory, is byte-identical (`ecce0d80...`); `compare` says `reproduced` on g19, with its two stamps and object by object |
| 5 | T6, T8; the layout move; the old directories removed | a patch cut from an edit prepares and builds; `ship` refuses a foreign build directory; the moved g19 still reproduces | T8 done 2026-11-29; T6 and the move are open |

The acceptance the whole plan hangs on is step 3's: the same command that
rebuilt p25's kernel by hand on 2026-11-28, run on a tree the tools made,
with no hand-made shim.

## 14. Decisions

Of 2026-11-28, unless a row says otherwise.

| question | decision | declined |
|---|---|---|
| form of the base | re-derive it from the pinned tarballs, compare, register; archive after | archive the existing tree as it stands; a read-only attribute only |
| what passes the comparison | every difference attributed and recorded | strict file equality; judge by the rebuilt image alone |
| owner of a generation | a new `configs/kernel/generations.tsv` | more columns in `VERSIONS.tsv`; no registry |
| the clock | `KBUILD_BUILD_TIMESTAMP` is the HEAD commit time | no pin, a comparator only; a timestamp passed by hand |
| a failed check | a stop, with no switch | a `--allow-unmanaged` switch; warn for one generation |
| layout | a managed root for trees and build directories | rename the base only; leave every path |
| first-phase scope | core plus the registry, the clock and comparator, the patch tool, and the module checks and release | a smaller first phase |
| document form | an ADR plus this reference | one ADR; a reference without an ADR |
| the fork's own patches at fuzz 0 (2026-11-29) | applied as OpenWrt's build applies them, a failing hunk a stop; fuzz 0 is the V5 series' rule | editing the fork's patches to make them apply strictly |
| what the clock is pinned to (2026-11-29) | the commit time of the tree's commit, the one `prepare` recorded | the commit time of whatever `HEAD` is when the build runs: a commit that does not touch the recipe would then change the `Image` |
| a generation built before the ADR whose recipe is not on record (2026-11-29) | a retired, legacy row with every digest `-` | an empty registry for g18, which `VERSIONS.tsv` names |
