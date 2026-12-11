# Building an image: one command, every stage

> Host-side only. This runbook does not touch a device and does not authorize a
> p25/p26/p1 write. The signature that makes LK accept a p25 image is still an
> attended step: [boot-image-signing.md](../reference/boot-image-signing.md).

[`tools/build/image_build.py`](../../tools/build/image_build.py) owns the order
in which an image is built. It does not re-implement a stage: each one calls
the script that already owns its contract, with an explicit environment, and
records the command and the hash of what it produced. Before anything runs it
checks every selected stage's input - a build that is going to fail on a
missing artifact fails in the first second, not after forty minutes, and never
leaves a half image.

## 1. The ordinary dev image

```bash
make image-plan VERSION=5.0.0-beta.1.dev.3
make image      VERSION=5.0.0-beta.1.dev.3
```

`BASE` defaults to `_local/baseline/base.squashfs` and `OUT` to
`out/<version>`; both are overridable for a base from another release. Fetch
the baseline first ([first-image.md](first-image.md)), or name your own base.

That is the default path - `sbom`, `services`, `wifi-overlay`, `rootfs` - and
it produces three things in `out/release/`:

| output | what it is |
|---|---|
| `rootfs-<version>.squashfs` | the p26 image `deploy.py` takes |
| `rootfs-<version>.json` | `rootfs_release.py`'s report: gate, budget, entry count, overlay list |
| `image-build-<version>.json` | this tool's record: version, git sha, dirty flag, each stage's command and output hash |

`make image-plan` is the same plan with every command printed and every input
checked, and it writes nothing. Use it first on a new workstation.

## 2. The stages, and who owns each

| stage | runs | needs | output |
|---|---|---|---|
| `sbom` | `tools/build/sbom.py` | locks | `sbom.spdx.json`, its digest recorded in `/etc/v5-release` |
| `hostapd` | [`tools/build/hostapd_build.py`](../../tools/build/hostapd_build.py) | a hostap.git checkout + the OpenWrt patch series/extras | `usr/sbin/hostapd.mlo`, proved against the pin |
| `kernel` | `config_merge.py` + `kernel_build.sh` | a generation tree (`kernel_generation.py prepare`) and `--gen` | `Image`, board DTB, `kernel-<profile>.config`, `kernel-build.json` |
| `wifi-modules` | `wifi_module_build.py` | the `kernel` stage's tree and `--kbuild` | the five `.ko` the overlay ships |
| `pmic-modules` | [`pmic_overlay.py`](../../tools/build/pmic_overlay.py) | the `kernel` stage's `--kbuild` and `--gen`: a build directory that built the generation's `Image` | `<out>/pmic-overlay`: the SPMI controller and the POWER key's driver |
| `services` | `build_services.sh`, `build_net.sh`, `build_modem.sh` | the musl cross toolchain, the OpenSSL sysroot | `<out>/bin` |
| `wifi-overlay` | `wifi_overlay.py` | the pinned hostapd/nft/modules/firmware/regdb under `_local/build` | `<out>/wifi-overlay` |
| `rootfs` | `rootfs_release.py` | a base squashfs or tree, the two directories above | the p26 image and its report |
| `boot` | `bootimg.py` | the `kernel` stage's Image and DTB | `boot-<gen>-unsigned.img` |
| `update-kernel` | [`tools/build/update_image_build.sh`](../../tools/build/update_image_build.sh) | the same Image, DTB and merged config, plus the initramfs inputs | `out/release/update-image/boot-update-unsigned.img` + `update-image.json` (which config, which DTB, which generation) |
| `bundle` | `update_bundle.py create` | the **signed** p25 and update-kernel images, the p26 image | `update-<version>.v5u` |

Only the four default stages run unless named:

```bash
make image VERSION=... BASE=... \
  ARGS='--stages sbom,services,wifi-overlay,rootfs,kernel,wifi-modules,boot,update-kernel \
        --kernel-src /root/v5/kernel/g20 --kbuild /root/v5/kbuild/g20 --gen g20'
```

**`--gen` is an input, never a default.** Until 2026-11-25 it defaulted to
`g17`, so a g18 kernel came out labelled `boot-g17` - and the label is what
`_local/flash-state.tsv`, `deploy.py`'s slot-A lookup and these
runbooks read. A generation is a decision
([ADR-0041](../adr/0041-g18-one-field-profile.md)), so the build refuses to
choose one for you. Since [ADR-0046](../adr/0046-kernel-build-proves-its-source.md)
the label is checked too: before a plan is printed, `--kernel-src` must
verify as that generation and the label must be the registry's for the
tree's recipe. A new generation is `prepare`, `kernel_build.sh --gen`,
`register`, then this tool; the order and the refusals are
[kernel-build-governance.md](../reference/kernel-build-governance.md).

**Phase 1 and phase 2 are built together, from one kernel.** `update-kernel`
consumes the `kernel` stage's `Image`, DTB and merged config and adds only the
update initramfs, so the two halves of a bundle cannot be two generations.
`image_build.py` also refuses a stage whose declared output is missing - the
kernel stage's outputs are flat in `out/release/kernel/` because
`kernel_build.sh` writes them flat, not under a `kernel-v5/` subdirectory.

## 3. The kernel and its modules are one artifact

The `kernel` and `wifi-modules` stages share `--kernel-src` and `--kbuild` on
purpose. `CONFIG_MODVERSIONS` is off in the release config, so a module built
against a different build of the same kernel loads without a word - that is
how the radio stayed dead through five images (2026-11-20,
[wifi-radio-dead](../investigations/wifi-radio-dead-2026-11-20.md)). Selecting
`wifi-modules` without `kernel` is allowed only when the tree you name is the
one that built the Image already on p25. For the PMIC modules that rule is
enforced rather than asked: `pmic_overlay.py` requires `--gen` and refuses a
build directory that is not stamped for it, or whose `Image` is not the one
the registry names (ADR-0046).

## 4. Signing, and the bundle

`boot` stops at the unsigned container, deliberately: the MTK signature comes
from the vendor SDK inside the attended window, and the runbook for it is
[boot-image-signing.md](../reference/boot-image-signing.md). The tool prints
that next step when `boot` finishes.

```bash
python3 tools/build/update_bundle.py create \
  --version 5.0.0-alpha.36.dev.6 \
  --boot out/release/boot-g18-signed.img \
  --boot-update out/release/boot-update-signed.img \
  --rootfs out/release/rootfs-5.0.0-alpha.36.dev.6.squashfs \
  --out out/release/update-5.0.0-alpha.36.dev.6.v5u
```

or the same through `--stages bundle --signed-boot ... --signed-boot-update ...`.
`update_bundle.py` refuses to create without the certificate bytes in both
boot images (or an explicit `--no-mtk-cert`), so an unsigned pair cannot be
shipped by accident. It also refuses a pair whose two images carry **different
DTBs** - one bundle is one generation (`boot_dtb()` reads the table out of the
v2 header, past the gzip(kernel) pages; a signature is appended after it, so
the end of the file is not the DTB).

The update kernel is signed exactly like a p25 image, and padded the same way:
copy `out/release/update-image/boot-update-unsigned.img` into the signing directory as
`boot.img`, run the recipe in
[boot-image-signing.md](../reference/boot-image-signing.md), then pad the
verified image to 32 MiB as `out/release/update-image/boot-update.img`. That file is
`deploy.py`'s default `--boot-update`.

Checked, not assumed: `update-image.json` next to it records the generation,
the kernel release, the config, DTB and Image hashes, and `kernel + initramfs`
against the 28.8 MB budget (90% of p25) - the build fails if the footprint
crosses it.

## 5. Rebuilding hostapd.mlo

The AP-MLD hostapd used to be the one artifact whose recipe lived outside the
repository. It now has one, and the recipe's acceptance test is the pin the
image ships:

```bash
export PATH=/root/aarch64-linux-musl-cross/bin:$PATH
python3 tools/build/hostapd_build.py \
  --hostap-src /root/wifi-src/hostap-mlo \
  --openwrt-tarball _local/src/openwrt-mt6990-lg6851f.tar.gz \
  --libnl /root/wifi-src/libnl-inst
```

`--openwrt-tarball` verifies the tarball against `sources.lock`, then derives
`package/network/services/hostapd/patches` and its `src/` extras. `--patches`
and `--extras` accept an already-derived pair (the lab keeps one under
`_local/work/wifi/`).

Measured 2026-11-21, from `git archive HEAD` of the pinned commit rather than
the dirty working tree: 148 patches applied, 37 dropped by the documented rule,
and the result **1,232,488 B / `4d2180ce1d54dd00f1787a52c84c6adcabf3d9e2434030abf8c4c8ee2b7a5a1c`**
- byte-identical to what [`wifi_overlay.py`](../../tools/build/wifi_overlay.py)
pins and what the alpha.35 image carries. A rebuild that does not reproduce
that pin fails; re-pinning is a device-level decision, not a build-time one.

## 6. Reproducibility

Two builds of the same inputs are expected to be identical, and the record is
how that is checked:

- `rootfs_release.py` pins every inode time to the epoch (`-all-time`) and
  `mksquashfs` runs with sorted names, so the squashfs bytes do not move.
- The `sbom` stage stamps `created` with the **commit time** (`git show -s
  --format=%ct`), not "now", so its digest - recorded in `/etc/v5-release` -
  is stable across runs of the same commit.
- `image-build-<version>.json` carries each output's SHA-256, so the next
  build is compared by hash, not by memory.

A dirty tree is recorded as `dirty: true`; a *release* image is built from a
clean commit, and `rootfs_release.py` records the short sha it was given.

## 7. What this does not do

- No device write, no network, no source download. The external trees and the
  toolchain stay where `sources.lock` and `toolchain.lock` put them.
- No base image. The base squashfs is the previous image (`dev.N` from the
  same line); creating a base from scratch is still the P1 recipe in
  [p1-build.md](../archive/runbooks/p1-build.md).
- No signature and no key handling. The bundle stage only consumes images that
  are already signed.
- No release. Cutting `alpha.N` remains the Lead's act: VERSION bump, clean
  commit, then `make image`, sign, bundle, `make deploy`.
