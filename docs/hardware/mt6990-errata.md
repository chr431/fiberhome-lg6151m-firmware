# MT6990 / LG6151M Hardware and Driver Facts

> Established, empirically verified silicon, board, and driver invariants for
> the MediaTek MT6990 SoC on the FiberHome LG6151M CPE.

---

## 1. Frame Engine (`PPE0` / `PPE1`), QDMA, and Hardware Offload

### 1.1 Low-DRAM corruption invariant (`PPE0` / `PPE1`)
- MT6990 boots with Frame Engine (`0x15100000`) leaving `PPE0` (`0x15102200`)
  and `PPE1` (`0x15102600`) enabled with `MTK_PPE_TB_BASE = 0x0` (aliasing
  DRAM PA `0x80000000..0x80017fff`, 1024 × 96 B FOE entries). Because `MEDMCU`
  MDMA TX descriptors set `FPORT = 4` (`PSE_PPE1_PORT`), an active PPE with
  `TB_BASE = 0` corrupts live low DRAM.
- **Required invariant**: Park `PPE0` and `PPE1` on a coherent dummy FOE table
  when inactive. **Never clear `PPE1` `GLO_CFG_EN` completely**: keep `PPE1`
  enabled in Modem-to-AP bypass mode (`MTK_PPE_MD_TOAP_BYP_CRSN0..2 = 0x0e`)
  with `TB_CFG = 0` whenever `PPE1` offload is stopped or `eth0`/`eth1` are
  down; fully disabling `PPE1` breaks `wwan0` cellular RX (`TX > 0, RX = 0`).

### 1.2 Wired (`PPE0`) and Cellular (`PPE1` / MDMA) offload
- **Architecture**: MT6990 combines `NETSYS_V1` DMA descriptor layout
  (`soc->version = 1`) with `PPE`/`FOE` v2 field encoding (`offload_version =
  2`, `hash_offset = 4`, `MTK_PPE_DEFAULT_CPU_PORT1 = 0x0e7bb777`).
  `eth0`/`eth1` bind to `PPE0` (`0x2200`); `MEDMCU` downlink (`FPORT = 4`)
  binds to `PPE1` (`0x2600`). Uplink flows to `wwan0` bind in `PPE0` with
  `PSE_TDMA_PORT = 10`, `MTK_FOE_IB2_WDMA_WINFO_V2`, and `l2->minfo = 0x8000 |
  (ntype << 12) | (chid << 4)`.
- **64-bit MIB accounting**: `PPE0`/`PPE1` expose 64-bit per-flow counters
  (`bytes = (R1 << 32) | R0`, `packets = (R3 << 32) | R2`) at `0x233c..0x234c`
  (`netsys_v3` MIB cache layout). `MTK_PPE_MIB_CFG` must be cleared on stop.
- **MDMA `HNAT_INFO_HOST` ring**: `dpmaif` invokes `ccmni_mdma_ppe_rx()`
  directly, which must unconditionally call `ccmni_recycle_med_hnat_info()`
  (even on drops or when `mt6990_ppe_mdma=0`) before `mtk_ppe_check_skb()`,
  otherwise the ~5.7k-entry `HNAT_INFO_HOST` ring stalls downlink RX.
  `mtk_ppe_skb_dscp()` and `__mtk_ppe_check_skb()` must guard unset
  `mac_header` / `NULL skb->dev` for raw-IP `dpmaif` skbs.
- **SQM interaction**: Hardware PPE offload bypasses `tc`/CAKE software
  shaping. Disable `firewall.@defaults[0].flow_offloading_hw` when running
  software SQM/CAKE.
- **Kill-switches**: `mtk_eth.mt6990_ppe=0` routes GDMA directly to PDMA;
  `mtk_eth.mt6990_ppe_mdma=0` keeps `PPE1` in bypass-only mode.
- **Implementation**:
  `openwrt/target/mt6990/patches-6.18/9866-net-ethernet-mediatek-mt6990-ppe0-wired-offload.patch`,
  `openwrt/target/mt6990/patches-6.18/9867-net-ethernet-mediatek-mt6990-ppe0-mib-accounting.patch`,
  `openwrt/target/mt6990/patches-6.18/9868-net-mediatek-mt6990-ppe1-mdma-wwan-offload.patch`.

### 1.3 QDMA TX completion, IRQ masking, 802.1Q VLAN TX, HWRSS, and HQoS
- **Out-of-order TX completion**: Under multi-queue wired forwarding (`eth0`
  `q0` + `eth1` `q1`), MT6990 QDMA permutes `txd2`. `mtk_poll_tx_qdma()` must
  poll against `drx_ptr` with `dma_rmb()`, never `dtx_ptr`, leaving the final
  `drx` anchor's `OWNER_CPU` untouched during timeout reclaim.
- **Level-triggered GIC TX IRQ**: The FE TX interrupt stays asserted until
  `tx_napi` clears `MTK_TX_DONE_INT | MTK_TX_DONE_INT0`. Mask the GIC line
  while `tx_napi` is scheduled and track `MTK_TX_IRQ_DISABLED` across
  `mtk_stop()`/`mtk_open()` to keep IRQ enable depth balanced.
- **802.1Q VLAN TX offload**: `mtk_tx_set_dma_desc_mt6990()` must write
  `desc->txd6 = TX_DMA_INS_VLAN_V2 | info->vlan_tci` when `info->first &&
  info->vlan` (32-byte `NETSYS_V2` TXDMAD layout) so `NETIF_F_HW_VLAN_CTAG_TX`
  inserts tags on slow-path frames.
- **HWRSS Ring 2/3 shared status**: Silicon intentionally shares W1C status
  register `0x42a0` between ring 2 (`0x04040000`) and ring 3 (`0x08080000`)
  with separate mask registers `0x42a4` and `0x42ac`.
- **QDMA Hardware HQoS**: Across the 16 QDMA TX queues (`qtx_cfg=0x4400`,
  `qtx_sch=0x4404`, `page=0x45f0`, `tx_sch_rate=0x4798`), `eth0` uses default
  `q0` + HTB leaf pool `q2..q7` (6 classes) and `eth1` uses default `q1` +
  HTB leaf pool `q8..q15` (8 classes). Supports `TC_SETUP_QDISC_TBF`,
  `TC_SETUP_QDISC_HTB`, and `FLOW_ACTION_PRIORITY` (`nft meta priority set` →
  `mtk_foe_entry_set_queue()`). Switch off `qdisc mq` (e.g. via `pfifo_fast`)
  before attaching `htb offload` to avoid a benign `sch_htb.c` `TCQ_F_BUILTIN`
  warning. Read-only dump: `/sys/kernel/debug/ppe0/hqos`.
- **RX NAPI GRO coalescing & TX completion (`9879`)**: MT6990 enables
  `gro_flush_timeout = 20000 ns` and `napi_defer_hard_irqs = 2` on the shared
  `dummy_dev` for RX coalescing (`eth_rx_irq` `-95%` on 1G UL, `-65%` on DL),
  while `mtk_napi_tx()` completes with `napi_complete(napi)` (never deferring
  TX completion via the shared `dummy_dev` hrtimer) so hardware `tx_dim`
  governs QDMA TX IRQs directly.
- **Implementation**:
  `openwrt/target/mt6990/patches-6.18/9842-net-ethernet-mediatek-add-mt6990-support.patch`,
  `openwrt/target/mt6990/patches-6.18/9865-net-ethernet-mediatek-mt6990-tx-reclaim-and-ppe-fixes.patch`,
  `openwrt/target/mt6990/patches-6.18/9872-net-ethernet-mediatek-mt6990-qdma-hqos.patch`,
  `openwrt/target/mt6990/patches-6.18/9874-phy-net-mt6990-sgmii-and-eth-hardening.patch`,
  `openwrt/target/mt6990/patches-6.18/9875-net-ethernet-mediatek-mt6990-hwrss.patch`,
  `openwrt/target/mt6990/patches-6.18/9876-net-ethernet-mediatek-mt6990-hwrss-per-ring-dim-and-page-pool.patch`,
  `openwrt/target/mt6990/patches-6.18/9879-net-ethernet-mediatek-mt6990-rx-napi-gro-coalesce.patch`.

### 1.4 WED1 + MT7992E Wi-Fi 7 offload and zero-blob AP-driven RROQM
- **WED silicon version & mapping**: MT6990 WED is v2.3 (`REV_ID=0x20030000`)
  with `WDMA0/1/2` at `0x4800/0x4c00/0x5000`. PCIe bus snooping uses
  `vlpcfg+0x118 BIT(11)` (slot 0) and `pericfg_ao+0xb04/0xb08 BIT(3)`
  (slots 1/2), with PCIe bases `0x11280000/0x11288000/0x11290000`, PSE IQ/OQ
  reserve thresholds `0x36`/`0x1b`, zeroed `WDMA_RING_RX` descriptors
  (`DDONE=0`), `PREF_RX/TX_CFG` enabled before `WDMA_GLO_CFG` without
  `RX_INFO2_PRERES`, `WPDMA_GLO_CFG = 0x04340055`, and `RTQM TXDMAD_FPORT`
  mapping `WED0→3`, `WED1→4`, `WED2→3`.
- **`mt7996e` TX free-done routing**: Uses `MCU_WA_PARAM_HW_PATH_HIF_VER =
  HIF_TXD_V1 (0x01)` with `DW0=0, DW1=BIT(31), DW6=0` (`src=0` routes
  `TX_FREE_DONE` ver=5 to WA Ring 2 `0xd4520` monitored by `WED1`; `src=1`
  misroutes to Ring 3 `0xd4530` and exhausts `TX_BM`).
- **AP-driven RROQM protocol (`mt6990_wed_rx=3`, zero proprietary WO blobs)**:
  - `MIOD` ring (`WED1` DLM `0x152e8000`, 16 × 128 B): `+0x00..+0x0f` holds
    `RXDMAD` with `MOD` **in-place** at `MIOD[idx] + 0x04` (not `+0x70`),
    `+0x10..+0x6f` holds 96 B of Connac3 RXD (`MID`), and `+0x70..+0x7f` is
    uncopied DLM SRAM (for MT7992's 98 B `hdr_gap`, read ethertype from DRAM
    via `phys_to_virt` + `dma_sync_single_for_cpu`).
  - `MOD` in `MIOD[idx] + 0x04`: `DW1[5:0] = hdr_gap >> 1` (strips 98 B
    RXD+pad before `WDMA_TX → PPE1`), `DW1[8:7]` = path (`0=PPE`, `2=Host`),
    clearing `DW1[10]` releases `MOD` coherency, `DW1[14]` = drop.
  - `FDBK` ring (`0x152e8800`, 1024 × 4 B): `[1:0]` cmd (`0=IND`, `1=ENQ`,
    `2=ANC`, `3=ANC2H`), `[2]` `VLD`, `[15:8]` `MOD_IDX` (`0..15` or `0xff`),
    `[31:16]` `MPDU_IDX` (`0..8191`). Check `FDBK` free space before clearing
    `DW1[10]` and pipeline `FDBK_CTRL2` doorbells during BA flushes to avoid
    deadlocking against the 1023-slot ring.
  - `MTK_WED_EXT_INT_STATUS 0x020 BIT(27)` (`WPDMA_MID_RDY`) drives tasklet
    draining (masked while the tasklet polls under `hw->ext_int_lock`, then
    W1C-acked, unmasked, and rechecked against `MIOD_CTRL3` to avoid
    per-packet IRQ storms); an active-BA list arms the 10 ms timeout timer
    strictly on demand, and the Connac3 RXD3 checksum fast path skips DRAM
    ethertype peeks on PPE-eligible IPv4/IPv6 TCP/UDP frames.
    `MTK_WED_RESET_RX_RRO_QM` (`0x008 BIT(20)`) resets the RROQM FSM
    and MIBs. Read-only counters: `/sys/kernel/debug/wed<N>/ap_rro`.
- **Two-switch runtime controls**:
  - Wired + 5G PPE: `firewall.@defaults[0].flow_offloading_hw` (default `'1'`,
    applied live on firewall reload).
  - Wi-Fi 7 `WED1`: `lg6151m.offload.wed_mode` (`off` | `tx` | `full`, default
    `'tx'`), applied pre-`kmodloader` via `83_lg6151m_offload` +
    `lg6151m-offload-apply` (`off`: `wed_enable=0`, `tx`: `wed_enable=1` +
    `mt6990_wed_rx=0`, `full`: `wed_enable=1` + `mt6990_wed_rx=3`). Requires
    reboot.
- **Implementation**:
  `openwrt/target/mt6990/patches-6.18/9869-net-ethernet-mediatek-mt6990-wed-support.patch`,
  `openwrt/target/mt6990/patches-6.18/9870-net-ethernet-mediatek-mt6990-wed-ap-rro.patch`,
  `openwrt/target/mt6990/patches-6.18/9873-net-ethernet-mediatek-mt6990-wed-ap-rro-hardening.patch`,
  `openwrt/target/mt6990/patches-6.18/9877-net-ethernet-mediatek-mt6990-wed-ap-rro-perf.patch`,
  `openwrt/target/mt6990/patches-6.18/9878-net-ethernet-mediatek-mt6990-wed-ap-rro-irq-and-timer.patch`,
  `openwrt/target/mt76/patches/997-mt7996-mt6990-wed-v2-compat.patch`.

### 1.5 Ethernet PHYs (`eth0` / `eth1`) and SGMII PCS
- `eth0` (1G `LAN2`, `RTL8211F` at MDIO `5`, reset `pio 51`) requires SGMII
  in-band autonegotiation; forced SGMII brings link up with zero frame
  forwarding. `eth1` (2.5G `LAN1/WAN`, `RTL8221B` at MDIO `1`, reset `pio 53`)
  runs forced 2500Base-X / SGMII.
- Both interfaces expose HW checksum, SG, TSO/TSO6, GSO, GRO,
  `tx-vlan-offload`, and `hw-tc-offload` (`LRO` off).
- `phy-mtk-mt6990-sgmii.c` delegates power management exclusively to `scpsys`
  via `pm_runtime`; MT6990 `sgmii_top_0/1` have no `SRAM_PDN` bit.
  `devm_phy_create()` must run before `pm_runtime_enable()` so the child
  `phy->dev` does not pin `sgmii_top_0/1` active during `phy_reset()`.

---

## 2. `mt7996e` Wi-Fi 7 (MT7992E) Single-Wiphy Multi-Radio Constraints

- **Factory EEPROM**: MT7992E on LG6151M (`0001:01:00.0`, PCIe slot 1) has no
  OTP/eFuse calibration table; `mt7996e` uses the board default calibration
  binary (`openwrt/target/mt76/patches/999-mt7996-skip-cal-free-efuse-for-default-bin.patch`,
  logging a benign `eeprom load fail, use default bin`).
- **Single-wiphy cross-band STA roaming vs. MLO AP**:
  - MT7992E exposes both 2.4 GHz (`radio0`) and 5 GHz (`radio1`) under a
    single `cfg80211` wiphy (`phy#0`), so 2.4 GHz BSSes from `radio0` populate
    the shared `phy#0` scan cache.
  - In `wpa_supplicant`, top-level `freq_list=` (`wpa_s->conf->freq_list`) is
    only an active-scan hint (`scan.c`), whereas `wpa_scan_res_match()`
    (`events.c`) enforces `freq_allowed(ssid->freq_list, bss->freq)` only on
    the per-network `freq_list=` inside `network={ ... }`.
  - Without per-network `freq_list=`, a 5 GHz relay STA (`phy0.1-sta0`) can
    match a cached 2.4 GHz BSS of the same SSID after a transient beacon loss;
    `hostapd` (`channel_follow=1`) then attempts to move `radio1`'s 5 GHz
    `ap-mld0` link to 2.4 GHz, fails VHT capability validation
    (`VHT_CAP_MAX_MPDU_LENGTH_MASK`), and leaves `ap-mld0` permanently
    degraded to 2.4 GHz only.
  - **Required invariants**:
    1. `openwrt/target/wifi-scripts/supplicant-network-freq-list.patch`
       (registered in `openwrt/target/overlay.tsv`) emits `freq_list` inside
       `network={ ... }` for non-MLO STAs (`config.mode == 'sta' &&
       !config.mlo && config.freq_list`).
    2. `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-wifi-relay`
       enforces band matching in `probe_sta_assoc()` (`radio0`: `2400–2500 MHz`
       / Ch `1–14`, `radio1`: `>= 4900 MHz` / Ch `> 14`) and monitors MLO AP
       active link count, reloading the radio (25 s dwell, 90 s cooldown) if
       an MLO AP stays degraded at `< 2` links while its co-located STA is
       connected.

---

## 3. Clocks (`clk-mt6990`), `scpsys` Power Domains, and `fw_devlink`

- **Unguarded peripheral sub-block clock reads hang the bus**: Reading
  clock-gated/unpowered sub-block registers (`msdc0` at `0x11230068`/`0x112300b4`,
  `msdc1`, `ssusb`, `ssusb_phy`) stalls the MT6990 interconnect until the
  31 s hardware watchdog resets the SoC.
  - `openwrt/target/mt6990/files-6.18/drivers/clk/mediatek/clk-mt6990-peri.c`
    caches `mediatek,mt6990-scpsys` and `mediatek,mt6990-pericfg_ao` regmaps
    at probe and gates `.is_enabled`/`.enable`/`.disable` on SPM power status
    (`0x0F38 & 0x0F3C`) and active-low `PERICFG_AO` clock bits (`0x3C`/`0x40`).
  - `openwrt/target/mt6990/patches-6.18/9807-clk-mediatek-gate-guard-regmap-read-errors.patch`
    propagates `regmap_read()` failures so invalid register reads return
    disabled (`0`) instead of uninitialized stack data.
- **`imp_iic_top_wrap` dual MMIO windows**: I2C wrap clock gates span two
  separate 4 KiB windows (`0x11d44000` and `0x11ed2000`, gate offset `0xE00`,
  `CLK_OPS_PARENT_ENABLE`), mapped via `syscon@11d44000`.
- **Orphan clocks**: Only the 3 ATF/preloader-owned DRAM clocks
  (`emipll_ck → emi_n_sel → emi_n_ck`) have no Linux root parent.
- **No `clk_ignore_unused` or `fw_devlink=off`**: Both bootargs workarounds
  are absent. Hardware-active clocks without Linux consumers carry
  `CLK_IS_CRITICAL` (`dvfsrc_sel`, `emi_546_sel`, `emi_624_sel`,
  `perao_i2c_slave`, `perao_usb_*`, `perao_med_*`, `perao_mdap_*`,
  `perao_p2p_*`, `usb_sif_usb_*`, `ifrao_sramrom`, `ifrao_ccif3`), and
  unpopulated/unbound `scpsys` consumer DT nodes remain `status = "disabled"`
  so `12001000.power-controller/state_synced` converges to `1`.
- **22 `scpsys` domains (`9808`)**:
  - All 22 domains (`0..21`) use exact SPM power/SRAM/ISO registers and
    multi-step `infracfg` bus-protection tables with zero `GENPD_FLAG_ALWAYS_ON`
    domains.
  - Five subdomain edges: `ssusb_phy → ssusb_top`, `xfi_phy_0 → xfi_top_0`,
    `xfi_phy_1 → xfi_top_1`, `xfi_phy_0 → sgmii_top_0`,
    `xfi_phy_1 → sgmii_top_1`.
  - Five domains (`conn_on`, `disp`, `eth`, `medsys`, `hsm_top`) carry
    `MTK_SCPD_KEEP_DEFAULT_OFF`.
  - `xfi_top_0/1`, `xfi_phy_0/1`, and `sgmii_top_0/1` have no `SRAM_PDN` bit.
  - `MSDC` (`domain 6`) supports full runtime PM (`msdc_runtime_suspend()`
    suspends CQHCI and clears `MSDC_INT` before gating clocks;
    `msdc_runtime_resume()` resumes CQHCI after restoring registers).
  - `ethernet@15100000` attaches `<&scpsys MT6990_POWER_DOMAIN_NET>`.
- **SPMI PMIF clocks (`9815`)**: `mt6990_pmif_arb` requires both
  `vlp_pmif_clk_mux` and `vlp_spmimst_m_clk_mux` via `devm_clk_bulk_get()`.

---

## 4. CPUFreq, LVTS Thermal, Crypto ISA, and Kernel Memory Notes

- **Hardware CPUFreq (`mtk-cpufreq-hw`), PSCI CPUIdle, and tick rate**:
  - `CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y` with default governor `schedutil`
    (16 hardware OPPs from `430 MHz` to `2.20 GHz`; MCUPM manages core voltage
    internally, so `cpu cpu0: supply cpu not found, using dummy regulator` is
    benign).
  - `CONFIG_ARM_PSCI_CPUIDLE=y` (`# CONFIG_ARM_PSCI_CPUIDLE_DOMAIN is not set`,
    matching the non-hierarchical `cpu-idle-states` DT layout) with governor
    `teo` (`CONFIG_CPU_IDLE_GOV_TEO=y`) activates `WFI`, `cpuoff_l`,
    `clusteroff_l`, and `mcusysoff` backed by broadcast clockevent `mtk-clkevt`
    (`local-timer-stop`), reducing steady-state idle SoC temperature by ~4.5 °C
    at zero wired throughput cost.
  - `CONFIG_HZ=250` (`CONFIG_NO_HZ_IDLE=y`) provides 4 ms tick granularity
    (lowering `net.core.netdev_budget_usecs` default to `8000 us` and tightening
    `teo` wake latency) without waking idle cores.
- **LVTS Thermal (`soc_temp_lvts.c`)**: MT6990 uses a dual-domain single-node
  4-clock no-reset LVTS binding with `CALI_HT` dual calibration, MT6980 RCK
  sequencing, and 13 zones including sensor-0 `soc_max` aggregate.
  `mtk-devinfo.c` initializes at `subsys_initcall` so calibration eFuse cells
  are available before `mtk-xsphy` and LVTS probe.
- **ARMv8.2-A CPU & Crypto**: Cortex-A55 on MT6990 supports ARMv8.2-A Crypto
  Extensions (`aes-ce`, fused PMULL `gcm-aes-ce` / `rfc4106-gcm-aes-ce`,
  `sha256`/`sha512`) and does **not** implement ARMv8.5 `MTE` (`ARM64_MTE`
  must stay off) or `SHA3` HW ISA (`CRYPTO_SHA3_ARM64` off).
- **Linux 6.18.44 SLUB / `page_alloc` notes**:
  - `page_frag_free()` calls `free_frozen_pages()` directly, bypassing
    `__folio_put()`.
  - `struct slab` stores `slab_cache` at `lru.next`, and
    `__free_pages_prepare()` clears `page->page_type = UINT_MAX` before
    `free_page_is_bad()`.
- **Watchdog / `ramoops`**: `CONFIG_MT6990_GLOBAL_HANGDET=y` provides a
  bounded 23 s RT-heartbeat panic trigger inside the 31 s `mtk-wdt` hardware
  window so crash logs flush to `ramoops@9dc40000`.

---

## 5. PMIC (`MT6361`) and Companion RTC (`MT6685`)

- **MT6361 MFD & regulators (`0-04`, `9824` / `9822`)**:
  - `mt6361-core.c` binds `mediatek,mt6361` with zero SPMI register writes and
    populates DT children as platform devices.
  - `mt6361-regulator.c` exposes `LDO27` (`vusb`, `0x0864` bit 0, fixed
    `3.3 V`, skipping redundant writes when already enabled) to supply
    `vusb33` to `mtu3` / `mtk-xsphy`.
  - `mt6361-pwrkey.c` binds `mediatek,mt6361-keys` and polls `0x0c0` bit 4
    every 20 ms strictly **read-only** (never write PMIC mode/timing
    registers, which control the ~8.2 s hardware power cut). `lg6151m-keyd`
    triggers clean `poweroff` at 4 s hold.
  - Modem-owned PMIC rails (`BUCK6`, `BUCK8`, `LDO19` — `cpu`, `vsram_modem`,
    `vrfdig`) are firmware-managed and intentionally unclaimed by Linux
    (`9890`); see [mt6361-regulator.md](../reference/mt6361-regulator.md).
- **MT6685 RTC (`USID 9`) has no battery retention**:
  - RTC block base `0x580` (64 B window): binary seconds at `+0x12`, minutes
    at `+0x14`, and calendar reset fields at `+0x16`/`+0x18`/`+0x1c`.
  - The counter resets to zero on every power cut (`uptime + ~3 s`) and cannot
    supply wall-clock time at boot; `lg6151m-time` + `sysntpd` own wall-clock
    synchronization.

---

## 6. `mtu3` USB 2.0-Only Device Port (`11201000.usb`)

- **Physical connector**: LG6151M fits a **16-pin USB 2.0-only** Type-C
  receptacle (8 contacts per side; SuperSpeed `TX±`/`RX±` positions 2, 3, 10,
  11 are physically unpopulated). Maximum link rate is USB 2.0 High-Speed
  (480 Mbps; `UsbNcm` gadget).
- **`SSUSB_IP_DEV_PDN` / `force-vbus` ordering (`9885`)**: `ssusb_gadget_init()`
  calls `mtu3_stop()` (`SSUSB_IP_DEV_PDN=1`) at probe. Writing `U3D_MISC_CTRL`
  before `mtu3_start()` runs `mtu3_dev_power_on()` / `mtu3_csr_init()` loses
  the `VBUS_FRC_EN | VBUS_ON` (`0x3`) bits. Run sleepable `phy_set_mode()` in
  `mtu3_gadget_start()` before taking `mtu->lock`, cache `mediatek,force-vbus`
  in `get_ssusb_rscs()`, and re-apply `ssusb_device_mode_regs_program()`
  (`FORCE_IDDIG` + `VBUS_FRC_EN | VBUS_ON`) inside `mtu3_start()` immediately
  after `mtu3_csr_init()`.
- **Inverted `IDDIG` polarity (`9882`)**: MT6990 `mtk-xsphy` inverts
  `P2D_RG_IDDIG` polarity (`1 = host, 0 = device`), gated on
  `xsphy->mt6990_power_seq`.

---

## 7. Modem (`CCCI` / `DPMAIF` / `MEDMCU`) ABI & Driver Invariants

- **Kernel `comm` gate**: `ccci_fsm_ioctl.c` refuses `CCCI_IOC_DO_START_MD`
  unless `current->comm` begins with `"ccci_mdinit"`. `lg6151m-mdboot` sets
  `comm` only around that ioctl.
- **Monitor FD ownership**: Closing `/dev/ccci_monitor` stops the modem; open
  with `O_CLOEXEC` and hold for the daemon lifetime.
- **Bounded responder writes**: Writes to full CCCI responder ports block for
  ~58 s; always use `port_write_bounded()` (200 ms budget).
- **Boot sequence**: `SET_MD_IMG_EXIST`, `RELOAD_MD_TYPE`, `GET_MD_TYPE`,
  `SET_BOOT_DATA`, and `ccb_register_users()` must run before `DO_START_MD`;
  `mdfs` must wait until `md1:2` before opening its port.
- **IPI wakeup & poller idle sleep (`9893`, `9897`)**: `dpmaif` uses
  `atomic_cmpxchg`/`atomic_xchg` barriers against lost wakeups; routine 10 s
  traffic dumps are gated behind `dpmaif_traffic_log` / `ccif_traffic_log`
  (default `false`) while `MT6990 MEDHW DL stall detected` error logging stays
  active. `ccci_poll1` (`fsm_poll_main()`) uses `schedule_timeout_idle()`
  instead of `msleep()` so idle load average is not inflated by `+1.0`.
- **Modem sleep stub (`9895`)**: `spm_is_md1_sleep()` is a no-op returning `0`;
  `ccci1/rpc` `Unknown op_id=0x00004016` returning `FS_NO_OP` is benign.

---

## 8. Board Physical I/O & Bootloader (`LK`) DTB Invariants

- **LK DTB path invariant**: Closed-source MediaTek LK (`lk_a`/`lk_b`) queries
  stock DT paths (`/soc/dfd_mcu`, `/soc/gps`, `/reserved-memory`) before
  jumping to Linux. Removing those top-level stock nodes causes silent
  pre-`ramoops` boot failures and A/B slot fallback; keep them in the board
  DTS (with unused `scpsys` consumers set to `status = "disabled"`).
- **Unpopulated/disabled board nodes**:
  - No LCD panel or `disp_pwm0`: `pwmleds` is `status = "disabled"`.
  - `wocpu0..2_emi` and `wocpu_data` (15.75 MiB `no-map` DRAM) are reclaimed
    because `WED1` uses zero-blob AP-RRO (`mt6990_wed_rx=3`), leaving on-chip
    `wo-dlm` SRAM and `ramoops@9dc40000` intact.
  - `kmod-gpio-button-hotplug` is excluded from the image so it does not
    collide with built-in `CONFIG_KEYBOARD_GPIO=y` (`gpio-keys`).
- **Physically verified case I/O** (authoritative table in
  [board-io-registry.md](../reference/board-io-registry.md)):
  - **Front panel LEDs** (`gpio-leds`, all active high): `green:wan` (`pio 16`),
    `green:5g`/`amber:5g`/`red:5g` (`pio 199/197/198`),
    `green:4g`/`amber:4g`/`red:4g` (`pio 194/195/196`), `green:wifi`
    (`pio 191`). Unused EVB channels (`pio 4/18/19`) and PMIC ISINK channels
    drive no case lamp; `LED-PWR` behaves as a hardware power-rail indicator.
  - **GPIO keys** (`gpio-keys`, active low): `WPS` back panel on `pio 1`
    (`KEY_WPS_BUTTON`), `RESET` bottom hole on `pio 110` (`KEY_RESTART`); EVB
    `pio 6` is unwired.
  - **Bottom edge (front to back)**: `SIM` → `USB-C` (16-pin USB 2.0-only) →
    `RESET`.
  - **DC input**: 5.5×2.1 mm barrel, 12 V 2.5 A.
- **Benign stock-DT kernel log lines**: `mt6361-regulator` `Failed to create
  device link (0x180)` with parent `0-04` (stock child `interrupts` property),
  `debugfs: '11d44000.syscon' already exists in 'regmap'`, four SPMI vendor
  subnodes without `reg` (`md1_sim{1,2}_hot_plug_eint`, `md1_pmic1_eint`,
  `md_attr`), and duplicate stock EVB `i2c-3` `0x28` (`ps5169@28` /
  `mhl_switch@28`, neither populated on LG6151M).
