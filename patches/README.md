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

## What V6 carries, and what it does not (reconciled 2026-12-13)

`patches/kernel/` is the kernel series and its only source: the rows in
[openwrt/kernel/series.map](../openwrt/kernel/series.map) say where each patch
goes. Two files are worth stating in full, because the first draft of this
reconciliation got the first one wrong (roadmap PR-4.4):

- **`kernel/0001-mt76-mt7996-drop-global-beacon-gcd.patch` - carried, path-rewritten.**
  The mt76 package applies its own patches and they carry no
  `drivers/net/wireless/mediatek/mt76/` prefix, so the series row strips it and
  writes `package/kernel/mt76/patches/999-mt7996-drop-global-beacon-gcd.patch`.
  The pin is not a second home: its six mt76 patches (`994`, `994a`, `996`, `997`,
  `998`, `999-…-skip-cal-free-efuse…`) do not include this one (measured
  2026-12-13 against `_local/work/lab-kernel/openwrt-mt6990-lg6851f-main.tar.gz`).
- **`wifi/0001-mt76-mt7996-eeprom-source-log.patch` - retired.** It was applied by
  `tools/build/wifi_module_build.py` to the V5 module tree; that builder went with
  the V5 userspace. On V6 the driver is built by the kernel's mt76 package, whose
  `999-mt7996-skip-cal-free-efuse-for-default-bin.patch` owns that decision path.
  The two `dev_info` lines are diagnostics no V6 run asked for, so they are not
  carried. The file stays tracked as the historical record of what the V5 module
  stack logged.
