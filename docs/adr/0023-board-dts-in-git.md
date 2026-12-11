# ADR-0023: the board DT is a tracked source file, not a patch set

> Status: **accepted 2026-11-18** by the Lead. It replaces the assumption that the board
> DTS could be rebuilt from `patches/kernel/` alone, and it puts the one file
> that decides whether the kernel can mount its own rootfs under a hash.

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 2 keeps the board DT as a shared platform asset.

## Context

The board DT is not the vendor's. It began as the `13179415360/
openwrt-mt6990-lg6851f` board DTS - a skeleton its authors state is
real-hardware verified - and every local fact was checked against the stock boot
DTB. The skeleton carries `SPDX-License-Identifier: GPL-2.0-or-later OR MIT`.
The MIT option is that repository's assertion over a DTS decompiled from the
stock DTB, not a grant from the silicon vendor; this project relies on the
GPL-2.0-or-later option, and the MIT option is recorded rather than
independently proved. After that it was **edited in the kernel tree by hand**,
several times:
the SGMII lane rewrite with its two PHYs (2026-11-11), the `p26` root cmdline
(2026-11-08), the Type-C connector and `dr_mode` (2026-11-16), the `pwmleds`
compatible (2026-11-17).

Only part of that reached git. Three patches carry dts hunks, and on 2026-11-18
none of them composed:

- `0005`'s dts hunk expected `phy-mode = "sgmii"` already in place, so it
  described a delta from a state the source tree did not hold - the tree still
  said `2500base-x` with a `fixed-link`. The lane rewrite it belongs to was
  made by hand and never recorded;
- `0012` applied with one line of fuzz, `0010` applied cleanly;
- the bootargs edit that mounts `/dev/mmcblk0p26` existed in **no tracked file
  at all**. It was documented as an uncommitted patch in
  [dsa-an8855](../investigations/dsa-an8855.md) E4 - "the tracked DTS text lost
  it" - and never closed.

So a rebuild from tracked files produced a DTB without `root=`: a kernel that
boots and cannot mount its rootfs. The only copy of the file the running kernel
was built from lived in a WSL tree outside git.

## Decision

**The board DT is a file in git, and the kernel tree copies it in.**

1. `board/lg6151m/mt6990-fiberhome-lg6151m.dts` is the board DT **as the
   kernel tree carries it**, before `patches/kernel/` applies. Its sha256 is
   pinned in `board/lg6151m/dts.sha256`; the build checks the pin.
2. A kernel build copies it into
   `arch/arm64/boot/dts/mediatek/` first
   ([runbook](../archive/runbooks/p1-build.md) section 3.1), then applies the patches.
3. Patches may still change the DT, but every dts hunk applies to **that file**
   with no fuzz and no rejects - the patches are a delta from a tracked state,
   not a reconstruction of one.
4. The composed result has **one oracle**: the file the current kernel was
   built from - `5c2c44f6...` for `boot-g17`, `ed08af24...` for g18.
   [test_board_dts.py](../../tests/unit/test_board_dts.py) composes base +
   patches in a temporary tree and compares that hash, so the chain is a test,
   not a claim.
5. A DT change is a change to this file, plus - where a driver needs it - the
   patch carrying the other half of the pair. Both land in one pull request,
   and the oracle hash moves with them.

## Consequences

- The DT has a history and a reviewer can diff it. The number, the PHY nodes and
  the bootargs that mount `p26` are all in git, and the "tracked text lost
  `root=`" defect cannot recur silently - the bootargs are in a pinned file and
  in the oracle.
- A fresh clone can build the DT without the vendor DTB, which
  [firmware.lock](../../firmware.lock) deliberately does not carry.
- The file is 5,893 lines of machinery-generated text with hand edits marked in
  place. Reviews are by delta, not by reading it end to end; the patch that
  composes with it is the reviewable unit.
- `0005`'s dts hunk grew from 15 lines to the whole lane rewrite (33 -> 50
  lines of context), and on 2026-11-25 it moved *out* of the patch into the
  base file: two layers describing one node is how they drift apart. The patch
  is now the driver change only.
- The kernel patches and this file are now coupled: a patch that drifts from the
  file fails the unit test, not the next boot.

## Alternatives rejected

- **Track the post-patch file only** (the then-current tree state). It makes the
  three dts hunks dead files, and the DT's history becomes one 174 KB blob with
  no delta to review; it also leaves the patches looking like provenance they
  are not.
- **Keep patches as the only mechanism.** Tried, and disproved above: the
  series did not compose, and the one edit that matters most for booting was in
  no patch.
- **Regenerate the DT from the vendor DTB.** Different tree: the vendor DT is
  6,213 lines with vendor-only nodes (an empty `mdio-bus`, `gsw@0`, vendor
  overlays) and no V5 additions. It stays the cross-check it always was - the
  md5 in the file's own header - not the source.

## Verification

```
board/lg6151m/mt6990-fiberhome-lg6151m.dts   3260ea45...  5,946 lines
  + patches/kernel/0010 + 0012         ->     123df1a3...  g18's file
```

Measured 2026-11-18: the three patches applied to the pinned file in a clean
temporary tree, no rejects, result byte-identical to
`/root/v5-kernel-g15/arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dts`
(the tree `boot-g15` was built from). Evidence:
(local workstation capture).

Re-measured 2026-11-24: the base carried `loglevel=8 ignore_loglevel` while the
DTB on the box carried `loglevel=4`, an edit made in a tree that no longer
exists; the base now carries the box's value, and the composed file compiled with
the kernel's own `dtc` is **byte-identical** to `boot-g17.dtb` on p25 (120,893 B,
sha256 `85ef1571...`), not merely equal in every other line. Oracle moved from
`0d7b0a45...` (`boot-g15`) to `5c2c44f6...`. Evidence:
(local workstation capture); the audit that found it is
[kernel-config-audit](../investigations/kernel-config-audit-2026-11-24.md)
section 5.2.

Re-measured 2026-11-25, for g18: `0005`'s dts half moved into the base file (the
lane rewrite, `managed = "in-band-status"`, the two PHY nodes) and the base
gained the vendor's PHY reset GPIOs - 51 and 53, `GPIO_ACTIVE_LOW`, 15 ms assert
/ 500 ms deassert (per [dsa-an8855](../investigations/dsa-an8855.md) E11.2) - plus
the removal of the three lab bootargs (`initcall_debug`, `page_owner=on`,
`kgdboc=`), and - after the first flash showed it - a `ramoops` region of the
kernel's own at `0x9dc40000` (LK's `mblock-9-pstore` block is rewritten at every
boot, so records kept there do not survive; measured on the box). The composed file now compiles to 121,267 B (`aa10a344...`), and the
diff against `boot-g17.dtb` is exactly those two changes. ramoops needed no DT
node: LK appends `ramoops.mem_address=0x9c100000 mem_size=0xe0000 ...` and
reserves the region itself, so g18 only has to build `PSTORE_RAM` in.
Evidence: (local workstation capture).

Re-measured 2026-11-27, for g19 ([ADR-0043](0043-reset-key.md)): the base
gained one node, the Reset key's button on pio 110, and nothing else. Base
`660a0d1a...` (176,248 B, 5,961 lines); composed with `0010` and `0012` at
fuzz 0 it is `46287a94...`, and against the g18 tree's file the difference
is that node and its comment. The compiled DTB is 121,387 B (`cda415cc...`)
and `fdtdump` finds exactly the `button-reset` node in the difference from
the g18 DTB; the `Image` is g18's size with 72 bytes apart, the build id.
One thing the g19 prepare showed: the tree the build copies, `/root/v5-kernel`,
is not pristine - it carries the board DT as it was edited by hand on
2026-11-08 (`218a4616...`), which git's file overwrites, as it did for g18.
The oracle is what says the result is right. Evidence:
(local workstation capture).
