# How a p25 boot image is signed

The lab's p25 image must carry MediaTek's image signature or LK rejects slot A.
The signer is [mtk_sign.py](../../tools/build/mtk_sign.py), an independent
implementation; the vendor SDK's `sign_flow.py` is no longer used. The vendor
**inputs** - the static cert1 block and the IMAGE test key - remain vendor
material under `_local/` and are not part of this repository.

## The chain

LK verifies a two-certificate chain:

- **cert1** is a static MediaTek root block (2256 B: a 512-byte header and a
  1733-byte certificate). It is the same block in every image.
- **cert2** is an image certificate (981-byte DER in a 512-byte header). Its
  TBS carries two SHA-256 hashes:
  - `A = sha256(image[page_size:])` - the boot image body;
  - `B = sha256(image[:page_size])` - the boot header page.
  Its signature is RSA-PSS/SHA-256 with a 32-byte salt, made by the IMAGE key
  that cert2 itself carries, over the cert2 TBS.

The signed image is the unsigned image, the cert1 block, the cert2 block, then
zeros to the partition size (32 MiB for p25).

## Commands

Extract the vendor inputs once from a signed image the device accepts:

```bash
python3 tools/build/mtk_sign.py extract \
  --image boot-g26.img --unsigned boot-g26-unsigned.img \
  --cert1-out _local/keys/mtk/cert1.bin --cert2-out _local/keys/mtk/cert2.der
```

Sign:

```bash
python3 tools/build/mtk_sign.py sign \
  --unsigned out/release/update-image/boot-update-unsigned.img \
  --cert1 _local/keys/mtk/cert1.bin \
  --cert2-template _local/keys/mtk/cert2.der \
  --image-key _local/keys/mtk/IMAGE_prvk.pem \
  --out out/release/update-image/boot-update.img
```

Verify on the host:

```bash
python3 tools/build/mtk_sign.py verify \
  --image out/release/update-image/boot-update.img \
  --unsigned out/release/update-image/boot-update-unsigned.img
```

`sign` refuses a key that does not match the cert2 public key, an image that
is not Android boot v2, a page size outside the supported set, and an output
larger than the partition. `verify` checks both hashes and the cert2
self-signature.

## The vendor inputs

The cert1 block, the cert2 template and the IMAGE key are vendor material:
obtain them under your own vendor licence, keep them under `_local/`, and never
commit or republish them. The lab's copies came from the
`lg6851f_sign_tool/` subtree of the pinned fork tarball; that subtree also
carries private test keys. The `python-mtk-sign` row of
[toolchain.lock](../../toolchain.lock) is the legacy vendor tool's Python pin;
the independent signer uses the host Python and the `cryptography` package
instead ([build-environment.md](build-environment.md)).

**A re-signed image is another image.** The generation registry
([kernel-build-governance.md](kernel-build-governance.md), section 4.4) holds
the hash of the image as first signed, and `deploy.py` refuses a boot image
that does not hash to it. To deploy a generation again, use the signed file
of record, not a new signature.

**The update kernel is signed by the same command.** `update_bundle.py create`
asserts the certificate in both boot images - and that the two carry the same
DTB, because one bundle is one generation.

## Two facts learned the hard way

1. **The signature covers the layout, so a DTB change needs a re-sign, not a
   patch.** Changing one string in `chosen/bootargs` and re-packing is enough to
   make LK refuse the image; the same cmdline change went through fine once it
   was signed again.
2. **A stale p25 row in `_local/flash-state.tsv` is worse than no
   row.** boot-g15 was flashed on 2026-11-17 and never recorded; the next session
   read the g14 row and had to prove the device's actual hash (`d303fca6...`)
   before it could trust what it was overwriting.
