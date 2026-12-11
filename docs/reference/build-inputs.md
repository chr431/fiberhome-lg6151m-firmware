# Build inputs: what a clean image build needs, and what it does not own

> This page is the single owner of the build's external inputs. It exists
> because the dev.1 round found four different classes of input in four
> different places: a pinned tarball, a prebuilt tree under `_local/build`, an
> evidence directory, and a prior image in `out/release`. A build may use the
> first; it must not silently use the last.

## 1. The classes

| class | examples | owner | clean-build rule |
|---|---|---|---|
| Pinned source | kernel, OpenWrt fork, BusyBox, Dropbear, Lua, wireless-regdb | `sources.lock` | stage from the lock; verify SHA-256 before use |
| Toolchain | WSL gcc/binutils, `aarch64-linux-musl-cross`, host Python | `toolchain.lock` | declared input; not rebuilt by the image |
| Onboarding baseline | base rootfs, signed p25, prebuilt WiFi set, mt7996 firmware | `releases/baseline/<id>/manifest.json` (signed) | `fetch_inputs.py --baseline` verifies the manifest and every hash before copying |
| Base rootfs | one `rootfs-<base>.squashfs` | the release that produced it | declared input for the overlay build; a `--from-zero` build takes no base |
| Firmware | `_local/firmware/mt7996-upstream/*` | `packages/p4-firmware-inventory.tsv` | declared input; hash checked by `wifi_overlay.py` |
| Prebuilt WiFi artifacts | hostapd, hostapd.mlo, nft, the five `.ko` | `tools/build/wifi_overlay.py` (size + SHA-256) | declared input; rebuild routes below |
| Vendor signing material | cert1 block, IMAGE test key | `_local/mtk` / `_local/keys` | local-only, never committed or republished |
| Build product | `out/<release>/bin`, `out/<release>/wifi-overlay`, the squashfs | `image_build.py` | **never** reuse across versions: build into a fresh `--out` |

## 2. Staging the pinned inputs

```bash
python3 tools/build/fetch_inputs.py \
  --baseline releases/baseline/2026.12 --toolchain --sources --stage
```

`fetch_inputs.py` is the one entry point: it installs the signed baseline
package, downloads the pinned musl toolchain, and runs `stage_inputs.py` for
the Dropbear and wireless-regdb trees. `stage_inputs.py` still owns those two
layouts and verifies the signed `regulatory.db` pair. Lua and OpenSSL fetch
their own tarballs in their build scripts (both verify the `sources.lock`
hash); the kernel and OpenWrt tarballs are staged by the kernel tooling when a
kernel stage is selected.

## 3. A clean dev image

```bash
python3 tools/build/fetch_inputs.py --baseline releases/baseline/2026.12 --toolchain --stage
make image VERSION=5.0.0-beta.1.dev.3
```

`make image` defaults `BASE` to `_local/baseline/base.squashfs` and `OUT`
to `out/<version>`. The equivalent direct call:

```bash
python3 tools/build/image_build.py \
  --version 5.0.0-beta.1.dev.3 \
  --base-image _local/baseline/base.squashfs \
  --out out/5.0.0-beta.1.dev.3 \
  --profile prod
```

The fresh `--out` is the rule that matters: `bin/`, `wifi-overlay/`, the
squashfs and the report are all rebuilt there, so a previous version's output
cannot leak into this one. The four default stages are `sbom`, `services`,
`wifi-overlay`, `rootfs`; the build record names each command and output hash.

## 4. What a clean build still cannot do

These are the known gaps, not hidden assumptions:

1. **The from-zero rootfs is the release path, and it is not yet
   self-contained.** `rootfs_release.py --from-zero` assembles the root from
   an empty tree and needs `--busybox` and `--applet-list`, which the `busybox`
   stage produces. Two inputs still come from `_local/build` at stage level:
   `dropbear_build.sh` reads `_local/build/dropbear-2026.91` (its `SRC`), and
   `wifi_overlay.py` reads the five `.ko` under
   `_local/build/source-built-wifi/wifi-modules-g18` unless the
   `wifi-modules` stage is selected (it passes `--modules-dir` to the overlay).
   `services` does not declare the Dropbear tree in its needs, so the
   pre-flight does not see it missing.
2. **No from-zero kernel in the default image.** The default stage set does not
   build the kernel. A kernel change needs the kernel stage's generation tree,
   a stamped `--kbuild` and `--gen` (image-build.md section 2).
3. **WiFi binaries are built; the five modules are prebuilt.** A
   `--from-zero` run builds `hostapd`, `hostapd.mlo` and `nft` from their pins,
   and verifies the firmware and `regulatory.db` (the historical binary pins are
   skipped with `--no-pin-check`). The five `.ko` are not rebuilt by that run:
   `wifi_overlay.py` takes them from
   `_local/build/source-built-wifi/wifi-modules-g18`. Their source rebuild is
   `image_build.py --stages wifi-modules`, which needs the kernel tree and its
   kbuild, or the `--modules-dir` the `wifi-modules` stage passes for an
   already-built set.
4. **The OpenSSL sysroot is one stage in a from-zero run.** The `openssl` stage
   builds it under the build's work directory and `services` links against it.
   The base-overlay path still links against `_local/build/p1/sysroot`; a fresh
   clone runs `tools/build/openssl_build.sh` once for it.
5. **The MTK signing chain is vendor material.** The baseline publishes a
   signed p25 so a clone can install one; the cert1 block and IMAGE test key
   remain local inputs, so a clone cannot sign a new kernel image without them.

Closing gaps 1-3 is a build-system project, not a version bump. Until then this
page names them so an image is never described as "built from nothing"; the
pinned sources and the baseline make the declared inputs reproducible, not
absent.

## 5. Output locations

| path | owner | rule |
|---|---|---|
| `out/<version>/` | the build | per-version (the Makefile default); never reused by another version |
| `_local/build/` | the build | staging and prebuilt inputs; hash-pinned where shipped |
| `_local/baseline/` | `fetch_inputs.py` | installed from the baseline manifest; base and signed p25 |
| `releases/baseline/<id>/files/` | `baseline_publish.py` | the published binaries; ignored by git, manifest and hashes tracked |
| `_local/evidence/` | the session | **not** a build input; conclusions go to `docs/` |
| `_local/flash-state.tsv` | the session | append after every device write; `deploy.py` does not write it |

## 6. Rules that were unclear in the dev.1 round

- **Gate mode.** `make check` enforces per-module budgets on the workstation;
  CI runs `V5_BUDGET=report`. A WSL host can exceed a 2 s budget while every
  test passes; record the measurement and either raise the budget or use the
  CI mode, do not ignore a red gate.
- **Test ledger.** Every `tests/unit/*.py` needs a row in
  [`tests/TESTS.tsv`](../../tests/TESTS.tsv); `unit_run` fails closed otherwise.
- **Device tools on Windows.** `ssh` rejects a key with inherited Windows ACLs.
  Run `deploy.py` / `boot_audit.py` from WSL with a 0600 key, or fix the key's
  ACL; do not copy a private key into the tree.
- **Host checks need host Lua.** `compile_check` compiles `v5plugin` against
  `lua.h` from `_local/build/lua/host`. After a clean `_local/build`, run
  `sh tools/build/lua_build.sh host` before `make check`; the image's
  `services` stage builds only the aarch64 half.
- **The flash ledger is the session's.** `deploy.py` writes a report and
  `state.json` under `_local/evidence/`; the p38/p39 rows in
  `_local/flash-state.tsv` are appended by the session that deployed.
- **Regdb was in evidence.** The signed `regulatory.db` pair is a build input
  and now lives under `_local/sources/regdb`, staged from a `sources.lock` row.
- **Serial is not COM6 everywhere.** `drill.py` takes `--port` (or
  `LG_SERIAL`); Linux uses `/dev/ttyUSB0`, WSL needs the port passed through
  usbipd. A hard-coded port was a Windows-only drill.
- **The first deploy with a new update key names it.** `deploy.py
  --trust-pubkey <pub>` pushes the key to `/data/v5/update/update.pub` and
  passes `V5_PUBKEY` to `v5update verify/apply` for that one bundle.
- **The SBOM's `created` follows `SOURCE_DATE_EPOCH`.** `tools/build/sbom.py`
  takes `--created` when given, then `SOURCE_DATE_EPOCH`, then the wall clock.
  `image_build.py` passes the build commit's time to its `sbom` stage, so the
  image records a commit-stamped digest; `release.py --sbom` passes
  `SOURCE_DATE_EPOCH` when it is set. Export the build commit's time
  (`git show -s --format=%ct <commit>`) before `release.py`, or the released
  SBOM is a second document with a different digest from the image's.
