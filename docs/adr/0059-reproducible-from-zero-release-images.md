# ADR-0059: legally redistributable full-image releases with minimal device-local dependencies and bit-for-bit from-zero reproducibility

> Status: **accepted 2026-12-09**. Architectural decision for full-image binary releases, dependency minimization, and bit-for-bit reproducible from-zero builds. The companion engineering specification is [reproducible-full-image-release-design.md](../reference/reproducible-full-image-release-design.md). Note: the remaining stock-rootfs extract (`/data/v5/firmware/vendor-md.sq`) has been replaced by build-time open-source generation in `tools/build/md_data_build.py`.

> V6 applicability: V6 decision pending - ADR-0066 settles the V6 release supply chain, reproducibility included.

## Context

V5 has reached Beta feature completeness as a source-first system, with zero vendor userspace in the boot path (`B2=0`, [ADR-0053](0053-modem-vendor-exception-ends.md)), symmetric dual-V5 A/B slots ([ADR-0050](0050-dual-v5-ab-slots.md)), and release manifest/tag signing ([ADR-0058](0058-release-signing.md)). However, three gaps block publishing complete, independently verifiable release images:

1. **No from-zero image build.** As documented in [build-inputs.md](../reference/build-inputs.md), `tools/build/rootfs_release.py` overlays tracked files onto a prebuilt `--base-image` (`releases/baseline/`), the default `tools/build/image_build.py` stages omit the kernel and kernel modules, `tools/build/wifi_overlay.py` pins prebuilt WiFi binaries and `.ko` modules by historical SHA-256, and several components (`libnl`, `hostapd 2.12`) lack wired build recipes.
2. **No bit-for-bit reproducibility.** Even when built from source, userspace builds lack `-ffile-prefix-map`, `SOURCE_DATE_EPOCH`, and `--build-id` normalization; `rootfs_release.py` embeds host paths into `/etc/v5/build.json`; kernel builds vary with `O=` directory paths (`tools/build/kernel_repro.py`); and host toolchain packages are not hermetic (`toolchain.lock`).
3. **Release packaging and stock dependency boundaries.** `tools/build/release.py` hardcodes `"flashable": False` and publishes text manifests only. Meanwhile, runtime and build dependencies split into two distinct classes:
   - **Irreducible hardware/silicon floor:** B0 partitions in [firmware.lock](../../firmware.lock), per-unit factory WiFi RF calibration (`/fhdata/wlan/e2p` on `fh_data`, proven in [p4-wifi.md](../investigations/p4-wifi.md) section E16 to carry 45 bytes of per-board RF trim plus the unit's unique MAC over the stock `/etc/e2p` template), modem NVRAM/DRDI (`qraw`), and read-only `mcf1`/`mcf2` partitions.
   - **Avoidable stock-rootfs extract:** `/data/v5/firmware/vendor-md.sq` (48 KiB, 768 operator files from stock `p39:/vendor/etc/md`, [ADR-0049](../archive/adr/0049-modem-operator-data.md)), which is currently the only artifact requiring manual extraction from a stock rootfs before overwriting both A/B slots.

## Decision

1. **Full, flashable, legally redistributable release images.** Every public release at a version tag ships complete, flashable images (`boot-<version>.img`, `rootfs-<version>.squashfs`, and a symmetric A/B `.v5u` update bundle) alongside `manifest.json`, `manifest.json.sig` ([ADR-0058](0058-release-signing.md)), `sbom.spdx.json`, `SHA256SUMS`, and the corresponding source offer (`sources.lock`, patches, build scripts, and in-image `/usr/share/licenses/v5/`). Public binary publication is gated on closing [legal-review.md](../reference/legal-review.md) decisions D5 (export classification) and D6 (EULA/binary release review).
2. **Zero prebuilt onboarding baseline in the build graph.** Retire `--base-image` and `releases/baseline/` as build inputs. `tools/build/image_build.py` must build every userspace binary, library, kernel `Image`, DTB, and kernel module from pinned upstream sources in [sources.lock](../../sources.lock) and tracked repository sources, assembling `rootfs.squashfs` from an empty root tree.
3. **Bit-for-bit reproducibility modulo signatures.** Any contributor cloning the repository at a release tag and running the pinned build container/environment must produce byte-identical `rootfs.squashfs` and `boot-unsigned.img` matching the release manifest digests. Cryptographic signatures (MTK `cert1`/`cert2` on `boot.img` via [boot-image-signing.md](../reference/boot-image-signing.md), `usign` on `.v5u`, and `ssh-keygen` on `manifest.json.sig`) are the sole permitted byte difference between a maintainer release and a community rebuild.
4. **Strict minimization of non-redistributable and on-device stock dependencies.**
   - Redistributable upstream firmware (`mt7992_*.bin` from official `linux-firmware`, [p4-firmware-inventory.tsv](../../packages/p4-firmware-inventory.tsv)) is fetched directly from pinned upstream archives in `sources.lock` and never sourced from stock partitions or a prebuilt baseline.
   - Irreducible hardware/silicon assets (`fh_data:/wlan/e2p`, B0 firmware partitions, modem NVRAM/`qraw`, and `mcf1`/`mcf2`) remain read-only on-device runtime reads—never redistributed and never required at build time, with `fh_data` cleanly falling back to upstream `mt7992_eeprom_23.bin`.
   - The sole remaining stock-rootfs extract (`vendor-md.sq` from `p39:/vendor/etc/md`) must never be a build input or a hard boot gate, and is targeted for elimination via automated first-install extraction prior to `p39` overwrite or an open-source replacement.
5. **Explicit signature separation and rebuild verification.** `manifest.json` records both `boot_unsigned_sha256` and signed `boot_sha256`. `tools/verify_release.py` provides an independent rebuild verification mode that strips the MTK `cert1`/`cert2` trailer from a published `boot.img` (using `tools/build/mtk_sign.py`) and proves byte-for-byte equality against locally rebuilt `boot-unsigned.img` and `rootfs.squashfs`.
6. **Phased rollout.** Deliver in three sequential phases without breaking existing CI gates: Phase 1 (from-zero build), Phase 2 (bit-for-bit reproducibility and dual-checkout verification), and Phase 3 (full-image release pipeline, legal gate closure, and `vendor-md.sq` minimization).

## Consequences

- **Self-contained contributor builds:** Any clone can rebuild a complete image from zero without downloading opaque baseline rootfs tarballs or prebuilt `.ko` sets.
- **Clean rootfs tree:** Legacy artifacts carried over from historical base images (such as host `host/usign`, `etc/inittab.v5super-proposed`, and root `v5-pmic-modules.json`) are eliminated permanently.
- **Build cost and environment discipline:** Clean from-zero builds take longer than overlay-only dev builds and require a pinned hermetic build container (or exact `toolchain.lock` host environment) plus `qemu-aarch64-static` (or a tracked BusyBox applet list) for deterministic applet enumeration.
- **Legal gate before first binary release:** Public binary distribution cannot begin until D5 and D6 in [legal-review.md](../reference/legal-review.md) are formally closed and the MTK `cert1` signing posture for published `boot.img` is confirmed.

## Alternatives

- **Keep `releases/baseline/` permanently as a build input:** Rejected. Opaque prebuilt base images prevent independent from-zero verification and hide drift across releases.
- **Bundle stock `etc/e2p` or `vendor-md.sq` in release images:** Rejected. Both are non-redistributable vendor files prohibited by [legal-review.md](../reference/legal-review.md) section 3; `etc/e2p` also lacks per-unit ATE RF calibration present on `fh_data:/wlan/e2p`.
- **Rely on stamp-masked reproducibility (`kernel_repro.py` only):** Rejected. Masking `DW_AT_comp_dir` and GNU build-id differences only proves semantic equivalence, not identical `rootfs.squashfs` and `boot-unsigned.img` SHA-256 digests across independent clones.
