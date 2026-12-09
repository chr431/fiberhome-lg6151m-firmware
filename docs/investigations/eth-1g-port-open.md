# The bottom 1G port passed no frames (resolved)

## Resolution (2026-11-11, alpha.12)

**Cause.** The MT6990 PCS drove SGMII lane 0 - the RTL8211F port - in forced
mode: `mtk_pcs_mt6990_mode_set()` wrote `SGMSYS_SGMII_MODE = 0x31120009` and
cleared `BMCR_ANENABLE` in both `pcs_config()` and `pcs_link_up()`, and it
ignored `neg_mode` entirely. No SGMII config word was therefore ever exchanged,
so the PHY kept its power-on default of 10 Mbps and nothing crossed the SerDes.
The MAC still reported link because its PCS has no reason to know better, and no
error counter moves when the far side simply never transmits a frame.

**How it was found.** Slot B was booted with the vendor kernel under
`init=/bin/sh` (the vendor driver probes before `init` runs, so its PHY overlay
and SGMII setup are already applied) and the registers were read through the
vendor's own debug interfaces - `/sys/kernel/debug/regmap/dummy-{ethsys,
sgmiisys,sgmiiphy}@*/registers` and `/sys/kernel/debug/mtketh/phy_regs` - which
also works around the vendor kernel refusing `/dev/mem` reads. The vendor runs
the two lanes differently; we ran them identically:

| register | vendor lane0 (1G) | ours lane0 | vendor lane1 (2.5G) | ours lane1 |
|---|---|---|---|---|
| +0x00 PCS ctl1 | `002c1140` (AN on) | `00040140` (AN off) | `00040140` | `00840140` |
| +0x08 advertise | `40014001` | `00000001` | `00000001` | `00000001` |
| +0x20 SGMII_MODE | `3112000b` | `31120009` | `31120009` | `31120009` |
| +0x2c | `00020000` | `0` | `0` | `0` |

Writing the vendor values into `sgmiisys0` from `/dev/mem` made the port pass
traffic immediately (`ping` 0% loss), which isolated the cause to those bits.

**Fix** ([patch 0005](../../patches/kernel/0005-pcs-mtk-lynxi-mt6990-sgmii-inband.patch)):
honour `PHYLINK_PCS_NEG_INBAND_ENABLED` in the MT6990 path - AN enable,
`0x3112000b`, and the MTK advertise word - and mark only `gmac0` as
`managed = "in-band-status"` in the board DTS, so the 2.5G lane keeps the
forced mode the vendor uses there.

**Verified** on alpha.12 from a cold boot: `eth0` carrier up at 1 Gbps,
`ping` 0% loss, SSH reachable, and `ctl1 = 0x002c1140` /
`sgmii_mode = 0x3112000b` / `advertise = 0xd8014001` read straight from the
boot chain. Evidence: (local workstation capture) (`notes.md`,
`vendor-socregs.txt`, `vendor-phyregs.txt`, `vendor-dmesg.txt`,
`sgdump-lane1-up-1g.txt`).

> **Symptom.** With the cable in the bottom port (RTL8211F, `eth0`, link up
> at 1 Gbps) the MAC receives nothing and the peer receives nothing. The top
> 2.5G port (RTL8221B, `eth1`) works with the same driver, the same DTS and
> the same bridge-less configuration.

## Measurements (2026-11-11, 02:00-04:00)

Device side, cable in the bottom port:

```
eth0: carrier=1 speed=1000
      rx_packets=0 rx_errors=0 rx_dropped=0 rx_crc_errors=0 rx_over_errors=0
      tx_packets=28 tx_errors=0
      phy_id=0x001cc916 (RTL8211F), phy_interface=sgmii
```

Host side: NIC Up, 1 Gbps, Connected; its unicast counters do not move while
the device pings, and its ARP entry for 192.168.9.1 stays Unreachable.

Promiscuous mode, an 8 s `ip link set eth0 down/up`, flushing a duplicate
address on eth1, and a full reboot all leave it at zero.

## What was compared, and is identical

The two SGMII lanes of the SoC were dumped from `/dev/mem` (small static
tools pushed over the serial console, see below):

| Block | lane 0 (bottom, dead) | lane 1 (top, works) |
|---|---|---|
| `sgmiisys@11304000/11305000` +0x00 | `00040140` | `00000140` |
| +0x08..+0x3c | identical | identical |
| +0xc0..+0xf4 (power state at 0xe8 = 0) | identical | identical |
| `sgmii_phy@11e50000/11e60000` | identical | identical |
| ethsys `15000014` (GMAC→SGMII mux) | `00110314` - both mux bits set | same register |
| `sgmiisys` +0x100..+0x140 (incl. ANA_RGC3 speed select at 0x128) | identical | identical |
| `SGMSYS_SGMII_MODE` (+0x20) | `31120009` (vendor forced-SGMII value) | `31120009` |
| `SGMSYS_QPHY_PWR_STATE_CTRL` (+0xe8) | 0 | 0 |

So **every SoC-side register of the two lanes is identical** - SerDes, mux, forced
SGMII mode, power state, speed select. The only difference found anywhere is bit
18 of `sgmiisys+0x00` (`0x00040140` on lane 0 vs `0x00000140` on lane 1), and it
is not writable from `/dev/mem` (the write is ignored, so it reads as a status
bit).

That moves the remaining suspicion off the SoC side: either the RTL8211F's
MAC-side mode, or the board wiring of that lane, or something the vendor driver
does to the PHY that the register replay above did not cover.

## What was tried

1. **Replaying the vendor's RTL8211F init** (`rtl8211f_config_init` in the
   vendor 5.15 kernel, disassembled): page 0xa43 reg 0x19 &= ~3, BMCR reset,
   indirect writes 0xdcd0=0x1096 / 0xdcd2=0xb490, page 0xd04 reg 0x10=0xc20b /
   reg 0x11=0x6000, back to page 0. The writes landed (reg 0x1a changed from
   `0x38ec` to `0x3002`), the link came back, and traffic still did not flow.
2. **Clearing the PCS power/shutdown bit** at `sgmiisys0+0x00` - the write is
   ignored by hardware.
3. Checking the mainline PCS power-state register (0xe8): 0 on both lanes, so
   neither lane is powered down.

## Hypotheses left, in the order to test them

1. **In-band SGMII negotiation.** The MTK PCS is configured by phylink
   depending on the negotiated mode; lane 0 may need
   `managed = "in-band-status"` (or the opposite) in the DTS while the 2.5G
   PHY happens to work with the default. One DTS line, one kernel build.
2. **PHY mode strap.** The RTL8211F's MAC-side interface is set by strap; if
   this board straps it to RGMII the SoC's SGMII lane can never pass data. The
   vendor's `phy-gpios` (reset/interrupt/power) are absent from our DTS and
   their driver may assert a different strap at power-on.
3. **Ask the vendor kernel.** Boot slot B once, with the operator present, and
   check whether the bottom port passes traffic under the vendor stack. If it
   does not, the port is not usable on this board and the port-role decision
   has to change; if it does, the difference is in our driver and the vendor
   `mtk_sgmii_setup_mode_*` / `Rtl8211_set_sgmii_tx_650mv` code is the
   reference to port.

## Tools built for this (device-side, in `_local/work/modem/`)

| tool | what it does |
|---|---|
| `miipeek` | reads MDIO registers of both PHYs through `SIOCGMIIREG` |
| `miipeek2` | same, with page selection (0xa43) and writes |
| `socdump`/`socdump2`/`socdump3` | `/dev/mem` dumps of ethsys and the SGMII blocks |
| `rtl8211fix` | replays the vendor RTL8211F init sequence |
| `_local/tmp/push.py` | pushes a binary over the serial console (base64, md5-checked) |

All are static no-libc aarch64 binaries of ~6 KB so they fit through the
921600 UART in about two minutes; busybox on the device also has `rx`
(XMODEM) if a larger payload ever has to go that way.

## Current state

The device runs alpha.10 with the LAN address on both `eth0` and `eth1`; with
the cable in the top 2.5G port SSH works, with it in the bottom 1G port the
link is up but no frame passes.
