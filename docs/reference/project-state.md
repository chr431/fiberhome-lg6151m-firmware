# Project state - the dated snapshot (2026-12-19)

> This is the public baseline snapshot complementing [AGENTS.md](../../AGENTS.md)
> section 3. [checklist-state.tsv](checklist-state.tsv) owns what is done (on a
> disagreement the checklist wins), and [VERSIONS.tsv](../../VERSIONS.tsv) records
> public release artifacts starting at `5.0.0-beta.1`.

- **V6 alpha.2 checkpoint on `main` (`6.0.0-alpha.2`, 2026-12-19; GUI: Aurora theme, 4-domain menu, uplink egress selector, first-boot auto-login; alpha.1 below it).** `main` builds
  V6 only ([ADR-0060](../adr/0060-v6-openwrt-base-and-platform-split.md),
  [ADR-0063](../adr/0063-generation-model-by-reference.md)):
  - **OpenWrt Base & Build Chain:** Pinned OpenWrt base tree and feeds
    (`sources.lock`, `openwrt/feeds.lock`, `toolchain.lock`), declarative
    overlay (`openwrt/target/overlay.tsv`, `openwrt/kernel/series.map`),
    single `board/lg6151m/` DTS + `v6-overlay.patch`, ADR-0065 `field` kernel
    profile with single-source fragments (`v6_kernel_config.py`, A55 errata,
    MT6990 PPE0/PPE1 low-DRAM fix, TX GIC IRQ rearm), and `v6_build_fast.sh`
    reading root `VERSION`.
  - **Platform & OpenWrt Packages:** Decoupled `src/` platform daemons
    (`lg6151m-*` via `lg_sink` ubus+syslog, [ADR-0062](../adr/0062-platform-layer-and-naming.md)),
    `lg6151m-slot` ([ADR-0061](../adr/0061-v6-update-chain.md)),
    `lg6151m-base-files` ([ADR-0064](../adr/0064-v6-security-baseline.md),
    `lg6151m-health`, `lg6151m-watchdog`, `lg6151m-time`, `lg6151m-wanprobe`),
    `lg6151m-hw` (including MT6361 power key & per-slot `lg6151m-reset`),
    `lg6151m-modem` (`B2=0`, SIM hot-swap redial), `luci-app-lg6151m`,
    `lg6151m.uplink.contract.v3` ([ADR-0067](../adr/0067-v6-uplink-auth-contract.md)),
    and `stocktrip` ([ADR-0068](../adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)).
  - **Governance Gates:** V5 userspace retired from `main`; `no_v5_identifiers`,
    `v6_boundary_check`, `v6_pin_check`, `v6_single_source_check`,
    `v6_security_check`, and `archive_freeze` enforce single-source and
    generation boundaries. Formal release signing and artifact registration in
    [VERSIONS.tsv](../../VERSIONS.tsv) remain deferred until V6 beta.
- **V5 Core frozen on `release/5.0` (`5.0.1`, 2026-12-12).** V5 Core (`5.0.0-beta.1`
  and `5.0.1`, signed by `v5-release-2026` `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`)
  is frozen on `release/5.0` for security fixes only; all functional `must` rows
  in [V5_PARITY_MATRIX.md](../archive/reference/V5_PARITY_MATRIX.md) were closed
  at `5.0.0-beta.1`.

- **Capability status:** 61 of 75 rows done (81.3%), weighted 83.7%,
  3 partial, 7 todo, 7 must rows open (0 blocked). Regenerate before
  quoting it: `python3 tools/checklist/checklist.py check`;
  `make checklist-views` for the page and the PNG in `out/checklist/`.
  61 rows are verified on real V6 hardware / CI (2026-12-13..14);
  remaining rows derive from [V6_PARITY_MATRIX.md](V6_PARITY_MATRIX.md).

**Maintenance rule: this section is a dated snapshot, not a description.** Any
change that moves a capability, closes or opens a gate, or ships a public
release updates the matching bullet and bumps the date in the heading in the
same pull request. When this section and the checklist disagree, the checklist
wins.
