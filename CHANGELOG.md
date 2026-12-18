# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [6.0.0-alpha.1] - 2026-12-18

- **V6 alpha.1 checkpoint (`6.0.0-alpha.1`)**: functional parity complete across all `must` requirements (`61/75` rows done, `0` functional `must` rows open; 7 long-run/measurement `must` rows scheduled for beta).
- **Platform & Services**:
  - OpenWrt-native `ubus` state bus and `lg6151m-health` plane (`lg6151m.health.v1`, `lg6151m.state.v1`) with exact-instance `procd` supervision judgment.
  - `lg6151m-watchdog` (`mtk-wdt`), `lg6151m-time` (client-only `sysntpd` with explicit unsync state), `lg6151m-wanprobe` (multi-WAN active gateway blackhole probing), and MT6361 power key + per-slot `lg6151m-reset` with LED hold feedback (`hw.keys`).
  - Default-on dual-band Wi-Fi 7 (`LG6151M-2.4G` / `LG6151M-5G`, WPA2/WPA3-SAE, factory `fh_data` EEPROM) and clean SIM hot-swap redial with live 5G signal LED telemetry.
- **Security & Supply Chain**:
  - Key-only SSH, first-boot root password gate, 16-method `luci.lg6151m` RPCD ACL parity, opt-in forced HTTPS (`HSTS max-age=600`), and modem-supplied DNS only.
  - Full `licenses.manifest`, SPDX SBOM (`sbom-v6.spdx.json`), and `v6-cve-view.tsv` audit integration in `v6_build_fast.sh --audit`.
- **Kernel & Hardware Stability**:
  - Single-source-of-truth kernel config fragments (`tools/build/v6_kernel_config.py`) with Cortex-A55 errata (`1024718`, `1530923`, `2441007`) and fail-closed stale diagnostic flag guard.
  - Fixed MT6990 Frame Engine unconfigured PPE0/PPE1 low-DRAM (`0x80000000..0x80017fff`) corruption by disabling PPE0 and confining PPE1 to `MD_TOAP_BYP` on a safe dummy FOE table (`0022`).
  - Fixed MT6990 TX GIC IRQ masking across `mtk_stop()`/`mtk_open()` (`0023`), eliminating the 9-second `NETDEV WATCHDOG` reset loop.
  - Retired the temporary SLUB `folio_put()`/`__free_pages_prepare()` diagnostic guards (`0022`/`0023`) following the PPE0/PPE1 root-cause fix.

## [6.0.0-alpha.1.dev.1] - 2026-12-13

- **`main` now builds V6, and only V6** ([ADR-0060](docs/adr/0060-v6-openwrt-base-and-platform-split.md),
  decision D11). The root `VERSION` names a V6 dev build; `release/5.0` remains the
  V5 line (`5.0.0-beta.1` there), so a `5.x` image comes from that branch and never
  from here. `openwrt/scripts/v6_build_fast.sh` reads this file, so an image's
  `version=` and `lg6151m-upgrade status` report the same string.
- The V5 userspace left `main` ([#52](https://github.com/chr431/fiberhome-lg6151m-firmware/pull/52)):
  services, rootfs, configs, packages and the V5 build chain are on `release/5.0`,
  and `docs/archive/` keeps the documents `main` still links.
- The V6 kernel series is declared once in `openwrt/kernel/series.map` (12 carried
  patches, 5 split back out of the `989-*` consolidation, 3 reasoned non-carried
  rows) and the board DT is composed from `board/` plus one overlay patch; both
  compose byte-identically to what the box runs today.
- The V6 cross toolchain's identity (gcc 14.4.0, binutils 2.46.1, musl 1.2.6) is
  recorded in `toolchain.lock` from the prepared tree, never typed by hand.
## [5.0.0-beta.1] - 2026-12-09

- **First public beta release (`5.0.0-beta.1`).**
  - From-zero bit-for-bit reproducible full-image build ([ADR-0059](docs/adr/0059-reproducible-from-zero-release-images.md)): `tools/build/image_build.py --from-zero` builds every userspace component, WiFi stack, and `/vendor/etc/md` from `sources.lock` pins and tracked sources without any prebuilt baseline image; `tools/build/verify_repro.py` verifies byte-identical `rootfs.squashfs` and `sbom.spdx.json` across independent builds; `tools/build/Dockerfile` provides a hermetic build environment.
  - Open-source modem operator data (`tools/build/md_data_build.py`): generates `/vendor/etc/md` (`apncfg`, `plmn/TS25`, DER `cacerts`) at build time from `lineage-apn-2842825e`, `mbpi-20261111`, and `ca-certificates` with all APN credentials stripped, eliminating runtime reliance on `vendor-md.sq` or stock `p39`.
  - Release signing ([ADR-0058](docs/adr/0058-release-signing.md)): `release.py` signs `manifest.json` with `v5-release-2026` (`manifest.json.sig`); `repocheck --release` enforces signed manifests and annotated tags from `5.0.0-beta.1` onward; `tools/verify_release.py` verifies downloaded artifacts offline.
  - Keyless release images: `prod` images carry no baked SSH login keys; operators configure their own `authorized_keys` at `/data/v5/etc/authorized_keys` (staged by `v5ssh-keys` or via the GUI **SSH access** page).
  - Source-first firmware stack: Linux `6.18.44-v5`, `mt7996e` WiFi 7 MLO + per-board factory EEPROM from `fh_data`, source-built modem control/RPC/FS stack (`v5modemd`, `v5rpcd`, `v5mdfs`, `v5mdboot`), `v5netd` + `nftables` SW flowtable offload + `v5statsd` ctnetlink accounting, `v5webd` GitHub Primer UI, and symmetric A/B signed OTA updates (`v5update`).

## [5.0.0-alpha.47] - 2026-12-07

- Pre-beta internal milestone baseline before public repository initialization (multi-core GICv3 IRQ affinity via `v5irq`, `nftables` SW `flowtable` offload with `v5statsd` `ctnetlink` accounting, and SquashFS ZSTD level 19 rootfs compression).
