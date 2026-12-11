# Board data

Board-specific DTS, GPIO/LED/fan mapping, partition layout, and hardware
revision data. No vendor firmware or calibration blobs.

## `mt6990-fiberhome-lg6151m.dts`

The board's device tree - the file the kernel tree carries *before*
`patches/kernel/` changes it ([ADR-0023](../../docs/adr/0023-board-dts-in-git.md)).

| fact | value |
|---|---|
| size | 176,248 B, 5,961 lines |
| sha256 | [dts.sha256](dts.sha256) (`660a0d1a...`) |
| used by | [kernel_build.sh](../../tools/build/kernel_build.sh), which builds the `dtb` from the tree this file is copied into |
| composed by | `patches/kernel/0010` and `0012` give the file g19 is built from, `46287a94...` - the oracle in [test_board_dts.py](../../tests/unit/test_board_dts.py); compiled it is the g19 DTB (121,387 B, `cda415cc...`), which differs from the g18 DTB by exactly one node, the Reset key's ([ADR-0043](../../docs/adr/0043-reset-key.md)) |
| ancestor | the `13179415360/openwrt-mt6990-lg6851f` board DTS (a real-hardware skeleton), pinned in [sources.lock](../../sources.lock) |

**Where it came from.** Not a decompile of the vendor DTB. It started as the
community `lg6851f` board DTS, and every local fact was then checked against
the stock boot DTB (md5 `686160767c2340a09919ad0f0e10a68b`, `model =
"evb6990_cpe_mt7992_emmc"`: memory, CPUs, both UARTs, both MMCs, pinctrl and the
power controller all match). The hand edits since are marked in place with
comments - the SGMII lane rewrite and its two PHYs (2026-11-11, moved out of
`0005` into this file on 2026-11-25), the Type-C
connector node and `dr_mode` (`0010`), the `pwmleds` compatible (`0012`), the
console level `loglevel=4` (2026-11-24, until then only in the built DTB) - and
the `root=/dev/mmcblk0p26 rootwait rootfstype=squashfs` bootargs that mount
this board's rootfs.

**Why it is tracked verbatim.** The build composes this file with two patches
and has to reproduce, byte for byte, the file the current kernel was built from;
any edit here moves that oracle - and since g18 the ethernet lane rewrite and
the PHY reset GPIOs are part of *this* file rather than a patch applied on top
of it, because two layers describing one node is how they drift apart. Two
consequences worth knowing:

- the comment at the top of the file is the 2026-11-01 lab note and still says
  `chosen/bootargs` carries "no root=" - it does, since 2026-11-08. The text is
  left alone because the file is a build input, not a narrative: provenance is
  this page;
- a DT change is a change to this file, plus - where a driver needs it - the
  patch that carries the other half of the pair. Land both in one pull request
  and re-run `python -m unittest tests.unit.test_board_dts`.

## Layout

| file | what |
|---|---|
| `mt6990-fiberhome-lg6151m.dts` | the board DT (above) |
| `dts.sha256` | the pin the build checks |
| `README.md` | this page |

The partition layout is [flash-state.tsv](../../flash-state.tsv)'s subject; the
GPIO, LED and fan mapping lives in the DTS itself and in
[hardware-driver-gaps.md](../../docs/archive/reference/hardware-driver-gaps.md).
