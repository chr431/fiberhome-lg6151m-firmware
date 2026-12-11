# Reproducible full-image releases and minimal device dependencies: engineering design

> **Status: proposed (2026-12-09).** Engineering design companion to [ADR-0059](../adr/0059-reproducible-from-zero-release-images.md). Defines the dependency boundary, the from-zero build graph, the bit-for-bit reproducibility contract, and the full-image release verification pipeline.

## 1. Goals and non-goals

### Goals

1. **Legally redistributable full-image releases:** Every public release publishes complete, flashable images (`boot-<version>.img`, `rootfs-<version>.squashfs`, and symmetric A/B `update-<version>.v5u`) with full source/licence compliance under [legal-review.md](legal-review.md) and [release-signing.md](release-signing.md).
2. **Minimal non-redistributable and on-device stock dependencies:** Eliminate all build-time dependencies on stock rootfs images or prebuilt baselines, and minimize runtime reliance on stock-extracted data.
3. **Bit-for-bit from-zero reproducibility (modulo signatures):** Any contributor who clones the repository at a release tag and runs the pinned build environment produces byte-identical `rootfs-<version>.squashfs` and `boot-unsigned.img`.

### Non-goals

- Replacing immutable B0 silicon/bootloader partitions (`preloader`, `lk`, `tee`, `md1img`, `md1dsp`, coprocessors) or bypassing MediaTek's `cert1`/`cert2` boot verification ([boot-image-signing.md](boot-image-signing.md)).
- Eliminating per-unit hardware calibration (`fh_data:/wlan/e2p`) or modem NVRAM partitions (`nvcfg`, `nvdata`, `protect1`, `protect2`, `nvram`, `qraw`), which are unique to each physical board.

---

## 2. Dependency audit and minimization boundary

| Tier | Asset / Partition | Classification | Build-time use | Runtime use & minimization plan |
|---|---|---|---|---|
| **Tier 0** (Irreducible hardware floor) | B0 partitions (`preloader`, `lk_*`, `tee_*`, `md1img_*`, `md1dsp_*`, `spmfw_*`, `pi_img_*`, `dpm_*`, `medmcu_*`, `sspm_*`, `mcupm_*`) | Non-redistributable (`firmware.lock`) | Never | Read-only hardware boot/coprocessor partitions; never overwritten by V5. |
| **Tier 0** (Irreducible per-unit calibration) | `fh_data` (`p44:/wlan/e2p`, 7,680 B) | Device-unique ATE RF trim + MAC ([p4-wifi.md](../investigations/p4-wifi.md) E16) | Never | Mounted `ro,noload` at boot by `v5wifi-eeprom.sh` and immediately unmounted; falls back cleanly to upstream `mt7992_eeprom_23.bin` if absent. |
| **Tier 0** (Modem NVRAM & carrier DB) | `nvcfg`, `nvdata`, `protect1`, `protect2`, `nvram`, `qraw` (`p42`), `mcf1`, `mcf2` | Device-unique / B0 modem data | Never | Mounted directly by `v5modem-up.sh` (`mcf1`/`mcf2` as `ro,noload`); no stock rootfs required. |
| **Tier 1** (Minimizable stock extract) | `/data/v5/firmware/vendor-md.sq` (`p39:/vendor/etc/md`, 768 files, 48 KiB) | Non-redistributable (`firmware.lock`, [ADR-0049](../archive/adr/0049-modem-operator-data.md)) | Never | Not a boot gate. Automate one-time extraction during initial stock-to-V5 install before overwriting `p39`, and evaluate open-source APN/PLMN/CA replacement to eliminate even that extraction. |
| **Tier 2** (Redistributable upstream blobs) | `mt7992_*.bin` (13 files, `packages/p4-firmware-inventory.tsv`), `wireless-regdb` | `redistributable=yes` (`linux-firmware`, ISC) | Fetched from pinned `sources.lock` | Remove from `releases/baseline/`; fetch and hash-verify directly in `tools/build/fetch_inputs.py`. |
| **Tier 3** (Source-built system) | Kernel `6.18.44-v5`, DTB, `.ko` modules, BusyBox, OpenSSL, Dropbear, Lua, dnsmasq, nftables, iproute2, ca-certificates, usign, hostapd, OpenWrt compat plane, V5 C/Lua services | `sources.lock` + tracked repo source | Built from zero | Assembled into `boot-unsigned.img` and `rootfs.squashfs` with zero prebuilt base image. |

---

## 3. From-zero build architecture (eliminating `--base-image`)

Inspection of the current baseline squashfs (`rootfs-5.0.0-alpha.48.dev.10.squashfs`, 243 regular files) shows that every non-V5 file already has an upstream pin in [sources.lock](../../sources.lock), except for specific wiring gaps that must be closed to retire `--base-image` and `releases/baseline/`.

### 3.1 Missing recipes and unwired stages

| Component | Current state | Required change for from-zero build |
|---|---|---|
| `linux-firmware` (`mt7992_*.bin`) | Installed only via `releases/baseline/` | Add `linux-firmware` pin to `sources.lock`; teach `fetch_inputs.py` to extract and verify the 13 `mt7992_*.bin` files against `packages/p4-firmware-inventory.tsv`. |
| `libnl-3.7.0` | Pinned in `sources.lock`, no build script; `hostapd_build.py` defaults to `/root/wifi-src/libnl-inst` | Add `tools/build/libnl_build.sh` (static aarch64 musl); wire output prefix into `hostapd_build.py` and `image_build.py`. |
| `hostapd.mlo` (`hostap.git`) | `hostapd_build.py` requires manual git checkout via `--hostap-src` | Add deterministic `hostap.git` fetch/export at pinned commit `831364bf...` in `fetch_inputs.py` / `hostapd_build.py`. |
| `usr/sbin/hostapd` (2.12, 5.2 MB) | Tarball pinned in `sources.lock`, no build script | Either remove legacy `hostapd` if `hostapd.mlo` serves all active AP/STA/MLO profiles, or add `tools/build/hostapd212_build.sh` and wire it. |
| `nftables` (`usr/sbin/nft`) | `tools/build/nftables_build.sh` exists, not wired into `image_build.py` | Add `nftables` stage (or fold into `wifi-overlay` / `userspace`) in `image_build.py`. |
| 5 WiFi `.ko` modules | `wifi_module_build.py` outputs only 3 `mt76*` modules; `mac80211.ko` and `cfg80211.ko` are historical prebuilts | Extend `wifi_module_build.py` to stage all 5 `.ko` files (`mt76.ko`, `mt76-connac-lib.ko`, `mt7996e.ko`, `mac80211.ko`, `cfg80211.ko`) from the same kernel build; remove historical SHA-256 locks in `wifi_overlay.py` in favor of current-build provenance. |
| OpenWrt compat plane (`ubusd`, `ubus`, `uci`, `urngd`, `libubox`, `libubus`, `libuci`, `libjson-c`, `libc.so`, `libgcc_s.so.1`) | `openwrt_plane_build.sh` hardcodes `/root/...` paths and is not in `image_build.py` | Parameterize `FORK`, `CROSS_BIN`, `SYSROOT`, `CACHE`, `WORK` from `$ROOT/_local/`; wire `openwrt-plane` and `urngd` into `image_build.py`. |
| Core base tools (`busybox`, `iproute2`, `ca-certificates`, `usign`, `dnsmasq`, `openssl`) | Scripts exist (`busybox_build.sh`, `iproute2_build.sh`, `ca_certificates_build.sh`, `usign_build.sh`, `dnsmasq_build.sh`, `openssl_build.sh`), run manually | Wire all of them as explicit ordered stages in `image_build.py`, removing manual pre-steps. |
| Rootfs skeleton & base files | Inherited from `base.squashfs` (also carrying stale `host/usign`, `etc/inittab.v5super-proposed`, root `v5-pmic-modules.json`) | Add `--from-zero` assembly mode (then make default) in `rootfs_release.py`: create FHS directories (`/bin`, `/sbin`, `/lib`, `/usr/bin`, `/usr/sbin`, `/usr/lib`, `/etc`, `/proc`, `/sys`, `/dev`, `/run`, `/tmp`, `/mnt`, `/data`, `/vendor/etc/md`), install BusyBox + applets, `/init`, `/etc/preinit`, `/etc/{hostname,hosts,motd,resolv.conf,services,passwd,shadow,group,inittab}`, and all stage outputs. Never copy stale base leftovers. |
| Kernel & boot stages | Opt-in in `image_build.py` (`DEFAULT_STAGES` omits `kernel`, `pmic-modules`, `boot`) | Make full-image build (`kernel`, `wifi-modules`, `pmic-modules`, `userspace`, `rootfs`, `boot`) the standard release target. |

### 3.2 BusyBox applet list determinism

`busybox_build.sh` currently invokes `qemu-aarch64-static "$OUT" --list` to generate `busybox-p1.links`. In a from-zero container build, `qemu-aarch64-static` must either be pinned inside the build container or replaced/cross-checked against a tracked `configs/busybox/applets.list` generated deterministically from the merged BusyBox `.config`.

---

## 4. Bit-for-bit reproducibility contract (modulo signatures)

Achieving identical `rootfs-<version>.squashfs` and `boot-unsigned.img` SHA-256 hashes across independent clones requires eliminating every source of host, path, clock, and toolchain variance.

### 4.1 Hermetic build environment

All host tools listed in [toolchain.lock](../../toolchain.lock) (`ubuntu 24.04`, `gcc-aarch64-linux-gnu 13.3.0`, `binutils-aarch64-linux-gnu 2.42`, `squashfs-tools`, `cpio`, `gzip`, `zstd`, `cmake`, `patch`, `perl`, `python3`, `qemu-user-static`) plus the pinned `aarch64-linux-musl-cross` tarball must be captured in a tracked container definition (e.g., `tools/build/Dockerfile` with base image digest pinned in `toolchain.lock`). Builds run inside this container with a fixed mount point (e.g., `/work/v5`).

### 4.2 Global deterministic environment variables

`image_build.py` exports a uniform environment to every stage:

- `SOURCE_DATE_EPOCH`: Unix timestamp of the release git commit (`git show -s --format=%ct HEAD`).
- `TZ=UTC`, `LC_ALL=C`, `LANG=C`.
- `KBUILD_BUILD_USER=v5`, `KBUILD_BUILD_HOST=v5`, `KBUILD_BUILD_TIMESTAMP` (UTC ISO-8601 of commit), `KCONFIG_NOTIMESTAMP=1`.

### 4.3 Userspace C and third-party build determinism

Every C compile invocation (`build_services.sh`, `build_net.sh`, `build_modem.sh`, `dropbear_build.sh`, `busybox_build.sh`, `nftables_build.sh`, `iproute2_build.sh`, `dnsmasq_build.sh`, `usign_build.sh`, `lua_build.sh`, `libnl_build.sh`, `hostapd_build.py`, `openwrt_plane_build.sh`, `openssl_build.sh`) must enforce:

- `-ffile-prefix-map=$ROOT=/src -fdebug-prefix-map=$ROOT=/src` (plus `$WORK=/work` where out-of-tree staging is used) so `__FILE__`, assertions, and debug info never embed the host clone path.
- `-frandom-seed=v5` where applicable.
- `-Wl,--build-id=none` for static userspace binaries (or deterministic `--build-id=sha1`).
- In `openssl_build.sh`: avoid embedding `$OUT` host paths in `apps/openssl` (`--openssldir=/etc/ssl` is already fixed; normalize `ENGINESDIR`/`MODULESDIR` or disable dynamic engines/modules as already configured with `no-engine no-shared`, and pass `SOURCE_DATE_EPOCH` so `OPENSSL_BUILT_ON` is fixed).

### 4.4 Kernel `Image`, DTB, and `.ko` determinism

As measured in [kernel_repro.py](../../tools/build/kernel_repro.py), `O=` build directories currently leak `DW_AT_comp_dir` into `vmlinux`, shifting the 20-byte GNU build-id, and `wifi_module_build.py` copies trees into path-dependent directories. To achieve exact byte equality:

- Run kernel and module builds with `-fmacro-prefix-map` / `-fdebug-prefix-map` mapping both `$KERNEL_SRC` and `$KBUILD` to canonical `/src/linux` and `/build/kbuild` (or execute inside the container's fixed `/work` paths).
- Ensure `CONFIG_INITRAMFS_SOURCE` cpio archives (when used) and `vmlinux` build-id generation are deterministic under `SOURCE_DATE_EPOCH`.
- Strip `.ko` modules with `--strip-debug` and verify `intree=Y` without embedding host paths.

### 4.5 Rootfs image and `/etc/v5/build.json` determinism

`tools/build/rootfs_release.py` currently writes host-specific data into `/etc/v5/build.json` inside the packed SquashFS:

- `base.path` and `binaries[].path` record host absolute paths. Replace these with repository-relative paths or target image paths (and set `base` to `null` / `"from-zero"` when built without `--base-image`).
- Default `--build-time` and `--epoch` in `image_build.py` / `rootfs_release.py` to `SOURCE_DATE_EPOCH` (commit time), never `0` or wall-clock time.
- Standardize `--builder` to `"reproducible"` (or the release version tag) rather than an operator-local default string.
- Retain deterministic `mksquashfs` options (`-noappend -comp zstd -Xcompression-level 19 -b 131072 -all-root -no-exports -processors 1 -all-time <epoch> -fstime <epoch>`).

### 4.6 Reproducibility verification gate

Add a host verification command (e.g., `tools/build/verify_repro.py` or `make repro-check`) that performs two clean from-zero builds from two distinct directory paths (e.g., `/tmp/repro-a` and `/tmp/repro-b`) and asserts exact SHA-256 equality for `rootfs-<version>.squashfs`, `boot-<version>-unsigned.img`, and `sbom.spdx.json`.

---

## 5. Legal full-image release pipeline and signature boundary

### 5.1 Release asset set

Each public release (`v<version>`) distributes:

| Artifact | Signed by | Reproducible across clones? | Purpose |
|---|---|---|---|
| `boot-<version>.img` | MTK `cert1`/`cert2` ([boot-image-signing.md](boot-image-signing.md)) | **Yes, modulo MTK trailer** (`boot-unsigned.img` is bit-for-bit identical) | Flashable `p25`/`p38` kernel + DTB partition image (32 MiB). |
| `rootfs-<version>.squashfs` | Covered by `manifest.json.sig` ([ADR-0058](../adr/0058-release-signing.md)) | **Yes, bit-for-bit identical** | Flashable `p26`/`p39` SquashFS ZSTD rootfs image. |
| `update-<version>.v5u` | `usign` (`update.key`, [ADR-0025](../adr/0025-update-chain.md)) | **Yes, modulo `manifest.sig` and timestamp** | Symmetric A/B OTA bundle (`v5.update.v2`, [ADR-0050](../adr/0050-dual-v5-ab-slots.md)). |
| `manifest.json` + `manifest.json.sig` | `release_ed25519` ([ADR-0058](../adr/0058-release-signing.md)) | Deterministic JSON; maintainer signature | Root of trust recording `flashable: true`, `boot_unsigned_sha256`, `boot_sha256`, `rootfs_sha256`, `bundle_sha256`, `locks`, `sbom_sha256`, and build environment pin. |
| `sbom.spdx.json` + `SHA256SUMS` | Covered by `manifest.json` | **Yes, bit-for-bit identical** | Complete SPDX package inventory and checksums. |

### 5.2 Legal release prerequisites

Before cutting the first public binary release:

1. Close **D5** (cryptographic export notification/classification for binaries shipping OpenSSL/Dropbear) and **D6** (EULA/binary release review) in [legal-review.md](legal-review.md).
2. Confirm the `boot-<version>.img` MTK `cert1` signing posture (maintainers sign with local vendor-derived test chain material kept strictly outside git, while the repository remains 100% free of vendor keys).
3. Verify GPL-2.0 / LGPL-2.1 / Apache-2.0 / BSD / MIT corresponding source and notice completeness (`sources.lock`, `patches/`, build scripts, container definition, and `/usr/share/licenses/v5/`).

### 5.3 Release tooling and independent community verification

- Update `tools/build/release.py` to accept full release artifacts (`--boot`, `--boot-unsigned`, `--rootfs`, `--bundle`), set `"flashable": True`, record `boot_unsigned_sha256` alongside `boot_sha256`, and register all deploy artifacts in `VERSIONS.tsv`.
- Extend `tools/verify_release.py` with a `--verify-rebuild` mode:
  1. Verify `manifest.json.sig` against `docs/reference/release_allowed_signers`.
  2. Verify downloaded `rootfs-<version>.squashfs`, `boot-<version>.img`, and `update-<version>.v5u` hashes against `manifest.json`.
  3. Strip the MTK `cert1`+`cert2` signature trailer from `boot-<version>.img` using `tools/build/mtk_sign.py` and verify that the extracted unsigned payload SHA-256 equals `boot_unsigned_sha256` and matches a local from-zero build byte-for-byte.

---

## 6. Phased delivery plan

| Phase | Scope | Exit gate |
|---|---|---|
| **Phase 1: From-zero build** | Pin `linux-firmware` in `sources.lock`; add `libnl_build.sh`; resolve `hostapd 2.12` disposition; wire `hostapd_build.py`, `nftables_build.sh`, `busybox`, `iproute2`, `ca-certificates`, `usign`, `dnsmasq`, `openssl`, `lua`, `dropbear`, `openwrt-plane`, `kernel`, `wifi-modules` (all 5 `.ko`), and `pmic-modules` into `image_build.py`; add `--from-zero` to `rootfs_release.py`. | `make image` builds a complete `rootfs.squashfs` + `boot-unsigned.img` from a fresh clone with zero `--base-image` and passes on-device A/B boot + health check. |
| **Phase 2: Bit-for-bit reproducibility** | Add pinned build container (`tools/build/Dockerfile`); enforce prefix maps, `SOURCE_DATE_EPOCH`, `TZ=UTC`, `LC_ALL=C`, and `--build-id` normalization across all build scripts; remove host paths from `/etc/v5/build.json`; add `verify_repro.py`. | Dual-path from-zero builds produce identical SHA-256 digests for `rootfs.squashfs`, `boot-unsigned.img`, and `sbom.spdx.json`. |
| **Phase 3: Full-image release & stock minimization** | Close legal review D5/D6; update `release.py`, `VERSIONS.tsv`, `v5check.py --release`, and `verify_release.py --verify-rebuild`; automate or replace `vendor-md.sq` extraction. | First public full-image release tag verified end-to-end by independent clean-clone rebuild. |
