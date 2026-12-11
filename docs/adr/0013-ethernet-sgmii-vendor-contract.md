# ADR-0013: Wired Ethernet follows the vendor SGMII contract

Status: **accepted 2026-11-11**

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 2 keeps the DTS and the tracked kernel patches as shared platform assets.

## Context

Every earlier V5 DTB inherited the stock vendor DTB, which declares
`fixed-link 2500base-x` on **both** MACs and leaves `mdio-bus` empty. No PHY was
ever driven, so eth0/eth1 reported a synthetic carrier and RX stayed at zero.

The stock 5.15.134 kernel image was recovered from `/dev/mmcblk0p38` and
inspected statically (see [the AN8855 investigation](../investigations/dsa-an8855.md)
section E11). It shows the vendor never uses the stock node as written: at probe
time `mtk_eth_soc_overlay` scans the MDIO bus and applies one of 26 embedded DT
overlays. On this board the result is fixed and unambiguous:

| MAC | PHY | MDIO addr | overlay |
|---|---|---|---|
| mac@0 (eth0) | RTL8211F (1G) | 5 | `mac0_rtl8211`, reset GPIO 51 |
| mac@1 (eth1) | RTL8221B-VB-CG (2.5G) | 7 | `mac1_rtl8221_1` |

All four PHY overlays use `phy-mode = "sgmii"`; none uses `2500base-x`.
The PCS is always forced into SGMII (`SGMSYS_SGMII_MODE = 0x31120009`) and the
analog SerDes table is chosen by the **resolved link rate**: `mtk_sgmii_phy_gen1`
(1.25G) below 2.5G, `mtk_sgmii_phy_gen2` (3.125G) for 2.5G.

## Decision

1. The board DTS follows the vendor contract exactly:
   `gmac0 { phy-mode = "sgmii"; phy-handle = <&ethphy5>; }`,
   `gmac1 { phy-mode = "sgmii"; phy-handle = <&ethphy7>; }`, with
   `ethernet-phy@5` and `ethernet-phy@7` under `mdio-bus` and no `fixed-link`.
2. The MT6990 PCS accepts `sgmii`, `1000base-x` and `2500base-x`; it programs
   `ANA_RGC3` from the speed and re-runs the force-mode plus analog sequence at
   link-up, exactly where the vendor driver does it.
3. The analog driver implements **both** vendor tables and selects by speed.
   The gen2 table already matched the vendor byte for byte; gen1 differs in nine
   registers (0xf8, 0x50ec, 0x3014/0x3018/0x301c, 0x223c..0x2248, 0x50f8, 0x90d0).
4. eth0 is the 1G port, eth1 is the 2.5G port. Anything that assumes the old
   swapped mapping must be updated (the device `network.conf` points at eth1).

## Consequences

* A 1G link on either port now runs the 1.25G analog table; a 2.5G link runs the
  3.125G table. Mixing them was the second half of the "link up, no traffic" bug.
* The kernel must be built from the released configuration only
  ([p1-build runbook](../archive/runbooks/p1-build.md) section 10).
* PHY reset GPIOs (51 / 53) are described by the vendor overlays but are not yet
  wired into the V5 DTB; the PHYs come up because the bootloader leaves them out
  of reset. Adding them is a separate, testable change.
* Rate matching above 1G depends on the PHY (`pause`), which is why the vendor
  overlays carry `full-duplex; pause;` on the PHY node.
