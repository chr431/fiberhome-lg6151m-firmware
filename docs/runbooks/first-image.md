# First image: from a clone to a tested box

This is the end-to-end path a developer who has only cloned the repository
follows. It assumes one device and one workstation; the device may already run
V5 (the normal case) or still run the vendor image (the first-install case).

The repository does not ship a base rootfs or an MTK-signed boot image in git.
Both are published as an **onboarding baseline** package: a hash-pinned
manifest plus the binaries beside it. [build-inputs.md](../reference/build-inputs.md)
owns why the split exists; this page owns the commands.

## 0. What the workstation needs

Ubuntu 24.04 (native or WSL2), and:

```sh
sudo apt-get update
sudo apt-get install -y gcc make python3 shellcheck libssl-dev liblua5.4-dev \
    squashfs-tools perl zstd
make check          # 1371 host tests, no _local/ and no device
```

Serial recovery additionally needs a USB-TTL cable and pyserial
(`python3 -m pip install pyserial`); `drill.py` takes the port with
`--port` or `LG_SERIAL` (Linux: `/dev/ttyUSB0`, WSL: pass the port through
usbipd). SSH work needs a key; `deploy.py` reads `LG_KEY` or
`_local/keys/v5-agent-ed25519`.

## 1. Fetch the pinned inputs

```sh
python3 tools/build/fetch_inputs.py \
  --baseline releases/baseline/2026.12 \
  --toolchain --sources --stage
```

That installs, hash-checked:

| class | destination | source |
|---|---|---|
| base rootfs | `_local/baseline/base.squashfs` | baseline manifest |
| signed p25 | `_local/baseline/boot-g26.img` | baseline manifest |
| hostapd, hostapd.mlo, nft, five `.ko` | `_local/build/source-built-wifi/...` | baseline manifest |
| mt7996 firmware | `_local/firmware/mt7996-upstream/` | baseline manifest |
| musl cross toolchain | `_local/toolchains/aarch64-linux-musl-cross` | toolchain.lock |
| Dropbear, wireless-regdb | `_local/build`, `_local/sources/regdb` | sources.lock |
| OpenSSL, Lua tarballs | `_local/work/source-built/source-pins/` | sources.lock |

The baseline manifest is signed by the release key; a missing signature is a
warning, a bad hash is a refusal. OpenSSL, Lua and the C services are still
built from source in the image build, so this is not a binary-only path.

## 2. Your own OTA key (recommended for any image you keep)

The tracked `rootfs/etc/v5/keys/update.pub` is the maintainer's key. A box
running an official image trusts that key and cannot verify a bundle signed by
yours. Build your own pair and replace the public half **in your clone**:

```sh
mkdir -p _local/keys/v5-update
_local/build/usign/host/usign -G \
  -s _local/keys/v5-update/update.key \
  -p rootfs/etc/v5/keys/update.pub \
  -c "v5 dev <your-name>"
```

`usign` is built by `OUT=_local/build/usign bash tools/build/usign_build.sh`
if it is not there yet. Commit the public half on your own branch; never commit
the secret.

## 3. Build

```sh
export PATH="$PWD/_local/toolchains/aarch64-linux-musl-cross/bin:$PATH"
sh tools/build/openssl_build.sh          # once per clean _local
make image-plan VERSION=5.0.0-beta.1.dev.3
make image      VERSION=5.0.0-beta.1.dev.3
```

`BASE` defaults to `_local/baseline/base.squashfs`, `OUT` to
`out/<version>`, so a previous version's `bin/` and `wifi-overlay/` cannot
leak into this build. The four default stages are `sbom, services,
wifi-overlay, rootfs`; the image is
`out/5.0.0-beta.1.dev.3/rootfs-5.0.0-beta.1.dev.3.squashfs`.

If the plan reports a missing input, the fix is
`fetch_inputs.py` (baseline, toolchain, sources, stage) or the stage's own rebuild
route in [image-build.md](image-build.md) - not copying a file by hand.

## 4. Put it on a box that already runs V5

This is the normal rung-3 path: one soft reboot, no serial, no hard reset.

```sh
python3 tools/devkit/deploy.py \
  --rootfs out/5.0.0-beta.1.dev.3/rootfs-5.0.0-beta.1.dev.3.squashfs \
  --boot _local/baseline/boot-g26.img \
  --trust-pubkey rootfs/etc/v5/keys/update.pub
```

`--trust-pubkey` is the key bootstrap: the running system still trusts its own
`/etc/v5/keys/update.pub`, so the operator names the key for **this one
bundle**; `v5update` reads it as `V5_PUBKEY`. After `apply` the new rootfs
carries your key, and later deploys need no override. The command pushes,
verifies, writes the inactive slot, waits for the soft reboot, runs
`boot_audit` at the requested bar and commits; a failed audit leaves the job
pending, with `v5update rollback` still available.

## 5. Put it on a box that still runs the vendor image

There is no OTA path from the vendor image: the first V5 install is the serial
drill, and it needs the signed p25 from the baseline. It requires opening the
chassis and soldering the internal UART header first
([docs/access.md](../access.md#hardware-prerequisite-uart-header)).

1. Capture the box first ([stock-v5-round-trip.md](stock-v5-round-trip.md)):
   the round trip refuses to write without a verified whole-box backup.
2. Stage the baseline images on `/data`, then run
   `python3 tools/devkit/v5trip.py to-v5 --backup <capture> --boot
   _local/baseline/boot-g26.img --rootfs <your rootfs>`.
3. Put your SSH public key at `/data/v5/etc/authorized_keys` over the serial
   console before the first boot; prod images bake none.

The LK serial path and its gates are [drill.md](drill.md) and
[lk-raw-shell.md](lk-raw-shell.md). Do not improvise a writer: `lk_flash.py`
owns the partition set, the ordering and the read-back.

## 6. Prove it came back

```sh
python3 tools/devkit/boot_audit.py --bar down
python3 tools/devkit/boot_audit.py --bar health
```

The verdict, the version/`git_sha`/`dirty` from `/etc/v5-release`, the
partition hashes and the health rows land under
`_local/evidence/<stamp>-deploy/`. Append the p25/p26 rows to
`_local/flash-state.tsv` (deploy does not write that ledger).

## 7. When it refuses

| symptom | cause | fix |
|---|---|---|
| `image: BASE=... missing` | baseline not fetched | step 1 |
| plan says `OpenSSL sysroot` | no sysroot yet | `sh tools/build/openssl_build.sh` (toolchain on PATH) |
| plan says WiFi artifacts | baseline not installed | step 1, or rebuild per [image-build.md](image-build.md) section 2 |
| `v5update verify` fails | box trusts another key | `--trust-pubkey` on this deploy |
| `deploy: a job is pending` | a previous apply was not committed | `v5update commit` or `v5update rollback` |
| `deploy: ordering` | image version at/below the box floor | build a higher dev number |
| `ssh` refuses the key (Windows) | inherited ACL | run under WSL with a 0600 key |
| `drill.py` cannot open COM6 | no `--port` | `--port /dev/ttyUSB0` or `LG_SERIAL` |

## 8. What this path does not build

Kernel, kernel modules and the MTK signature are not rebuilt: the baseline
supplies one matched p25 + WiFi set, and the build is userspace-only. A kernel
change is the `kernel,wifi-modules,boot,update-kernel,bundle` stage chain plus
[boot-image-signing.md](../reference/boot-image-signing.md); the WiFi rebuild
routes are [image-build.md](image-build.md) section 2.
