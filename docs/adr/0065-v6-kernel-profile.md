# ADR-0065: the V6 kernel profile - one field profile, carried hardening, fail-closed merge, and DTS convergence

Status: **accepted 2026-12-12**

Amended 2026-12-16: single-source-of-truth kernel config synthesis (`tools/build/v6_kernel_config.py`).
All V6 kernel switches are now owned exclusively by three non-overlapping fragments
(`openwrt/target/config-6.18-mt6990.fragment`, `openwrt/target/config-6.18-lg6151m.fragment`,
`openwrt/target/config-6.18-hardening.fragment`), removing the monolithic static
subtarget config and removing all `CONFIG_KERNEL_*` declarations from
`openwrt/configs/lg6151m-v6.defconfig`. `v6_prepare_tree.sh` and `v6_build_fast.sh`
both synthesize `mt6990/config-6.18` deterministically, bridge any symbol controlled by
OpenWrt's `Config-*.in` into `.config` fail-closed (preventing silent overrides such as
`CONFIG_ARM64_MTE` under KASAN or `DEVMEM`/`DEVTMPFS`/`PERF_EVENTS`/`PAGE_POOL_STATS`),
and enforce `v6_image_audit.py --kernel-profile` across all three fragments on every kernel build.
Adjudicated symbols: enabled Cortex-A55 r2p0 errata (`1024718`, `1530923`, `2441007`);
removed Cortex-A53-only errata (`819472`, `824069`, `826319`, `827319`, `843419`), dead/forced
symbols, `DMATEST`, `PCI_DEBUG`, temporary SLUB/VM debug flags (`DEBUG_VM`, `SLUB_DEBUG_ON`),
and `CMDLINE_OVERRIDE` (`is not set`); set `DEVMEM` off explicitly; retained `ARM64_MTE`
and `SLUB_DEBUG` in the field profile (`--diag-fragment` isolates temporary diagnostics).

Amended 2026-12-18: removed `CONFIG_ARM64_MTE=y` from `openwrt/target/config-6.18-hardening.fragment`
(OpenWrt's `config/Config-kernel.in` defines `KERNEL_ARM64_MTE` as promptless `def_bool n`
selected only under `KERNEL_KASAN_HW_TAGS`, so `make defconfig` always forced
`# CONFIG_KERNEL_ARM64_MTE is not set`, and MT6990 Cortex-A55 is ARMv8.2-A without ARMv8.5 MTE).
Added a fail-closed stale-diagnostic guard in `tools/build/v6_kernel_config.py` so leftover
`CONFIG_KERNEL_KASAN=y`, `CONFIG_KERNEL_DEBUG_VM=y`, `CONFIG_KERNEL_SLUB_DEBUG_ON=y`, or
`CONFIG_KERNEL_DMA_API_DEBUG=y` in OpenWrt `.config` are refused unless explicitly requested via
`--diag-fragment`.

Amended 2026-12-13: the profile is measured against a real build.
`build_dir/.../linux-6.18.44/.config` from the 2026-12-11 18:32 kernel build
carries 69 of the 75 fragment symbols; the six it does not set are exactly the
hardening fragment, committed 2026-12-12 19:23, after that tree was prepared -
so the build predates the profile rather than contradicting it. Two fragment
lines name symbols this kernel does not define (`USB_MTU3_HOST`,
`USB_MTU3_DUAL_ROLE`): their "is not set" intent holds vacuously. The
comparison is now a mode of the audit (`v6_image_audit --kernel-profile`), and
`tests/unit/test_v6_kernel_profile.py` runs it in the nightly tier.

## Context

[ADR-0041](0041-g18-one-field-profile.md) settled V5's kernel governance around
one `field` profile (no `dev`/`prod` split), carried hardening (`80-hardening.conf`),
and fail-closed config merging. [ADR-0063](0063-generation-model-by-reference.md)
states that V5's `configs/kernel` hardening decisions migrate into the V6 kernel
profile before V5's kernel governance leaves `main`.

Measured on 2026-12-12 against the pinned `openwrt-mt6990` tree
(`target/linux/generic/config-6.18` and `target/linux/mediatek/mt6990/config-6.18`):

- The OpenWrt base sets `CONFIG_DEBUG_INFO=y`, `CONFIG_PSTORE_RAM=y`,
  `CONFIG_RANDOMIZE_BASE=y`, `CONFIG_STRICT_KERNEL_RWX=y`, and
  `CONFIG_STRICT_MODULE_RWX=y`, while leaving `CONFIG_STACKPROTECTOR`,
  `CONFIG_STACKPROTECTOR_STRONG`, `CONFIG_ARM64_MTE`,
  `CONFIG_BUG_ON_DATA_CORRUPTION`, `CONFIG_INIT_ON_ALLOC_DEFAULT_ON`,
  `CONFIG_SHUFFLE_PAGE_ALLOCATOR`, and `CONFIG_DEBUG_WX` unset (`# ... is not set`).
- `openwrt/scripts/v6_prepare_tree.sh` previously merged
  `openwrt/target/config-6.18-lg6151m.fragment` using `append-missing-lines`,
  which appends any non-identical line verbatim without checking whether the
  target already defines the same symbol with a different value (last-writer-wins
  rather than fail-closed).
- Comparing `board/lg6151m/mt6990-fiberhome-lg6151m.dts` against the V6
  prototype DTS shows five differences: two (`dr_mode = "peripheral"` and
  `pwm-leds`) are already carried by `patches/kernel/0010-*` and `0012-*`; the
  remaining three (`model`, dropping `init=/init` from `bootargs`, disabling
  unused LEDs/touch node, and `green:wan`/`green:wifi`/panel LED labels) cannot
  land on `board/lg6151m/` yet because `src/v5led`, `rootfs/init`,
  `tests/unit/test_board_dts.py`, and `tests/unit/p2_scenarios.py` on `main`
  still pin the V5 names until the platform rename and V5 userspace removal
  (ADR-0062, ADR-0063).

## Decision

1. **One V6 kernel profile (`field`), no `dev`/`prod` split.**
   V6 builds one kernel profile from the pinned `openwrt-mt6990` target config
   plus two tracked fragments in `openwrt/target/`:
   - `config-6.18-lg6151m.fragment` (board SPMI, GPIO LEDs, USB MTU3/Type-C)
   - `config-6.18-hardening.fragment` (carried V5 hardening:
     `CONFIG_STACKPROTECTOR=y`, `CONFIG_STACKPROTECTOR_STRONG=y`,
     `CONFIG_FORTIFY_SOURCE=y`, `CONFIG_STRICT_KERNEL_RWX=y`,
     `CONFIG_STRICT_MODULE_RWX=y`, `CONFIG_RANDOMIZE_BASE=y`,
     `CONFIG_RANDOMIZE_KSTACK_OFFSET=y`, `CONFIG_SLAB_FREELIST_RANDOM=y`,
     `CONFIG_SLAB_FREELIST_HARDENED=y`, `CONFIG_SHUFFLE_PAGE_ALLOCATOR=y`,
     `CONFIG_INIT_ON_ALLOC_DEFAULT_ON=y`, `CONFIG_BUG_ON_DATA_CORRUPTION=y`,
     `CONFIG_SECURITY_DMESG_RESTRICT=y`, `CONFIG_DEBUG_WX=y`,
     `CONFIG_ARM64_MTE=y`, and explicit `# CONFIG_KGDB is not set`,
     `# CONFIG_KEXEC is not set`, `# CONFIG_KEXEC_FILE is not set`,
     `# CONFIG_PAGE_OWNER is not set`).

2. **Fail-closed fragment merging (`merge-config-fail-closed`).**
   `openwrt/scripts/v6_prepare_tree.sh` and `openwrt/target/overlay.tsv` replace
   `append-missing-lines` with `merge-config-fail-closed`. For every symbol in
   a fragment:
   - if the target defines the same symbol with a different value (or contains
     conflicting definitions), preparation and `--verify` fail closed;
   - if the target already defines the symbol with the exact same value, no
     duplicate line is written (idempotent);
   - otherwise the line is appended to `target/linux/mediatek/mt6990/config-6.18`.
   Note that `mt6990/config-6.18` sits above `generic/config-6.18` in OpenWrt's
   config hierarchy, so placing hardening symbols in `mt6990/config-6.18`
   overrides generic defaults while failing closed on any board-level conflict.

3. **Board DTS convergence follows the platform rename and V5 removal.**
   `board/lg6151m/mt6990-fiberhome-lg6151m.dts` remains the single tracked DTS.
   Its remaining V5-coupled differences (`init=/init` in `bootargs`, V5 LED
   labels `lg6851f:*` / `5g_evb_voice`, and unused node disables) converge onto
   the V6 layout when `src/v5led` is renamed/updated and `rootfs/` leaves `main`
   under [ADR-0062](0062-platform-layer-and-naming.md) and
   [ADR-0063](0063-generation-model-by-reference.md), without breaking
   `test_board_dts.py` prematurely.

4. **What enforces this.**
   - `v6_prepare_tree.sh` implements `merge-config-fail-closed` in both
     `--from-zero` and `--verify`.
   - `tests/unit/test_v6_prepare_tree.py` includes host unit tests proving that
     a conflicting symbol fails closed and a matching symbol is idempotent.
   - `v6_single_source_check.py` gates `config-6.18-hardening.fragment` through
     `openwrt/target/overlay.tsv`.

## Consequences

- V6 carries V5's `field` hardening posture (including `STACKPROTECTOR_STRONG`,
  `INIT_ON_ALLOC_DEFAULT_ON`, and `BUG_ON_DATA_CORRUPTION`) with
  no `dev`/`prod` kernel split.
- Any future conflict in `mt6990/config-6.18` fails at tree-preparation time
  instead of silently taking the last line.
- `board/lg6151m/mt6990-fiberhome-lg6151m.dts` stays green against V5 unit
  tests until the platform rename and V5 userspace removal reach it.

## Alternatives

- **Keep `append-missing-lines` and rely on `make defconfig`.** Rejected: a
  conflicting line in `mt6990/config-6.18` is silent last-writer-wins and
  hides drift from reviewers.
- **Maintain separate V5 and V6 DTS files under `openwrt/target/`.** Rejected
  by [ADR-0066](0066-base-tree-pin-and-declarative-overlay.md) and
  [ADR-0063](0063-generation-model-by-reference.md): `board/lg6151m/` is the
  single tracked DTS source.
