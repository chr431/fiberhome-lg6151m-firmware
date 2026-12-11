# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [5.0.1] - 2026-12-12

- **Closeout release (`5.0.1`) over the `5.0.0-beta.1` payload.**
  - No change under `src/`, `rootfs/`, `board/`, `patches/` or `configs/`
    since `5.0.0-beta.1`: `git diff --stat v5.0.0-beta.1..HEAD -- src/ rootfs/
    board/ patches/ configs/` is empty. The artifacts differ only in version
    identity; the per-file comparison and its acceptance rule are in
    [the release notes](docs/releases/v5.0.1.md).

## [5.0.0] - 2026-12-11

- **GA release (`5.0.0`)**, promoted from `5.0.0-beta.1` after 24 h soak verification.
  - No changes under `src/`, `rootfs/`, `board/`, `patches/` or `configs/` since
    `5.0.0-beta.1`; the nine commits between the two tags are CI maintenance,
    documentation, test infrastructure, and one build-planning fix in
    `tools/build/hostapd_build.py`.

## [5.0.0-beta.1] - 2026-12-09

- **First public beta release (`5.0.0-beta.1`).**
  - From-zero bit-for-bit reproducible full-image build ([ADR-0059](docs/adr/0059-reproducible-from-zero-release-images.md)): `tools/build/image_build.py --from-zero` builds every userspace component, WiFi stack, and `/vendor/etc/md` from `sources.lock` pins and tracked sources without any prebuilt baseline image; `tools/build/verify_repro.py` verifies byte-identical `rootfs.squashfs` and `sbom.spdx.json` across independent builds; `tools/build/Dockerfile` provides a hermetic build environment.
  - Open-source modem operator data (`tools/build/md_data_build.py`): generates `/vendor/etc/md` (`apncfg`, `plmn/TS25`, DER `cacerts`) at build time from `lineage-apn-2842825e`, `mbpi-20261111`, and `ca-certificates` with all APN credentials stripped, eliminating runtime reliance on `vendor-md.sq` or stock `p39`.
  - Release signing ([ADR-0058](docs/adr/0058-release-signing.md)): `release.py` signs `manifest.json` with `v5-release-2026` (`manifest.json.sig`); `v5check --release` enforces signed manifests and annotated tags from `5.0.0-beta.1` onward; `tools/verify_release.py` verifies downloaded artifacts offline.
  - Keyless release images: `prod` images carry no baked SSH login keys; operators configure their own `authorized_keys` at `/data/v5/etc/authorized_keys` (staged by `v5ssh-keys` or via the GUI **SSH access** page).
  - Source-first firmware stack: Linux `6.18.44-v5`, `mt7996e` WiFi 7 MLO + per-board factory EEPROM from `fh_data`, source-built modem control/RPC/FS stack (`v5modemd`, `v5rpcd`, `v5mdfs`, `v5mdboot`), `v5netd` + `nftables` SW flowtable offload + `v5statsd` ctnetlink accounting, `v5webd` GitHub Primer UI, and symmetric A/B signed OTA updates (`v5update`).

## [5.0.0-alpha.47] - 2026-12-07

- Pre-beta internal milestone baseline before public repository initialization (multi-core GICv3 IRQ affinity via `v5irq`, `nftables` SW `flowtable` offload with `v5statsd` `ctnetlink` accounting, and SquashFS ZSTD level 19 rootfs compression).
