# Build and Test Environment

> Host unit tests and static gates run on Ubuntu 24.04 (native Linux or WSL2)
> with zero `_local/` secrets or external downloads. Full firmware image
> builds pull pinned sources from [sources.lock](../../sources.lock) into
> `_local/` using the cross toolchains in [toolchain.lock](../../toolchain.lock).

## 1. Host test environment (`make check`)

`make check` runs all static linters, doc/schema/security gates, host C
compilation (`compile_check.py`), and the 147 host unit test modules.

On Ubuntu 24.04 (or WSL2 Ubuntu 24.04):

```bash
sudo apt-get update
sudo apt-get install -y gcc make python3 shellcheck libssl-dev liblua5.4-dev squashfs-tools
make check
```

Notes:
- On Windows with WSL2, `python3 tools/test/v5t.py` mirrors the working tree
  into a Linux filesystem cache before running tests so POSIX permissions,
  symlinks, and Unix sockets work cleanly and quickly.
- `compile_check.py` accepts Lua 5.4 headers either from system `liblua5.4-dev`
  (via `pkg-config`) or from a source-built `_local/build/lua/host/`.

## 2. Firmware cross-build prerequisites

Full kernel and rootfs builds must run on a Linux ext4 filesystem (under WSL2,
keep kernel build trees on the Linux filesystem rather than `/mnt/c` or `/mnt/d`).

| Component | Toolchain / Requirement | Owner |
|---|---|---|
| Linux kernel (`6.18.44-v5`) | `gcc-aarch64-linux-gnu` (`13.3.0`), `binutils-aarch64-linux-gnu` (`2.42`) | [kernel-build-governance.md](kernel-build-governance.md), [p1-build.md](../archive/runbooks/p1-build.md) |
| Static musl userspace (`src/`, `dnsmasq`, `nftables`, `openssl`, `lua`, `iproute2`, `ubus`, `usign`, `dropbear`) | `aarch64-linux-musl-cross` under `_local/toolchains/aarch64-linux-musl-cross` (or override `CROSS_BIN`) | [toolchain.lock](../../toolchain.lock) |
| BusyBox applet enumeration | `qemu-aarch64-static` (`qemu-user-static`) | [busybox_build.sh](../../tools/build/busybox_build.sh) |
| Rootfs packing (`zstd -19`) | `squashfs-tools` with ZSTD support (`mksquashfs`, `unsquashfs`) | [rootfs_release.py](../../tools/build/rootfs_release.py) |
| Signed `.v5u` OTA bundles | `usign` + your own signing key matching `rootfs/etc/v5/keys/update.pub` | [update.md](../runbooks/update.md) |
| MTK `p25` boot image signing | Python 3 + `cryptography`; vendor cert1 block and IMAGE test key as local inputs (not redistributed) | [boot-image-signing.md](boot-image-signing.md) |

## 3. Source pins and build orchestration

- **External source archives** are pinned by URL and SHA-256 in
  [sources.lock](../../sources.lock) and fetched into `_local/` (never committed).
- **Vendor firmware boundary**: non-redistributable B0 images, modem blobs,
  and stock partition digests are recorded in [firmware.lock](../../firmware.lock).
  Building a rootfs image (`make image`) requires `--base-image` pointing to a
  compatible base SquashFS - the onboarding baseline's base, or a previous V5
  release rootfs ([build-inputs](build-inputs.md)).
- **Single-command image build** and stage order: see
  [image-build.md](../runbooks/image-build.md) and `make image-plan`.
