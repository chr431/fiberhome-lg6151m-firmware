# patches/

**Every file in this directory is GPL-2.0.** Each patch is a diff against
GPL-2.0 kernel source - Linux 6.18.44 (the `linux-6.18.44` row of
[sources.lock](../sources.lock)) and the OpenWrt mt6990 fork (the
`openwrt-mt6990` row) - and reproduces that source as context. The patch text
is distributed under GPL-2.0; the full text is
[../LICENSES/GPL-2.0](../LICENSES/GPL-2.0). The MIT grant in
[../LICENSE](../LICENSE) covers the original V5 code in this repository, not
this directory.

## Why the label is a directory rule, not an SPDX line per file

The kernel patch bytes are the kernel series identity.
`tools/build/kernel_identity.py` hashes every `patches/kernel/*.patch` into
`series_digest`, and that digest is one of the five inputs to the kernel recipe
a deployed image is recorded against
([kernel-build-governance.md](../docs/reference/kernel-build-governance.md)
section 4). A comment-only edit to the 21 kernel patches would re-baseline every
recorded generation for a label that changes no code. The wifi patch is applied
to a disposable module tree, but the same directory rule keeps one answer for
both.

## Adding a patch

A new patch inherits this licence and needs no per-file header. A patch that
carries code under a different licence must say so in its own header and in
this file; it may not be added under the blanket rule above.
