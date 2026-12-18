# The V6 OpenWrt overlay: one pin, one registry, one entry point

> **Conclusion.** The V6 base tree is a pinned official `openwrt/openwrt` tree
> (`openwrt-upstream`) plus the rows of [`target/overlay.tsv`](target/overlay.tsv). `scripts/v6_prepare_tree.sh` is
> the only thing that creates or changes it; a manual edit to a prepared tree
> is a defect, not a shortcut ([ADR-0066](../docs/adr/0066-base-tree-pin-and-declarative-overlay.md)).

## What is pinned, and where

| What | Owner |
|---|---|
| The base tree: one commit, its digest and its git tree id | the `openwrt-upstream` row of [`sources.lock`](../sources.lock) |
| The three upstream feeds, each at a full commit | [`feeds.lock`](feeds.lock) |
| Every change the overlay makes to the base tree | [`target/overlay.tsv`](target/overlay.tsv) |
| The board DT | [`board/lg6151m/mt6990-fiberhome-lg6151m.dts`](../board/lg6151m/mt6990-fiberhome-lg6151m.dts) |
| The two changes the V6 tree makes to it | [`kernel/dts/v6-overlay.patch`](kernel/dts/v6-overlay.patch) |
| The board kernel patches | [`patches/kernel/`](../patches/kernel/) |
| The kernel series the tree receives, and where each patch goes | [`kernel/series.map`](kernel/series.map) |
| The sysupgrade platform hooks | [`target/base-files/lib/upgrade/platform.sh`](target/base-files/lib/upgrade/platform.sh) |
| The SoC & platform kernel config fragment | [`target/config-6.18-mt6990.fragment`](target/config-6.18-mt6990.fragment) |
| The board peripheral kernel config fragment | [`target/config-6.18-lg6151m.fragment`](target/config-6.18-lg6151m.fragment) |
| The field hardening kernel config fragment | [`target/config-6.18-hardening.fragment`](target/config-6.18-hardening.fragment) |
| Kernel config synthesizer & `.config` bridge | [`tools/build/v6_kernel_config.py`](../tools/build/v6_kernel_config.py) |
| The device definition block | [`target/mt6990/image-mt6990.mk`](target/mt6990/image-mt6990.mk) |
| The build seed | [`configs/lg6151m-v6.defconfig`](configs/lg6151m-v6.defconfig) |
| The pinned LuCI theme | the `luci-theme-aurora-1e0488f3` row of [`sources.lock`](../sources.lock) |

`openwrt/VERSION` and `openwrt/target/dts/` are not tracked: the first is a
generated value, and the second was a copy of the board DT this repository
already holds. `openwrt/target/patches-6.18/` does not exist any more: the
kernel series is declared once in `openwrt/kernel/series.map`, and every patch
in it is a copy of a file under `patches/kernel/`. The board DT is composed the
same way: the entry point copies `board/lg6151m/*.dts` and applies
`kernel/dts/v6-overlay.patch`, which carries the two changes the V5 kernel made
with `0010` and `0012` (the Type-C connector and the upstream `pwm-leds`
binding), and the composition is byte-identical to the DT the box runs.
`tools/check/v6_single_source_check.py` refuses a file under `openwrt/target/`
that no registry row names, a patch under `patches/kernel/` that the series map
forgets, and any file under `openwrt/` that is byte-identical to another.

## The commands

```sh
# What --from-zero would do, from the lock rows and the registry; writes nothing.
bash openwrt/scripts/v6_prepare_tree.sh --plan

# Fetch, verify, unpack into a new directory, apply every registry row,
# generate feeds.conf, install the feeds and run make defconfig.
bash openwrt/scripts/v6_prepare_tree.sh --from-zero --dest <dir>

# Synthesize target kernel config and bridge CONFIG_KERNEL_* in an existing tree.
bash openwrt/scripts/v6_prepare_tree.sh --kconfig-only --dest <dir>

# Recompute everything --from-zero derived and refuse a difference.
bash openwrt/scripts/v6_prepare_tree.sh --verify --dest <dir>
```

`--from-zero` refuses a destination that already exists; it never patches a
tree. `--dest` defaults to `$OWRT_DIR` (default `/root/v6-openwrt/openwrt`),
and a destination under `/mnt` is refused unless `--allow-drvfs` is given: a
9p/drvfs mount makes every kernel target take minutes (v2.3 decision 2).
`--archive <tarball>` uses a local copy instead of downloading the pin.

The compiler a build uses is the tree's own, under `staging_dir/toolchain-*`.
Its directory name and the gcc, binutils and musl versions behind it are
recorded in `toolchain.lock` by `tools/build/v6_toolchain_identity.py`, which
reads them from the prepared tree; nothing is typed by hand, `v6_pin_check`
refuses a lock without them, and `v6_build_fast.sh --check-toolchain` compares
the lock with the tree before a build (ADR-0066 decision 2).
`--feed <dir>` mounts a local feed as `src-link lg6151m <dir>`; without it the
tree holds the base and the upstream feeds only, and the script says so and
`--verify` records it.

## What each check proves

- **The custodied archive** is checked by its sha256 against the lock row,
  and by the commit identity below.
- **A downloaded archive** is checked by the pinned commit's identity: the
  pax `comment` header must equal the pinned commit, and a git tree hash of
  the unpacked directory must equal the `tree=<sha>` note in the lock row.
  The script prints which check it used.
- **The overlay** is checked by `v6_single_source_check` before a change
  lands: every row names a real source and a reason, and every tracked file
  under `openwrt/target/` is the registry or a source a row names.
- **`--verify`** recomputes `version` from the pin, `feeds.conf` from the
  feed lock, every copied or appended file from its source, the feed
  checkouts at their pinned commits, the installed packages, the target
  selection the seed asks for, and the absence of the exclusion list. It does
  not compare `.config` as a whole: `make defconfig` is the tree's own build
  configuration, not an input. A manual edit to a base-tree file the overlay
  does not touch is caught by preparing again and comparing manifests, not by
  `--verify`.

The exclusion list is `lg6851f_sign_tool/`, `private-key.pem`,
`public-key.pem`, and any directory whose name contains `成功包`. The
vendor sign-tool subtree carries private test keys and a signed reference
image; none of it is a build input ([ADR-0066](../docs/adr/0066-base-tree-pin-and-declarative-overlay.md),
sources.lock's `vendor-sign-tool` row).

## The registry

One row per change, with four columns: `path` in the tree, `kind`, `source`
and `reason`. A source is a tracked path (`file:`), a lock row (`lock:`), a
derived value (`derived:`), or a removal pattern (`pattern:`). The eleven
mutations of the old script become the rows in the order the script applies
them: remove the foreign `lg6851f` files, replace `platform.sh`, copy the
board DT, copy the board patches, rewrite the mt76 patch, append the kernel
config lines, append the device definition, unpack the pinned theme, write
`version`, write `feeds.conf`, and install the feeds. The seed and the
`make defconfig` that follows are two more rows, not mutations of the base
tree's content.

Where a copy was byte-identical to a single source, the row names that source
and the name the tree gives it: the board DT comes from `board/` and the
twelve board patches from `patches/kernel/` through the series map. The series
map is the only declaration of the kernel patch set: it carries the five TX
patches that `989-*` had compressed into one (decision 4 of the v2.3 plan), so
the consolidated copy is gone and no patch is carried twice. The mt76 patch is
the path-rewritten form of `patches/kernel/0001`, and its row names that source
and the rewrite.

## Deliberately not here yet

- **The local feed.** The five LG6151M packages are a later phase; they
  are not tracked under `openwrt/`. `--feed <dir>` mounts a feed from a
  checkout that already has it, and without it `make defconfig` loses those
  five packages and the LuCI application menu they install.
- **The build driver.** `v6_build_fast.sh`, the image assembly, the boot
  image and signing are not part of this change. A prepared tree is an input
  to them, not an image.
- **A public mirror of the base tarball.** The row's digest is the custodied
  copy's; a mirror needs the legal review ADR-0066 decision 2 describes.

## What a prepared tree is not

It is not a git tree and it never enters this repository. `make defconfig`
writes `.config`, `tmp/` and `logs/`; a build writes `build_dir/`,
`staging_dir/` and `bin/`. Those are build products, and a comparison of two
preparations excludes them together with the feed clones' `.git` metadata and
their `*.tmp` update directories.
