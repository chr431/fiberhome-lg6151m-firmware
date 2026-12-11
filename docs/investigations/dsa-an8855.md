# P1.2 wired LAN: the AN8855 DSA nodes missing from the LG6151M DTS

## Question

The V5 6.18.44 kernel registers `eth0`/`eth1` as bare MediaTek MACs, `eth1`
comes up as a fixed 2.5G link and its RX counter never moves, and no
`lan1..lan4` netdev exists. The board has a 4-port GbE switch (plus a 2.5G
uplink to the SoC). Is the missing wired LAN a device-tree problem that can be
fixed without touching the kernel image, and if so what is the minimal,
reviewable change and the exact way to fly and roll it back?

Status: **host phase complete; device phase not run.** No p25/p26/p1 write, no
cold boot and no COM6 session was part of this work. Nothing here claims a
working LAN. **Lead decision (2026-11-09): p25 is not flashed tonight.** The
patch, the DTB and the signed boot image are staged for the next attended
window; the reasoning is in [the flash gate](#flash-gate-why-p25-is-not-flashed-tonight).

## Conclusion

- **Cause**: the DTS describes an empty `mdio-bus` and no switch, so no DSA
  driver can bind; the V5 image builds the AN8855 MFD/switch/mdio/efuse and
  PHY drivers, but the stock DTB's `mediatek,mt753x` compatible has no match in
  this kernel. The wired LAN cannot work from device tree as shipped.
- **Fix (ready)**: two DTS patches (p26 root bootargs restore + AN8855 MFD,
  switch, internal PHY and CPU-port nodes on `gmac1`), a validated DTB
  (`ce6c85dd...`, 123,182 bytes) and a signed 32 MiB boot image
  (`b3e66331...`) built with the unchanged `Image` and the MTK mt2737
  sec_level_0 test chain.
- **Not flashed**: p25 keeps the 2026-11-08 V5 image, p26 and p39 are untouched,
  and no device was opened for this work (see the
  [flash gate](#flash-gate-why-p25-is-not-flashed-tonight)).
- **Still unknown until a device run**: the AN8855 MDIO address on this board,
  the internal-PHY/port order, the reset polarity on hardware, and whether the
  calibration path is needed.

## Method

1. Read the drivers that the V5 image actually contains, not the vendor naming:
   `drivers/mfd/airoha-an8855.c`, `drivers/net/dsa/an8855.c`,
   `drivers/net/mdio/mdio-an8855.c`, `drivers/nvmem/an8855-efuse.c`,
   `drivers/net/phy/air_an8855.c` and `drivers/net/ethernet/mediatek/mtk_eth_soc.c`
   in the pinned lab kernel tree ([sources.lock](../../sources.lock)).
2. Cross-check the required node shape against four in-tree DT users of the same
   switch in the pinned OpenWrt MT6990 tree: `mt7981b-cmcc-rax3000m.dts`,
   `mt7981b-xiaomi-mi-router-common.dtsi`, `mt7987a-tenda-be12-pro.dts`,
   `mt7987a-routerich-be7200.dts`.
3. Read the stock V4 boot DTB (`_local/work/v5_stock_boot_b.dtb`, decompiled to
   `.dts`) for the vendor switch node, GPIOs and CPU-port description.
4. Author the patch, apply it to both DTS copies, compile with `cpp` + `dtc`,
   validate with `fdtget`, rebuild the boot image with
   [bootimg.py](../../tools/build/bootimg.py) and sign it with the existing MTK
   mt2737 sec_level_0 test chain.
5. Every claim below is tagged `verified` (two independent sources agree),
   `observed` (one reproducible source) or `unverified`.

Artifacts live outside git under `_local/work/p1-dsa/` and
`_local/build/p1-dsa/`; raw logs are in (local workstation capture).

## Evidence

### E1. The V5 kernel has the AN8855 stack but the stock node cannot bind (verified)

The built kernel config (`_local/build/p1/kernel-v5/config`) carries:

```
CONFIG_NET_DSA=y
CONFIG_NET_DSA_AN8855=y
CONFIG_MFD_AIROHA_AN8855=y
CONFIG_MDIO_AN8855=y
CONFIG_AIR_AN8855_PHY=y
CONFIG_NVMEM_AN8855_EFUSE=y
CONFIG_NET_DSA_TAG_MTK=y
CONFIG_NET_DSA_MT7530=y
CONFIG_NET_DSA_MT7530_MDIO=y
```

`System.map` shows `an8855_mfd_probe`, `an8855_switch_probe`,
`an8855_mdio_probe`, `an8855_setup` and `an8855_get_tag_protocol`, so the
AN8855 families are built into the image, not modules. The image also contains
`mt7530` symbols, so an earlier note that the image has "zero mt753x strings"
is wrong for `mt7530`: what is absent is the literal compatible
`mediatek,mt753x` that the stock V4 DTB uses. `mt7530.c` in this tree matches
`mediatek,mt7530`/`mediatek,mt7531`/`mediatek,mt7621` only, so the stock
`gsw@0` node cannot bind in V5 even with the MT7530 driver present.

Consequence: a device-tree-only fix has to describe the switch with the AN8855
bindings.

### E2. What the stock DTB says about the switch (observed)

The vendor `gsw@0` node carries `compatible = "mediatek,mt753x"`,
`mediatek,mdio = <&mdio_bus>` (a phandle, not an address),
`mediatek,portmap = "lllllw"`, `reset-gpios = <&pio 53 GPIO_ACTIVE_HIGH>`,
`interrupt-parent = <&pio>`, `interrupts = <52 2>` (edge falling), and one
child `port@5` with `phy-mode = "sgmii"` and a 2500/full fixed-link. The node
has **no `reg`**, because the vendor driver uses the `mediatek,mdio` phandle
instead of an MDIO child node.

The V5 lab DTS (`tools/labkernel/dts/mt6990-fiberhome-lg6151m.dts`) kept the
ethernet controller, `gmac0`, `gmac1` (both `2500base-x` + fixed-link) and an
**empty `mdio-bus`**; the switch node was dropped, which is exactly the
"bare 2.5G MAC" behaviour above.

### E3. Node shape the drivers require (verified against source and 4 in-tree boards)

The MFD driver is an **MDIO driver**: its probe takes the switch address from
`mdiodev->addr`, so the MFD node must be a child of the SoC `mdio-bus` with a
`reg`. It then spawns three cells matched by compatible: `airoha,an8855-efuse`
(nvmem), `airoha,an8855-switch` (platform, DSA) and `airoha,an8855-mdio`
(platform, MDIO passthrough for the internal PHYs).

The DSA driver reads only two properties itself: `reset-gpios` (named
`reset`) and `airoha,ext-surge`, which is what enables per-PHY R50
calibration; the calibration values are read through the efuse nvmem cells
`tx_a..tx_d` of each internal PHY. Ports, PHY handles, CPU-port `ethernet`
phandles and fixed-links are handled by the DSA core. All four in-tree boards
use the same layout:

```
&mdio_bus { mfd@1 { compatible = "airoha,an8855-mfd"; reg = <1>; ... }; };
  efuse            -> airoha,an8855-efuse + fixed-layout cells
  ethernet-switch  -> airoha,an8855-switch, reset-gpios, ports
  mdio             -> airoha,an8855-mdio, phy@1..phy@4
```

with `port@0..3` mapping to `phy@1..4` (`phy-mode = "internal"`) and the CPU
port at `port@5` (`ethernet = <&gmacN>`, `phy-mode = "2500base-x"`, 2500
fixed-link). The conduit MAC keeps its own fixed-link on the reference boards
(e.g. `gmac0` in `mt7981b-cmcc-rax3000m.dts`), so the existing `gmac1`
fixed-link stays.

Two facts this board cannot supply from the stock DTB and that the patch marks
in comments: the switch/PHY MDIO address (all reference boards use 1; the stock
node has no `reg`) and the back-panel jack order of `lan1..lan4` (no such
switch is fitted on this board).

### E4. The patch (`_local/work/p1-dsa/patches/`, not committed)

| Patch | SHA-256 | Content |
|---|---|---|
| `0001-dts-lg6151m-restore-p26-root-bootargs.patch` | `f38e5b3f5c0596f1f271b13c444de88bdd65908666d5f8fd8600c0588377f832` | re-adds `root=/dev/mmcblk0p26 rootwait rootfstype=squashfs` to `chosen/bootargs` |
| `0002-dts-lg6151m-add-an8855-dsa.patch` | `e4e1cb9198f35b1c705ef3f7ce3c1be00d9820192125be8864389ae39e6682ae` | adds `mdio-bus/mfd@1` + `efuse`/`ethernet-switch`/`mdio` children, 4 LAN ports, 2.5G CPU port on `gmac1` |

Patch 0001 exists because the flown 2026-11-08 image already carries the p26
root cmdline (its DTB is 120,555 bytes with `root=`), while the tracked DTS
text lost it; rebuilding the DTB from the tracked DTS silently produced a
120,503-byte DTB without `root=`. Keeping source and artifact in sync is part
of the fix, not cosmetic.

Patch 0002 adds explicit `phandle` values (`0x200`-`0x217`) to every new
node. The DTS is decompiled vendor source where some nodes carry explicit
phandles and others are numbered by `dtc`; without explicit values the new
labels shift the auto-numbered phandles of existing regulators and pinctrl
nodes and the "diff a reviewer reads" stops being additive. With them the
structural diff against the flown DTB has **zero removed or changed lines** and
189 added lines, all inside the new subtree.

Apply to either DTS copy (both are currently byte-identical):

```bash
patch -p1 -d <dir-of-dts> --input=_local/work/p1-dsa/patches/0001-dts-lg6151m-restore-p26-root-bootargs.patch
patch -p1 -d <dir-of-dts> --input=_local/work/p1-dsa/patches/0002-dts-lg6151m-add-an8855-dsa.patch
```

Copies that must stay in sync: `tools/labkernel/dts/mt6990-fiberhome-lg6151m.dts`
(public lab source) and `arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dts`
in the lab kernel tree. The patches were dry-run and applied against both.

### E5. Host validation (verified)

```
cpp -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
    -I <lab-kernel>/include -I <lab-kernel>/arch/arm64/boot/dts \
    -o preprocessed.dts mt6990-fiberhome-lg6151m.dts
dtc -I dts -O dtb -o mt6990-fiberhome-lg6151m-dsa.dtb preprocessed.dts
```

`dtc`: 0 errors; no warning names a new node. `fdtget` on the built DTB:

| node | property | value |
|---|---|---|
| `mdio-bus/mfd@1` | compatible / reg / interrupts | `airoha,an8855-mfd` / 1 / `52 2` |
| `.../ethernet-switch` | compatible / reset-gpios | `airoha,an8855-switch` / `5 53 0` |
| `.../ethernet-switch/ports/port@0..3` | label / phy-handle | `lan1..lan4` / matches `phy@1..4` phandles |
| `.../ports/port@5` | ethernet / phy-mode / speed | `gmac1` phandle / `2500base-x` / 2500 |
| `.../mdio` | compatible / children | `airoha,an8855-mdio` / `phy@1..phy@4` |
| `.../efuse` | compatible | `airoha,an8855-efuse` + 16 fixed-layout cells |

DTB: 123,182 bytes, SHA-256 `ce6c85dd4762b90a8dea0e624e58794f88bc8a7bc883480e728d3ea2ac99c7fb`.

`chosen/bootargs` of the built DTB contains `init=/init`,
`root=/dev/mmcblk0p26`, `rootwait`, `rootfstype=squashfs`, `panic=10`,
`pci=pcie_bus_safe` and `console=ttyS0,921600n1`.

### E6. Boot image built and signed (verified, host only)

```
python3 tools/build/bootimg.py --config configs/boot/lg6151m-boot-v2.json \
  --kernel _local/build/p1/kernel-v5/Image \
  --dtb _local/work/p1-dsa/out/mt6990-fiberhome-lg6151m-dsa.dtb \
  --out _local/build/p1-dsa/boot-v5-dsa-unsigned.img \
  --report _local/build/p1-dsa/boot-v5-dsa-unsigned.json
```

then the MTK test chain, exactly as the 2026-11-08 first boot did: run
`sign_flow.py image mt2737 default hsm=1 root_key_path=<...>/RSA2048/ROOT
oem_key_path=<...>/RSA2048/IMAGE root_key_padding=pss` with
`PRODUCT_OUT` pointing at a directory containing `boot.img` (copy of the
unsigned image), take `boot-verified.img`, and `truncate -s 33554432`. The
signer, cert1 (`sec_level_0/cert1/boot_cert1.der`) and the test keys are in the
lab OpenWrt tree; python 3.10 comes from the lab uv tree.

| Artifact | SHA-256 | Bytes |
|---|---|---:|
| unsigned | `f8ab24c92229b5ef2c04ada3eb87b2def275570b19e9983fc1dd5dc1594e5254` | 9,080,832 |
| signed raw | `5e15fadbe1792499352a9a783e8cde8028ec1f1c6dba26f10a06a90b8e8aecf6` | 9,084,592 |
| p25 image (32 MiB) | `b3e663311defadc849d877b722999e6d0b3e1af1045310ebcf4925fae48e6bce` | 33,554,432 |

Header checks: `ANDROID!`, header v2, page 2048, header size 1660, name
`mt6990`, cmdline `bootopt=64S3,32N2,64N2 `, dtb_addr `0x01f00000`,
dtb size 123,182, kernel gzip 8,952,708 bytes decompressing to the unchanged
24,467,464-byte `Image` (`cd663ecc...b4803b390`). Budget: 9,079,086 bytes
used of 32 MiB, **72.94% free** (the unsigned image keeps the 10% margin).
cert1 is embedded at offset 9,080,832.

Byte map against the flown 2026-11-08 image (`f89eae67...`), aligned at the
same offsets: boot-v2 header id (20 bytes), the header `dtb_size` field,
the DTB region (8,955,904-9,079,086) and the MTK signature tail. No other byte
differs, i.e. the kernel and the image layout are untouched.

## Risks

| Risk | Effect if it happens | Mitigation / detection |
|---|---|---|
| Wrong MDIO address (1 assumed) | `an8855_mfd_probe` still binds but `an8855_switch_probe` fails `an8855_read_switch_id` with `-ENODEV`; no `lan*`, `eth1` behaves as today | non-fatal: the board still boots; the console `dmesg` shows the switch-id mismatch |
| Internal PHY order / labels | `lan1..lan4` may not match the back-panel jack labels | cosmetic; fix after the first boot by swapping `phy-handle`s |
| `reset-gpios` polarity (GPIO53, active-high in DT) | switch held in reset, no PHY, no LAN | same non-fatal path; polarity comes from the stock DTB and all reference boards |
| PHY calibration path (`airoha,ext-surge` + efuse cells) | if nvmem cells do not resolve, AN8855 PHY `config_init` fails and the PHYs do not probe | fallback is to delete the single `airoha,ext-surge` line and rebuild; the cells stay harmless |
| GPIO52 IRQ | the 6.18 an8855 series never requests an IRQ; the property is documentation only | no effect either way |
| DTB that hangs the kernel | `panic=10` recovers **only a kernel panic** (reboot after 10 s). A silent hang before/inside the kernel, or an LK-stage failure, needs a power cycle (a socket command since 2026-11-14 - power-cycle). The hardware watchdog is not enabled by this DTB, so it is not a fallback | keep the serial logger running for the first boot; plan the flash in a night window; `_local/work/p1-dsa/reboot-loop.sh` records the cycle |
| Boot that never reaches a shell | no network/SSH in the P1 rootfs, so recovery is serial or LK only | the current V5 p25 image is kept on the device under `/data/v5/update/boot-v5-signed.img`; the p39 B slot stays the official fallback; see [recovery](../runbooks/recovery.md) |
| TRY_A counting | LK increments the try counter every boot while no V5 boot-done service clears it | run the four-fold p26 gate and clear TRY_A only through `p1`@2061 after the boot is confirmed, as in the first-boot report |

No physical power-cycle automation existed when this was written on 2026-11-09:
every device step here then needed the operator. Since 2026-11-14 the board is
on a serial-controlled mains socket, so a cold boot is a command
(power-cycle).

## Decision (2026-11-09): p25 stays unchanged tonight

The artifact is ready but **not flashed**. Lead rationale, recorded verbatim in
substance:

- No physical power cycle was available on this bench on 2026-11-09. `panic=10`
  recovers only a kernel that actually panics; a DTB/driver hang before or
  outside the panic path, or an LK-stage failure, needed a human at the power
  plug. That stopped being true on 2026-11-14: the board is on a
  serial-controlled mains socket, so a cycle is a command
  (power-cycle).
- The P2-P5 skeleton does not depend on wired LAN: serial, the WiFi attempt and
  the USB RNDIS attempt cover management for now.
- The artifacts are exactly what the next attended window needs, so nothing is
  lost by waiting.

Consequence: `p25` keeps the 2026-11-08 V5 image
(`f89eae67...201f69d8`), `p26` and `p39` are untouched, and this
investigation stays `draft` until the device phase runs.

## Flash gate (why p25 is not flashed tonight)

| Condition | Tonight | Why it blocks |
|---|---|---|
| 10 cold boots possible | no | on that night cold boots needed an operator at the power plug and a script could not pull power on this bench; the socket cycles the mains now (power-cycle) |
| Recovery path if the new DTB hangs | partial | soft reboot ("reboot" over serial/SSH) recovers a booted system; the LK interrupt over the serial console recovers a bootloader stage; neither exists if the kernel hangs before the console comes up |
| TRY_A handling | not in place | LK increments TRY_A on every boot and the P1 rootfs has no boot-done service that clears it; repeated boots without the four-fold gate would be a bootctrl hazard |
| Rollback copy on device | present (verify before use) | the current V5 boot image is kept at `/data/v5/update/boot-v5-signed.img`; the p39 B slot remains the official fallback |
| p26 / p39 | untouched | this change is a DTB-only change inside p25; no rootfs or B-slot write is involved |
| Night window + Lead approval | not granted for this change | [night-window](../archive/runbooks/night-window.md) discipline |

So the gate is: an attended window, the raw COM6 logger attached, a verified
on-device rollback copy of the current p25 image, and a TRY_A plan. The
operator at the plug was part of it until 2026-11-14, when a power cycle
became a command (power-cycle). Until the gate
passes, the image below stays a host-side artifact.

## Device test plan (next attended window)

Preconditions: Lead review of both patches; night window
([night-window](../archive/runbooks/night-window.md)); the power socket for the cold
boots (power-cycle); raw COM6 logger running;
device lock held; `p39` untouched and its hash recorded.

1. Record `sha256` of `p25`, `p26`, `p39` (p39 read-only) and the 10-byte
   bootctrl; confirm `/data/v5/update/boot-v5-signed.img` (current V5 boot
   image) is readable and matches the recorded `p25` hash.
2. Transfer `boot-v5-dsa.img` (33,554,432 bytes,
   `b3e663311defadc849d877b722999e6d0b3e1af1045310ebcf4925fae48e6bce`) and
   verify the hash on-device before writing.
3. Write **p25 only** (`/dev/mmcblk0p25`), read it back and compare the hash.
   Never write `p39`; `p26` is not part of this change.
4. Cold boot with the serial logger running. Expected markers: no `Kernel
   panic`, `an8855` lines in `dmesg`, `lan1..lan4` netdevs, `eth1` carrier.
5. Run `_local/work/p1-dsa/hw-smoke.sh` (read-only) and archive its log; run
   `_local/work/p1-dsa/reboot-loop.sh` for the M1 cold-boot count once the
   boot-done/TRY_A service exists.
6. Only after the four-fold p26 gate passes, clear TRY_A through `p1`@2061 and
   read back the shape `0f 00 01 00 00 0e 00 01`.
7. Recovery inside the window: soft reboot for a booted-but-wrong system; the
   LK interrupt over serial for a bootloader-stage problem
   ([lk-bootctrl](../runbooks/lk-bootctrl.md)); physical power cycle only for a
   hard hang, which is a socket command
   (power-cycle).
8. Rollback: rewrite p25 from `/data/v5/update/boot-v5-signed.img`, read back
   the hash, cold boot, and confirm the pre-change behaviour returns. Do not
   touch `p39`.

## Confidence

| Claim | Confidence | Basis |
|---|---|---|
| Missing switch node is the cause of no LAN | high | kernel config + source + stock DTB + empty `mdio-bus` |
| The patch compiles and describes the driver-expected shape | high | `dtc` + `fdtget` + 4 in-tree boards + driver source |
| The image is signed with the same chain as the flown one | high | cert1 embedded, same signer recipe, same size/layout |
| The switch binds on this board | medium | MDIO address 1 and PHY order are unverified on this board |
| LAN actually passes traffic after this DTB | unverified | needs the device step above |

## E10. Correction 2026-11-09 (device evidence): there is NO switch on this board

The AN8855/MT753x premise of this investigation is **wrong**. Live evidence from
the vendor firmware while it was running on the device (reached over LAN after an
LK slot-B fallback; read-only sandbox shell, `ls` on sysfs):

| Observation | Command | Result |
|---|---|---|
| MDIO bus has two devices only | `ls /sys/bus/mdio_bus/devices` | `mdio-bus:05`, `mdio-bus:07` |
| eth1 PHY | `ls -l /sys/class/net/eth1/phydev` | -> `mdio-bus:05` = **RTL8211F** (1G) |
| eth0 PHY | `ls -l /sys/class/net/eth0/phydev` | -> `mdio-bus:07` = **RTL8221B-VB-CG** (2.5G) |
| bridge | `ls /sys/class/net/br0/brif` | `eth0 eth1 ra0 rai0` (no lan1..lan4) |
| switch drivers | `ls /sys/bus/platform/drivers/mt7530-mmio`, `.../mt753x` | registered, **no bound device** |
| ethernet driver | `ls /sys/bus/platform/drivers/mtk_soc_eth` | `15100000.ethernet` |

Consequences:

1. The wired LAN is **two MACs with one PHY each**, bridged into `br0`. The
   vendor `gsw@0` DT node exists but never binds, and the ports forward through
   the vendor's own bridging, not through a switch driver.
2. The V5 DTB is wrong in a different way than assumed: it declares
   `fixed-link 2500base-x` on **both** `gmac0` and `gmac1` and leaves `mdio-bus`
   empty, so neither PHY is ever driven. `eth1` therefore has a synthetic
   carrier, `RX=0`, and nothing works - which is exactly what the device shows.
3. The AN8855 node set was built for hardware that is not present; the
   27-address MT753x scan on 2026-11-09 (all timeouts; `chip 0` at addresses 0
   and 5) is consistent with there being no switch at all.

Minimal V5 fix (staged, not yet flown): add `ethernet-phy@5` / `ethernet-phy@7`
under `ethernet@15100000/mdio-bus`, drop both `fixed-link` blocks, set
`gmac0 { phy-handle = <&ethphy7>; phy-mode = "2500base-x"; }` (eth0, 2.5G) and
`gmac1 { phy-handle = <&ethphy5>; phy-mode = "sgmii"; }` (eth1, 1G). Both PHY
drivers are already built in (`CONFIG_REALTEK_PHY=y`).

Status: host artifact ready (`_local/build/p1-phy/boot-phy.img`, `10597ee3...`,
36,220-byte surgical patch against `f89eae67...`); device phase blocked on
restoring p25 after the slot-B fallback.

## E11. Vendor ground truth (2026-11-10): PHY mapping and the SGMII contract

The stock 5.15.134 kernel image was recovered from `/dev/mmcblk0p38` (boot_b)
over the serial console (`_local/work/vendor/vendor_kernel.gz` -> a 20,227,004
byte arm64 `Image`) and inspected statically. This replaces every earlier guess
about which MAC drives which PHY and about the SoC SerDes setup.

### E11.1 The vendor patches the board DT at runtime

`mtk_eth_soc_overlay` scans the MDIO bus and applies one of **26 embedded DT
overlays** (fdt blobs at image offset 0xc86ae0 .., extracted to
`_local/work/vendor/overlays/`). The vendor boot log of 2026-11-08 shows the
result on this board:

| Observation | Value |
|---|---|
| mac@0 overlay | `mac0_rtl8211` -> RTL8211F at MDIO **addr 5** |
| mac@1 overlay | `mac1_rtl8221_1` -> RTL8221B-VB-CG at MDIO **addr 7** |
| exported symbols | `phy0_1g`, `phy1_2p5g` |

So **mac@0 (eth0) is the 1G RTL8211F lane and mac@1 (eth1) is the 2.5G RTL8221B
lane**. The V5 DTB had them swapped (gmac0 -> ethphy7, gmac1 -> ethphy5), which
alone explains "link is up, RX = 0": the MAC was driving a SerDes lane whose
PHY sat on the other lane.

### E11.2 Every vendor PHY overlay uses SGMII, never 2500BASE-X

`ovl-05` (mac0_eth_1g), `ovl-06` (mac1_eth_1g), `ovl-07` (mac0_eth_2p5g) and
`ovl-08` (mac1_eth_2p5g) all say `phy-mode = "sgmii"`. The 1G overlays add
`reset-gpios = <&pio 51 1>` (mac0) / `<&pio 53 1>` (mac1),
`reset-assert-us = 15000`, `reset-deassert-us = 500000`, `full-duplex`,
`pause`.

### E11.3 The MT6990 PCS is forced SGMII; the line rate selects gen1/gen2

`mtk_sgmii_setup_mode_force()` (image offset 0x4942e0) resolves the speed and:

* `ANA_RGC3[3:2]` = 0x4 (3.125G) when speed == 2500, else 0 (1.25G);
* `SGMSYS_SGMII_MODE` = **0x31120009** unconditionally (SGMII_IF_MODE, force);
* clears BMCR AN enable, clears `SGMSYS_QPHY_PWR_STATE_CTRL` bit 4, writes
  `0x24 = 0x001000fa`, then releases PHYA again;
* calls the analog table for that rate:

| speed | function | table |
|---|---|---|
| 1000 | image 0x86d8d4 | gen1, 1.25G |
| 2500 | image 0x86dc80 | gen2, 3.125G |

Both tables are the same sequence with nine different writes:

| register | gen1 (1.25G) | gen2 (3.125G) |
|---|---|---|
| `0x00f8[8:0]` and `[25:16]` | 0x0fa | 0x09c |
| `0x50ec[12:8]` | 6 (gen1 only) | - |
| `0x3014[15:8]` | 0x08 | 0x50 |
| `0x3018[15:8]` | 0x04 | 0x28 |
| `0x301c[15:8]` | 0x08 | 0x50 |
| `0x223c/40/44/48` | 0x20000000 | 0x14000000 |
| `0x50f8[31:16]` | 0x00ff | 0x0055 |
| `0x90d0[3:0]` | 9 | 7 |

The V5 driver had the gen2 table right but (a) rejected `sgmii` in
`mtk_pcs_mt6990_config()`, so eth1 could never configure at all, and (b) always
programmed 3.125G, so any 1G link would have run the wrong analog table.

### E11.4 Consequence for the V5 board DTS

`gmac0 -> ethphy5 (reset GPIO 51), phy-mode "sgmii"`;
`gmac1 -> ethphy7 (reset GPIO 53), phy-mode "sgmii"`; both `full-duplex` and
`pause`, matching the vendor overlays one for one.

## Open questions / disposition

- Confirm the AN8855 MDIO address and the internal-PHY order on hardware
  (`dmesg`, `/sys/class/mdio_bus/*`).
- Decide whether the four LAN ports need explicit `label` overrides for the
  back-panel jacks once the mapping is observed.
- The P1 rootfs has no procd/dropbear; LAN verification is limited to
  `ip link`/counters on the serial console until SSH lands.
- Disposition: keep both patches in `_local/work/p1-dsa/patches/` (untracked,
  Lead review pending). When the Lead accepts the approach, move the DTS change
  into the tracked board source and record the outcome in an ADR/reference note.
