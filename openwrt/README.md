# The V6 OpenWrt overlay: one pin, one registry, one entry point

> **Conclusion.** The V6 base tree is a pinned official `openwrt/openwrt` tree
> (`openwrt-upstream`) plus the rows of [`target/overlay.tsv`](target/overlay.tsv). `scripts/v6_prepare_tree.sh` is
> the only thing that creates or changes it; a manual edit to a prepared tree
> is a defect, not a shortcut (see [docs/architecture.md](../docs/architecture.md)).

## What is pinned, and where

| What | Owner |
|---|---|
| The base tree: one commit, its digest and its git tree id | the `openwrt-upstream` row of [`sources.lock`](../sources.lock) |
| The three upstream feeds, each at a full commit | [`feeds.lock`](feeds.lock) |
| Every change the overlay makes to the base tree | [`target/overlay.tsv`](target/overlay.tsv) |
| The board DT | [`board/lg6151m/mt6990-fiberhome-lg6151m.dts`](../board/lg6151m/mt6990-fiberhome-lg6151m.dts) |
| The two changes the V6 tree makes to it | [`kernel/dts/v6-overlay.patch`](kernel/dts/v6-overlay.patch) |
| The MT6990/board kernel patches (`9800..9999`, GPL-2.0) | [`target/mt6990/patches-6.18/`](target/mt6990/patches-6.18/) |
| The mt76 wireless driver patches (`NNN`, GPL-2.0) | [`target/mt76/patches/`](target/mt76/patches/) |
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
already holds. All kernel patches live under `openwrt/target/mt6990/patches-6.18/`
(using unique 4-digit `9800..9999` prefixes so they sort strictly after upstream
OpenWrt `001..978`) and all mt76 patches live under `openwrt/target/mt76/patches/`
(`NNN` prefixes). Both patch directories are **GPL-2.0 by derivation** from Linux
6.18.68 and OpenWrt; the full license text is in [../LICENSES/GPL-2.0](../LICENSES/GPL-2.0).
Domain ranges inside `target/mt6990/patches-6.18/` (gaps allowed, duplicate
prefixes and letter suffixes forbidden):

- `9800–9829`: SoC base (pinctrl, clk, pmdomain, spmi, i2c, pwm, mmc, thermal, nvmem, watchdog, input, ipi)
- `9830–9839`: Reserved (formerly unused `mt6990.dtsi`; board DT lives in `board/lg6151m/` + `v6-overlay.patch`)
- `9840–9879`: Ethernet / PCS / SGMII PHY / PPE / WED / HQoS / HWRSS
- `9880–9889`: PCIe / USB (`mtu3`, `phy-mtk-xsphy`)
- `9890–9909`: Modem / CCCI / DPMAIF
- `9910–9919`: Generic kernel fixes (`mm`, `sched`, `pstore`)
- `9920–9999`: Reserved / temporary diagnostics (with explicit removal criteria)

The board DT is composed by copying `board/lg6151m/*.dts` and applying
`kernel/dts/v6-overlay.patch`, which carries the two changes the V5 kernel made
(the Type-C connector and the upstream `pwm-leds` binding).
`tools/check/v6_single_source_check.py` refuses unregistered files under
`openwrt/target/`, empty or subdirectory-polluted patch directories, duplicate
or out-of-range patch prefixes, and byte-identical duplicates under `openwrt/`.
Pre-reform build trees holding legacy `980-*`..`997b-*` filenames must be
re-prepared with `--from-zero` so stale patch files are not left behind.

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
  feed lock, every copied file or directory from its source, the feed
  checkouts at their pinned commits, the installed packages, the target
  selection the seed asks for, the absence of upstream kernel-tarball shadows
  under `files-6.18/` (when `dl/linux-6.18*.tar.xz` is present), and the
  absence of the exclusion list (while allowing OpenWrt's own EC
  `private-key.pem` / `public-key.pem` APK build keys generated inside a built
  `CONFIG_USE_APK=y` tree). It does not compare `.config` as a whole:
  `make defconfig` is the tree's own build configuration, not an input. A manual
  edit to a base-tree file the overlay does not touch is caught by preparing
  again and comparing manifests, not by `--verify`.

The exclusion list is `lg6851f_sign_tool/`, `private-key.pem`,
`public-key.pem`, and any directory whose name contains `成功包`. The
vendor sign-tool subtree carries private test keys and a signed reference
image; none of it is a build input (see [docs/architecture.md](../docs/architecture.md),
sources.lock's `vendor-sign-tool` row).

## The registry

One row per declarative change applied by `v6_prepare_tree.sh`, with four
columns: `path` in the tree, `kind`, `source`, and `reason`. A source is a
tracked file (`file:`), a tracked directory (`dir:`), a lock row (`lock:`), or
a derived value (`derived:`). The current 18 rows in
[`target/overlay.tsv`](target/overlay.tsv) register the `mt6990` subtarget on
official `openwrt/openwrt`, copy the subtarget/drivers/patches/image/upgrade
files (refusing collisions in `copy-dir`), synthesize and sync the three
fail-closed kernel config fragments, unpack the pinned Aurora theme, write
`version` and `feeds.conf`, install feeds, patch LuCI `network.js`, and seed
and expand `.config`.

Three steps run directly inside `v6_prepare_tree.sh` outside the table:
`remove_exclusions()` strips archive exclusions before any row runs,
`apply_series()` installs `patches-6.18/` and `mt76/patches/` with numeric
prefix-collision refusal, and `apply_dts()` composes the board DT from
`board/lg6151m/*.dts` plus `kernel/dts/v6-overlay.patch`.

Where a copy was byte-identical to a single source, the row names that source
and the name the tree gives it: the board DT comes from `board/`, and the
kernel and mt76 patch directories are copied directly from
`openwrt/target/mt6990/patches-6.18/` and `openwrt/target/mt76/patches/` with
prefix-collision refusal in `v6_prepare_tree.sh`.

## Deliberately not here yet

- **A public mirror of the base tarball.** The row's digest is the custodied
  copy's; a mirror needs the legal review ADR-0066 decision 2 describes.

## What a prepared tree is not

It is not a git tree and it never enters this repository. `make defconfig`
writes `.config`, `tmp/` and `logs/`; a build writes `build_dir/`,
`staging_dir/` and `bin/`. Those are build products, and a comparison of two
preparations excludes them together with the feed clones' `.git` metadata and
their `*.tmp` update directories.
