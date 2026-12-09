# Onboarding baseline 2026.12

This package is what makes a fresh clone able to build an image that boots.
It carries the four inputs the repository does not build from nothing:

| what | files | why it is here |
|---|---|---|
| base rootfs | `files/rootfs-5.0.0-alpha.48.dev.10.squashfs` (26,677,248 B; staged to `_local/baseline/base.squashfs`) | `rootfs_release.py` overlays a base; the repository has no from-zero rootfs |
| signed p25 | `files/boot-g26.img` (33,554,432 B) | LK verifies the MTK chain; the cert1 block and IMAGE key stay local, so a clone cannot sign a new one |
| prebuilt WiFi set | hostapd, hostapd.mlo, nft, five `.ko` | rebuilding hostapd needs a hostap.git checkout + libnl, and the modules need the kernel tree that built p25 |
| mt7996 firmware | 13 `mt7992_*.bin` files | redistributable linux-firmware blobs; hashes owned by `packages/p4-firmware-inventory.tsv` |

Base is `5.0.0-alpha.48.dev.10`; the boot image is generation **g26** and is
the p25 the WiFi modules in this package were built against. Do not mix this
p25 with modules from another build.

## Install

```sh
python3 tools/build/fetch_inputs.py --baseline releases/baseline/2026.12 --toolchain --stage
```

The installer verifies every file's size and SHA-256 against `manifest.json`
before copying, and refuses to overwrite a different local file without
`--force`. Destinations are listed in the manifest; the two you will name by
hand are `_local/baseline/base.squashfs` and `_local/baseline/boot-g26.img`.

## Hashes

- `manifest.json` sha256 `243e9d97fb990e57182c5ef652333e0f6dfe14ca091097129f5ba3d73a0f8cf8`
- `SHA256SUMS` sha256 `ae3c8c9a70230f9341ba9b03aca34352c7b6e285096d9c929bec82597f001f42`

`SHA256SUMS` covers every entry in `files/` plus `LICENSE`, `NOTICE`, and all
licence texts from `LICENSES/` shipped beside it (`Apache-2.0`, `BSD-3-Clause`,
`GPL-2.0`, `ISC`, `LGPL-2.1`, `MIT`, `MPL-2.0`).

## Signing status

The manifest is **not signed yet**: the release key
`_local/keys/release_ed25519` is passphrase-protected and the passphrase is
not stored on this workstation. Integrity is still checked (manifest hashes are
in this tracked directory and every copy is verified). Before uploading the
package as a release asset, sign it where the key is unlocked:

```sh
ssh-keygen -Y sign -f _local/keys/release_ed25519 -n v5-release manifest.json
ssh-keygen -Y verify -f docs/reference/release_allowed_signers -I release@v5 \
  -n v5-release -s manifest.json.sig - < manifest.json
```

`fetch_inputs.py` warns when the signature is absent and refuses one that does
not verify.

## Upload

Upload the whole directory, `files/` included, as one release asset archive
(or as individual assets keeping the `files/...` paths). `fetch_inputs.py`
accepts either the extracted directory or the downloaded archive once
extracted. Do not upload `files/` as a separate flattened set: the manifest
names paths, not basenames.
