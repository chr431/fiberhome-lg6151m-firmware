# MT6990 / LG6151M Hardware and Kernel Errata

> Durable, empirically verified hardware and driver quirks distilled from
> pre-cleanup investigations and incidents (full historical records remain at
> git tag `archive/pre-v6-cleanup-20261220`).

## 1. Frame Engine / PPE0 & PPE1 low-DRAM corruption (`0x80000000..0x80017fff`)

- **Symptom**: Random SLUB panics under active `wwan0` traffic with 32-bit LE
  words matching `bits [29:28] == 01` and `bits [15:12] == 5` (e.g.
  `SLUB_RED_INACTIVE` `0x5a5a5a5a`) mutated to `5a 0a 50 5a` (`W & ~0x000ff000`)
  at 4-entry `0x60`-byte clusters aligned to `0x180`.
- **Root cause**: MT6990 boots with Frame Engine (`0x15100000`, AP EMI domain
  `d2`) leaving `PPE0` (`0x15102200`) and `PPE1` (`0x15102600`) enabled with
  `MTK_PPE_TB_BASE = 0x0` (mapping to DRAM PA `0x80000000..0x80017fff`, 1024 ×
  96 B FOE entries). `MEDMCU` MDMA TX descriptors set `FPORT = 4`
  (`PSE_PPE1_PORT`), causing PPE aging/lookups to read-modify-write live DRAM.
- **Required fix**: Disable `PPE0` completely (`GLO_CFG = FLOW_CFG = TB_CFG = 0`)
  and redirect its `TB_BASE` to a zeroed 128 KiB coherent dummy FOE buffer.
  **Keep `PPE1` enabled in Modem-to-AP bypass mode only**
  (`MTK_PPE_MD_TOAP_BYP_CRSN0..2`, `0x0e`) with `TB_CFG = 0` and `TB_BASE`
  pointing to the dummy FOE buffer. Zeroing `PPE1` completely breaks `wwan0`
  cellular RX (`TX > 0, RX = 0`).
- **PPE0 wired-only HW offload (opt-in)**:
  - Enabled in `openwrt/target/mt6990/patches-6.18/9866-net-ethernet-mediatek-mt6990-ppe0-wired-offload.patch`
    by decoupling PPE/FOE v2 field encoding (`mtk_ppe_is_v2_or_greater()`) from
    DMA descriptor layout (`soc->version = 1`), setting `offload_version = 2`,
    `ppe_num = 1`, `hash_offset = 4`, and keeping `PPE1` `MD_TOAP_BYP` on the
    dummy FOE table.
  - A module/boot kill-switch (`mt6990_ppe=0`) routes GDMA directly to PDMA
    and skips `PPE0` initialization.
  - **64-bit MIB flow accounting (`9867`)**:
    `openwrt/target/mt6990/patches-6.18/9867-net-ethernet-mediatek-mt6990-ppe0-mib-accounting.patch`
    enables `.has_accounting = true` on MT6990 `PPE0`, reads 64-bit counters
    (`bytes = (R1 << 32) | R0`, `packets = (R3 << 32) | R2`, matching stock
    `ppe_mib_dump_ppe0` at `0x233c..0x234c` and `netsys_v3` layout), fixes the
    upstream `mtk_ppe_start()` bug that wrote `MTK_PPE_MIB_CFG_RD_CLR` under
    mask `MTK_PPE_MIB_CACHE_CTL_EN` (disabling MIB cache instead of enabling
    it), and clears `MTK_PPE_MIB_CFG` in `mtk_ppe_stop()`.
  - UCI keeps `flow_offloading_hw='0'` by default (opt-in) because HW PPE
    bypasses `tc`/CAKE SQM (empirically confirmed below), and PPPoE/VLAN/24h
    soak remain to be verified.
  - Verified on `6.0.0-alpha.5.dev.3` (`eth0 ↔ eth1` Gigabit NAT, pre-MIB):
    `933–949 Mbps` unidirectional / `1486 Mbps` bidirectional at `1.7–2.2%`
    CPU (`0.1%` softirq, `6.8–9.2` ETH IRQ/s, `BND=2/8`), with `wwan0`
    (`5/5`, 0% loss) and `ap-mld0` unaffected.
  - Verified on `6.0.0-alpha.6.dev.1` (`eth0 ↔ eth1` Gigabit, Slot B trial,
    with `9867`):
    - **IPv4 TCP + 64-bit MIB**: `l2w_p1/p4` `945.64/948.97 Mbps`,
      `w2l_p1/p4` `913.89/948.93 Mbps`, `bidir_p2` `1405.69 Mbps`, CPU
      `1.8–2.2%` (`sirq 0.1%`, `4.2–7.0` ETH IRQ/s), real per-flow `bytes`
      and `packets` in `/sys/kernel/debug/ppe0/bind` (e.g. `l2w_p1`
      `587,815 pkts / 887,809,742 B`; reverse ACKs `58,668 pkts / 3,520,080 B`,
      exact `60.0 B/pkt`).
    - **IPv4 UDP (`800M`, `1400 B`)**: `l2w` `798.23 Mbps` (0% loss, `0.045 ms`
      jitter, CPU `3.3%`, `sirq 0.1%`, `6.5` IRQ/s), PPE0 MIB `428,521 / 428,554`
      pkts (`99.992%` HW-counted, `617,927,282 B` = exact `1442.0 B/pkt`);
      `w2l` `240.40 Mbps` (sender-paced, 0% loss, `0.047 ms` jitter,
      `129,008 / 129,026` pkts = `99.986%` HW-counted, exact `1442.0 B/pkt`).
    - **IPv6 TCP `5T` routing**: `l2w_p1` `910.57 Mbps` (`CPU 1.8%`, `sirq 0.1%`,
      `10.2` IRQ/s, `576,476 pkts / 864,196,920 B`), `w2l_p1` `935.31 Mbps`
      (`CPU 1.7%`, `sirq 0.1%`, `8.0` IRQ/s, `595,034 pkts / 891,882,564 B`),
      reverse ACKs exact `74.0 B/pkt`.
    - **SQM/CAKE (`200 mbit` on `eth1`)**: SW offload (`1,0`) shaped to
      `182.24 Mbps` (`CPU 20.6%`, `sirq 7.2%`, `10,255` IRQ/s); HW PPE0 (`1,1`)
      bypassed CAKE at `947.39 Mbps` (`CPU 1.9%`, `sirq 0.1%`, `6.0` IRQ/s).
    - **Track D crypto & NIC audit**: `/proc/crypto` on Cortex-A55 (41 entries,
      identical on Slot A and B) selects `*-ce` (`prio=300`) for AES/CBC/CTR/
      CCM/GCM/XTS (`ghash-ce-glue.c` registers fused PMULL `gcm-aes-ce` /
      `rfc4106-gcm-aes-ce` on PMULL-capable CPUs) and `*-lib` (`prio=300`) for
      SHA256/SHA512; `sha3` HW ISA is absent on A55 so `CRYPTO_SHA3_ARM64`
      remains off. `eth0`/`eth1` already enable `rx/tx-csum`, `sg`, `tso`,
      `tso6`, `gso`, `gro`, `tx-vlan-offload`, and `hw-tc-offload` (`LRO` off).
    - **Post-stress**: `0` `TX reclaim`, `0` `NETDEV WATCHDOG`, `0` `BUG`/
      `WARNING`/`Oops`/`SLUB`, `wwan0` `5/5` 0% loss, `lg6151m-health` `10/10 ok`.
- **PPE1 / MDMA bidirectional `wwan0` cellular offload (`9868`, opt-in)**:
  - Maintained in `openwrt/target/mt6990/patches-6.18/9868-net-mediatek-mt6990-ppe1-mdma-wwan-offload.patch`
    (zero proprietary blobs; uses `DEV_PATH_MTK_MDMA` + `include/linux/mtk_ppe_mdma.h`
    instead of vendor `hw_nat.ko`).
  - **Topology**: `eth0`/`eth1` stay bound to `PPE0` (`0x2200`); `PPE1`
    (`0x2600`) is dedicated to `MEDMCU` downlink (`FPORT=4`,
    `PSE_PPE1_PORT`). Uplink flows (`eth0`/`eth1` → `wwan0`) bind in `PPE0`
    with `PSE_TDMA_PORT=10`, `MTK_FOE_IB2_WDMA_WINFO_V2`, and `l2->minfo =
    0x8000 | (ntype << 12) | (chid << 4)` (matching stock `hw_nat.ko`
    `set_modem_info()` + helper `a228`).
  - **Hardware invariants**:
    - `MTK_PPE_DEFAULT_CPU_PORT1` uses stock MT6990 value `0x0e7bb777`
      (`ppe_eng_start` `0x224c`/`0x264c`).
    - `mtk_hw_init()` always parks `PPE1` on `dummy_foe` in `MD_TOAP_BYP`
      mode before `mtk_open()` starts `eth->ppe[1]`, and `mtk_ppe_stop()`
      restores `MD_TOAP_BYP` instead of clearing `GLO_CFG_EN` so `wwan0` RX
      survives when `eth0`/`eth1` are down.
    - `ccmni_mdma_ppe_rx()` unconditionally calls
      `ccmni_recycle_med_hnat_info()` before invoking `mtk_ppe_check_skb()`
      so the `HNAT_INFO_HOST` ring never stalls after ~5.7k packets.
    - `mtk_ppe_skb_dscp()` and `__mtk_ppe_check_skb()` guard unset
      `mac_header` / `NULL skb->dev` for raw-IP `dpmaif` skbs.
    - Kill-switch: `mt6990_ppe_mdma=0` keeps `PPE1` in bypass-only mode.
  - **Direct `dpmaif` -> `ccmni_mdma_ppe_rx()` wiring (Batch 1 cleanup)**:
    Legacy vendor `CONFIG_HW_NAT`, patch `9840` (`net/core/skbuff.c`,
    `tcp_input.c`, `udp.c`, `nf_conntrack_*`, `xfrm_output.c`),
    `net/nat/foe_hook/*`, and `include/net/ra_nat.h` are removed. `dpmaif`
    calls exported `ccmni_mdma_ppe_rx()` directly (keeping unconditional
    `HNAT_INFO_HOST` recycling even when `drop != 0` or `mt6990_ppe_mdma=0`).
    Verified on `6.0.0-alpha.11.dev.7` (Slot B committed): a 10 MiB HTTP
    download over `wwan0` (`14,001` total RX pkts, `DELTA_PKTS=7,807` >
    5.7k `HNAT_INFO_HOST` ring depth) completed with `0/0` RX errors/drops,
    `0` `recycle MED_HNAT_INFO_HOST` / `MEDHW DL stall` / `BUG` / `Oops` /
    `WARNING` lines in `dmesg`, and `mt6990_ppe=Y`, `mt6990_ppe_mdma=Y`
    (`eth0`/`eth1` UP with `tx-vlan-offload: on`, `mt7996e` `wed_enable=Y`
    UP, `11201000.usb` `configured`/`usb0` UP, `clk_summary` 454 lines,
    `pm_genpd_summary` 11 on / 11 off-0, 13 thermal zones `hw.temp_ok=1`).
  - **Verified on `6.0.0-alpha.6.dev.2` (Slot B trial, Aliyun CDN `41.1 MB`
    over 5G `wwan0`, `eth0` ↔ `wwan0`)**:
    - Mode B (`SW offload`, `1,0`): `4.25 Mbps` (`6.39 MB`), CPU `2.6%`
      (`sirq 0.4%`), `ETH IRQ/s=186.4`, `DPMAIF IRQ/s=8.4`, `wwan0` SW
      `rx=5,396,380 B / 3,804 pkt`, `tx=126,338 B / 2,344 pkt`.
    - Mode C (`HW PPE0+PPE1/MDMA`, `1,1`, Run 1 & Run 2): `4.24 / 5.47 Mbps`
      (`6.36 / 8.20 MB`), CPU `1.9% / 2.0%` (`sirq 0.1%`), `ETH IRQ/s=6.1 / 5.8`,
      `DPMAIF IRQ/s=0.2 / 0.0`, `wwan0` SW `rx=228 B (3 pkt) / 40 B (1 pkt)`,
      `tx=152 B (2 pkt) / 0 B (0 pkt)`.
    - `PPE0` UL `BND`: `ib2=0x00f89400` (`dest_port=10`, `WDMA_WINFO_V2`,
      `MIB_CNT_V2`), `2,235 / 3,237 pkt` (`154,832 / 230,588 B`).
    - `PPE1` DL `BND`: `ib2=0x00f08300` (`dest_port=1`, `MIB_CNT_V2`),
      `3,422 / 4,632 pkt` (`4,905,012 / 6,636,999 B`); combined `8,054` DL
      packets (>5.7k ring depth) with `0` `recycle MED_HNAT_INFO_HOST fail`.
    - `eth0 ↔ eth1` regression (Mode C): `945.54 Mbps`, CPU `1.9%`
      (`sirq 0.1%`), `BND=2`; post-stress `0` `TX reclaim`/`WATCHDOG`/`BUG`/
      `SLUB`, `lg6151m-health` `10/10 ok`.
- **WED1 + MT7992 Wi-Fi 7 HW offload (`9869` + `997`, opt-in, zero-blob)**:
  - Maintained in `board/lg6151m/mt6990-fiberhome-lg6151m.dts`,
    `openwrt/target/mt6990/patches-6.18/9869-net-ethernet-mediatek-mt6990-wed-support.patch`,
    and `openwrt/target/mt76/patches/997-mt7996-mt6990-wed-v2-compat.patch`.
    Zero proprietary blobs (`mt6990_wo_*.bin`) are shipped in the repo;
    defaults remain opt-in (`mt7996e.wed_enable=0`,
    `mtk_eth.mt6990_wed_rx=0`).
  - **Hardware contracts**:
    - MT6990 WED is v2.3 (`REV_ID=0x20030000`, decoupled from
      `eth->soc->version=1`), with `WDMA0/1/2` at `0x4800/4c00/5000`;
      `IORESOURCE_MEM 0` is fetched before `mtk_wed_add_hw()` so
      `WED1+0xaa0` gets `0x15104c00`.
    - PCIe bus snooping: `vlpcfg+0x118 BIT(11)` (slot 0) and
      `pericfg_ao+0xb04/0xb08 BIT(3)` (slots 1/2), PCIe bases
      `0x11280000/0x11288000/0x11290000`, no `MSK_IRQ_FILTER`.
    - Stock `hw_nat.ko` PSE IQ/OQ reserve thresholds (`0x36`/`0x1b`), zeroed
      `WDMA_RING_RX` descriptors (`DDONE=0`), `PREF_RX/TX_CFG` enabled before
      `WDMA_GLO_CFG` without `RX_INFO2_PRERES` (`BIT(27)`), `WPDMA_GLO_CFG`
      `0x04340055`, and `RTQM TXDMAD_FPORT` mapping (`WED0→3`, `WED1→4`,
      `WED2→3`).
    - `mt7996` uses `MCU_WA_PARAM_HW_PATH_HIF_VER = HIF_TXD_V1 (0x01)` with
      `DW0=0, DW1=BIT(31), DW6=0` (`src=0` in DW6 bits `9:8` routes
      `TX_FREE_DONE` ver=5 to WA Ring 2 `0xd4520` monitored by `WED1`;
      setting `src=1` misroutes to Ring 3 `0xd4530` and exhausts `TX_BM` at
      6,150 packets).
    - `mt6990_wed_rx` selects `0` (TX-only default, recommended), `1`
      (optional user-supplied external `mt6990_wo_<idx>.bin`), or `2`
      (experimental zero-blob `RROQM_BYPASS`). `mtk_wed_mcu_load_firmware()`
      uses `request_firmware_direct()` so `CONFIG_FW_LOADER_USER_HELPER_FALLBACK=y`
      is bypassed and missing WO firmware returns `-ENOENT` directly, cleanly
      deinitializing WO and falling back to TX-only WED.
  - **Verified on `6.0.0-alpha.6.dev.9` (5 GHz `phy1.1-ap0`, 10 s, `-P 4`,
    `eth1` ↔ phone) vs baseline `dev.4`**:

    | Mode | DL rx/tx (Mbps) | DL retrans | DL ping avg | DL CPU / sirq | UL rx/tx (Mbps) | UL retrans | UL ping avg | UL CPU / sirq |
    |---|---:|---:|---:|---:|---:|---:|---:|---:|
    | **A: Baseline** (`wed_enable=0`, dev.4) | 650.50 / 656.12 | 0 | 20.459 ms | 40.9% / 8.0% | 700.44 / 721.10 | 12 | 21.228 ms | 42.3% / 9.4% |
    | **B: WED1 TX-only** (`rx=0`, zero-blob, recommended) | **669.56 / 675.52** | **0** | **7.619 ms** | **7.1% / 0.8%** | **588.80 / 608.93** | **1** | 10.403 ms | 25.0% / 1.4% |
    | **D: `RROQM_BYPASS`** (`rx=2`, zero-blob, experimental) | 662.76 / 667.44 | 0 | 8.002 ms | 6.9% / 0.8% | 216.31 / 227.40 | 2,603 | **5.441 ms** | 15.0% / 1.5% |
    | **C: External `WO1`** (`rx=1`, not in repo) | 566.57 / 572.30 | 0 | 6.750 ms | 7.2% / 0.8% | 99.46 / 110.82 | 3,019 | 4.546 ms | 10.2% / 1.1% |

    - Mode B counters: `648,585` `TX_BM` buffers recycled (`WED+0x1c0`),
      `PPE0` offloaded `471,336` DL pkts, zero errors; Mode D counters:
      `209,541` RTQM/WDMA pkts with `0` drops (`2.2×` stock `WO1` UL).
    - **Why `mt6990_wed_rx=0` is default**: `mt7996` only implements HW-RRO v3
      (`wed->version >= 3`), not WED v2 WO BA-session sync, so both `rx=1` and
      `rx=2` bypass mac80211 A-MPDU BA reordering on UL (2,603–3,019
      retransmits).
    - **Fallback verified on `6.0.0-alpha.6.dev.10` (Slot B trial, zero WO
      blobs)**: `mt6990_wed_rx=1` + `insmod mt7996e.ko wed_enable=1` logged
      `mt6990 wed1: optional WO firmware absent, using TX-only WED` and
      `rev_id=0x20030000 rx_offload=0 rro_bypass=0` in `25 ms` with zero
      `failed to attach` / `failed to disable wed-wo` on both attach and clean
      `rmmod`.
- **WED1 + MT7992 zero-blob RX/UL offload with AP-driven RROQM (`9870`, `mt6990_wed_rx=3`)**:
  - Maintained in `openwrt/target/mt6990/patches-6.18/9870-net-ethernet-mediatek-mt6990-wed-ap-rro.patch`
    (with `997` forwarding `STA_REC_BA`/basic/key updates and re-enabling
    `mt76_rx_aggr_reorder()` when `rx_rro_bypass` is set). Zero proprietary
    blobs required; default remains `mt6990_wed_rx=0` pending Task 4 default
    selection.
  - **Silicon-verified MT6990 RROQM protocol (`WED1` DLM `0x152e8000`)**:
    - `MIOD` ring (`0x152e8000`, 16 × 128 B entries): `+0x00..+0x0f` holds
      `RXDMAD` (`MOD` is **in-place** at `MIOD[idx] + 0x04`, **not** `+0x70`),
      `+0x10..+0x6f` holds 96 B of `MID` (Connac3 RXD), and `+0x70..+0x7f` is
      uncopied DLM SRAM (for 98 B MT7992 `hdr_gap`, ethertype must be read from
      DRAM via `phys_to_virt` + `dma_sync_single_for_cpu`, not DLM `+0x7e`).
    - `MOD` update in `MIOD[idx] + 0x04`: `DW1[5:0] = hdr_gap >> 1` (HW strips
      98 B RXD+pad before `WDMA_TX → PPE1`), `DW1[8:7]` = path (`0=PPE`,
      `2=Host`), `DW1[10]` cleared to `0` releases `MOD` coherency,
      `DW1[14]` = drop flag.
    - `FDBK` ring (`0x152e8800`, 1024 × 4 B entries): `[1:0]` = cmd (`0=IND`,
      `1=ENQ`, `2=ANC`, `3=ANC2H`), `[2]` = `VLD` (set by AP, cleared by HW
      when consumed), `[15:8]` = `MOD_IDX` (`0..15` for `IND`/`ENQ`, `0xff`
      for `ANC`/`ANC2H`), `[31:16]` = `MPDU_IDX` (`0..8191`).
    - `WPDMA_MID_RDY` (`MTK_WED_EXT_INT_STATUS 0x020 BIT(27)`) drives AP
      tasklet draining, and `mtk_wed_get_idev_ppe_idx()` routes WED-attached
      WLAN ingress flows to `eth->ppe[1]`.
    - `MTK_WED_RESET_RX_RRO_QM` (`0x008 BIT(20)`) resets the RROQM FSM and
      MIBs (`0xc08` only resets ring indices).
    - **Atomic FDBK/MOD invariant**: `ap_rro_emit_miod()` strictly checks
      `FDBK` ring free space before clearing `DW1[10]` (`AP_RRO_MOD_COH_BIT`)
      or advancing `rx_pkts`, and `ap_rro_kick_fdbk()` pipelines
      `FDBK_CTRL2` doorbells every `>= 64` pending entries during BA window
      flushes (preventing a 1024-frame flush from deadlocking against the
      1023-slot `FDBK` ring).
  - **Verified on `6.0.0-alpha.7.dev.7` (Slot B, 5 GHz `phy1.1-ap0`, `eth1` ↔
    phone, `CLEAN_NO_WO_BLOB`)**:
    - **Mode D (`rx=2`, `RROQM_BYPASS=1` + `mt76_rx_aggr_reorder`, `dev.3`)**:
      DL `827.44 / 831.89 Mbps` (`retrans=0`, `CPU=8.0%`, RTT `9.339 ms`);
      UL `800.43 / 817.67 Mbps` (`retrans=0`, `CPU=31.0%`, RTT `31.880 ms`,
      unstripped 96 B RXD → `PPE1 rsn=0x7`).
    - **Mode 3 (`rx=3`, AP-driven RROQM + BA reorder, `dev.7`)**:
      10 s `-P 4` DL **`819.18 / 830.00 Mbps`** (`retrans=0`, `CPU=6.2%`,
      `sirq=1.1%`, RTT `8.552 ms`); UL **`840.91 / 859.13 Mbps`** (`retrans=3`,
      **`CPU=17.1%`**, `sirq=11.5%`, RTT `10.801 ms` — `1.8×` lower CPU and
      `2.9×` lower RTT than Mode D; `8.6×` faster than `alpha.6` `WO1` UL).
      30 s `-P 8` UL stress test: **`852.11 / 839.34 Mbps`** (`retrans=3`,
      8/8 UL flows bound in `PPE1`, zero stalls across `ba_flush_win=2`).
    - Mode 3 HW counters (`dev.7`): `MID == MOD == rx_pkts == 0x2d15bd`
      (`2,954,685` pkts), `MOD_COHERENT_MIB = 0`, `coh_wait = 0`,
      `fdbk_full = 0`, `mpdu_empty = 0`, `drop_err = 0`,
      `WED_RTQM_Q2B_MIB = 0x2cfffa` (`2,949,114 / 2,952,898` = **99.87%**
      bypassed in HW), `free_mpdu = 8192/8192`, `enq = 81,715 == anc + anc2h`,
      and `WDMA_RING_TX(0)` confirmed `0x62` (98 B) stripped (`len=0x05ea` =
      1514 B Eth+IP).
    - Statistics exposed read-only at `/sys/kernel/debug/wed<N>/ap_rro`.
- **Cross-path and protocol offload matrix (`6.0.0-alpha.7.dev.7`/`dev.8`, `WED1`
  Mode 3, `CLEAN_NO_WO_BLOB`)**:
  - **5G `wwan0 ↔ Wi-Fi 7 (phy1.1-ap0)` (`PPE1/MDMA ↔ WED1`)**:
    - DL (`mirrors.tuna.tsinghua.edu.cn`, 4 streams): HW OFF `114.33 Mbps` /
      CPU `18.4%` (`sirq 8.7%`) → HW ON **`132.98 Mbps`** / CPU **`3.6%`**
      (`sirq 0.9%`, `5.1×` lower CPU, `9.7×` lower `sirq`), `PPE1=16`
      (`ib2=0x00fa9200` → `WED1`), `wwan0` netdev saw only `0.19 Mbps`
      (**99.8%** bypassed).
    - UL (`speed.cloudflare.com/__up`, 4 streams, 12 s): HW OFF `11.45 Mbps`
      (`17.2 MB`) → HW ON **`18.92 Mbps`** (`28.4 MB`), CPU `3.6%`, `PPE1=11`
      (`ib2=0x00f89400` → MDMA), `Q2B+=4,008`, `free_mpdu=8192`.
  - **2.4 GHz standalone (`phy1.0-ap0`, `EHT20`, 172 Mbps PHY)**: DL
    `107.35 / 108.63 Mbps` (`retrans=0`, CPU `5.1%`, RTT `13.295 ms`); UL
    `162.75 / 176.54 Mbps` (`retrans=4`, CPU `7.8%`, RTT `20.215 ms`); `PPE1`
    (`ib2=0x00f89200`), `Q2B=158,101 / 159,353` (**99.21%**),
    `free_mpdu=8192`, `coh_wait=0`.
  - **Wi-Fi 7 MLO (`ap-mld0`, 2.4G+5G `wpa3` `11be`)**: DL
    `702.47 / 704.42 Mbps` (`retrans=0`, CPU `7.0%`, RTT `13.783 ms`); UL
    `837.37 / 858.52 Mbps` (`retrans=9`, CPU `18.5%`, RTT `32.691 ms`); `PPE1`
    (`ib2=0x00fa9200`), `MID == MOD == rx_pkts = 913,501`,
    `enq == anc = 501,746`, `Q2B=909,164 / 911,816` (**99.71%**),
    `free_mpdu=8192`, `coh_wait=0`, zero `dmesg` errors.
  - **IPv6 (`eth1 ↔ phy1.1-ap0`, ULA `fd95:b3a8:f2f9:: ↔ fd00:50::10`)**: DL
    `816.28 / 823.08 Mbps` (CPU `5.2%`, `sirq 1.3%`); UL **`924.56 / 947.57 Mbps`**
    (`retrans=80`, CPU `18.8%`, `sirq 13.8%`, `Q2B+=643,159 / 643,340` =
    **99.97%**); `PPE0=8` + `PPE1=8` (`BND IPv6 5T`), `free_mpdu=8192`.
  - **802.1Q VLAN TX hardware offload (`SYM-01`, resolved in `9842`; `9871` removed)**:
    - **Previous bug**: `mtk_tx_set_dma_desc_mt6990()` hardcoded
      `desc->txd6 = 0` and ignored `info->vlan` / `info->vlan_tci`, while
      `mt6990_data` advertised `NETIF_F_HW_VLAN_CTAG_TX`, silently stripping
      802.1Q tags from slow-path TX frames. Patch `9871` previously worked
      around this by clearing `NETIF_F_HW_VLAN_CTAG_TX`.
    - **Fix (`9842`)**: Populate `desc->txd6 = TX_DMA_INS_VLAN_V2 | info->vlan_tci`
      when `info->first && info->vlan` (matching the MT6990 `NETSYS_V2` 32-byte
      TXDMAD layout) and delete `9871` so `mt6990_data.hw_features` keeps
      `NETIF_F_HW_VLAN_CTAG_TX` (`tx-vlan-offload: on`).
    - **Verified on `6.0.0-alpha.11.dev.3` (Slot B, wire capture via Windows
      `pktmon` on Realtek GbE NDIS `comp 272`, VLAN ID filter)**:
      `HW VLAN 100` (`offload=on, tx_vid=100, filter_vid=100`) matched `3/3`,
      negative control (`tx_vid=101, filter_vid=100`) matched `0/3`,
      `HW VLAN 101` (`tx_vid=101, filter_vid=101`) matched `3/3`, matching the
      `SW VLAN` baseline (`offload=off`: `100/100=3/3`, `101/100=0/3`).
      (`eth0`/`eth1` both report `tx-vlan-offload: on`; PPE hardware VLAN
      insertion continues unaffected, previously verified at `833–893 Mbps` on
      `eth1.100 ↔ phy1.1-ap0`.)
  - **PPPoE (code audit only; no `pppoe-server` in test rig)**:
    `pppoe_fill_forward_path()` (`drivers/net/ppp/pppoe.c:989`),
    `ppp_fill_forward_path()` (`drivers/net/ppp/ppp_generic.c:1600`),
    `FLOW_ACTION_PPPOE_PUSH` (`mtk_ppe_offload.c:526`),
    `mtk_foe_entry_set_pppoe()` (`mtk_ppe.c:431`), and `ETH_P_PPP_SES`
    parsing (`mtk_ppe.c:614`) are all wired; `pppoe.ko` and `pppd` are present
    on Slot B.
- **QDMA Hardware HQoS (`9872`, `TC_SETUP_QDISC_TBF` + `TC_SETUP_QDISC_HTB`)**:
  - Maintained in `openwrt/target/mt6990/patches-6.18/9872-net-ethernet-mediatek-mt6990-qdma-hqos.patch`.
  - Queue pools across the 16 MT6990 QDMA TX queues (`qtx_cfg=0x4400`,
    `qtx_sch=0x4404`, `page=0x45f0`, `tx_sch_rate=0x4798`):
    - `eth0`: default `q0`, HTB leaf pool `q2..q7` (6 classes).
    - `eth1`: default `q1`, HTB leaf pool `q8..q15` (8 classes).
  - Wires `TC_SETUP_QDISC_TBF` (root port ceiling on `q0`/`q1`, preserved
    across `mtk_set_queue_speed()`), `TC_SETUP_QDISC_HTB` (single-level leaf
    classes), and `FLOW_ACTION_PRIORITY` (`nft meta priority set` →
    `flow->priority` → `mtk_foe_entry_set_queue()`) for hardware-offloaded
    per-flow shaping. Read-only dump at `/sys/kernel/debug/ppe0/hqos`.
  - **Verified on `6.0.0-alpha.7.dev.9` (Slot B, `eth1` ↔ `phy1.1-ap0`,
    `PPE1` + `WED1 Mode 3`)**:
    - **Test 3A (`tc tbf 200mbit`, `q1=0x70001944`)**: baseline
      `934.85 / 953.15 Mbps` (`retrans=3`, `CPU=19.2%`, `QIDs=[1]`) →
      shaped **`187.72 / 199.08 Mbps`** (`retrans=4`, `CPU=12.7%`, `sirq=5.6%`,
      `QIDs=[1]`, `99.5%` hardware rate accuracy) → restored
      `918.65 / 936.47 Mbps` (`q1=0x78140000`).
    - **Test 3B (`tc htb offload`, concurrent 2-class per-flow HQoS)**:
      - `1:10` (`rate 50mbit ceil 100mbit`, `q8=0x7b234e43`,
        `ib2=0x00f08508`): **`93.97 / 99.29 Mbps`** (`retrans=0`, `QIDs=[8]`).
      - `1:20` (`rate 150mbit ceil 300mbit`, `q9=0x78f449e4`,
        `ib2=0x00f08509`): **`281.74 / 288.33 Mbps`** (`retrans=1`, `QIDs=[9]`).
    - Note: replacing OpenWrt's default `qdisc mq` (non-builtin `fq_codel`
      leaves) directly with `htb offload` triggers two harmless kernel
      `WARN_ON(!(old_q->flags & TCQ_F_BUILTIN))` messages at
      `net/sched/sch_htb.c:1944` (`pfifo_fast` prior to `htb offload` avoids
      it).
- **Productization defaults, two-switch controls, and 10-minute mixed soak
  (`6.0.0-alpha.7.dev.10`, `CLEAN_NO_WO_BLOB`)**:
  - **Two-switch model**:
    1. **Hardware Flow Offload (Wired + 5G PPE)**: reuses standard OpenWrt
       `firewall.@defaults[0].flow_offloading_hw` (**default `'1'`**, keeping
       `flow_offloading='1'`), applied immediately via firewall reload (disable
       when running software SQM/CAKE on `wwan0`).
    2. **Wi-Fi 7 Wireless Offload (`WED1`)**: `lg6151m.offload.wed_mode`
       (`off` | `tx` | `full`, **default `'tx'`**), persisted to
       `/etc/lg6151m/offload.conf` (in `keep.d`) and applied before
       `kmodloader` via preinit hook `83_lg6151m_offload` +
       `lg6151m-offload-apply` (`off` → `mt7996e` / `rx=0`; `tx` →
       `mt7996e wed_enable=1` / `rx=0`; `full` → `mt7996e wed_enable=1` /
       `rx=3`). Requires reboot; `mt6990_wed_rx=1` (external WO) remains hidden
       at kernel-parameter level only.
  - Managed via `luci.lg6151m` RPCD (`offload_status`, `offload_set`) and the
    LuCI **Hardware Offload** card in `system.js`.
  - **Cold-boot defaults (`dev.10`, Slot B, `tx` mode)**: `wed_enable=Y`,
    `mt6990_wed_rx=0`, `/etc/modules.d/mt7996e == mt7996e wed_enable=1`,
    `flags offload`, `lg6151m-health` `10/10 ok`, 10 s `-P 4` 5 GHz Wi-Fi 7
    (`phy0.1-ap0` ↔ `eth1`): DL **`684.58 / 689.66 Mbps`** (`retrans=0`), UL
    **`853.41 / 873.55 Mbps`** (`retrans=20`).
  - **Instant toggle & mode transitions**: `set 0 tx` → `hw_flow_active=false`
    immediately; `set 1 tx` → `hw_flow_active=true`; `set 1 full` →
    `reboot_required=true` → cold boot `wed_enable=Y`, `mt6990_wed_rx=3`,
    `free_mpdu=8192`; `set 1 off` → cold boot `wed_enable=N`,
    `mt6990_wed_rx=0`, `lg6151m-health` `10/10 ok`.
  - **600 s continuous mixed soak (`dev.10`, `hw_flow=1` + `wed_mode=full`,
    9 cycles)**:
    - 5 GHz Wi-Fi 7 DL: `615.90–748.12 Mbps` (`retrans=0` across all cycles);
      UL: `781.46–862.98 Mbps` (`retrans=22–101`).
    - 5G `wwan0` DL (4 streams, Tsinghua mirror): `61.99–109.64 Mbps`.
    - Mid-soak QDMA HQoS (`tc tbf 200mbit` on `eth1`): DL `715.99 / 719.61 Mbps`
      (`retrans=0`), UL shaped **`187.77 / 197.41 Mbps`** (`retrans=10`,
      `98.7%` accuracy).
    - **Exact HW MIBs after `16,550,812` packets (`0x00fc8b9c`)**:
      `WED_WPDMA_RX_D_MIB(1) == WED_WPDMA_RX_D_PROCESSED_MIB(1) ==
      WED_RROQM_MID_MIB == WED_RROQM_MOD_MIB == rx_pkts`,
      `WED_WPDMA_RX_D_COHERENT_MIB = 0`, `WED_RROQM_MOD_COHERENT_MIB = 0`,
      `ENQ == ANC == 3,392,761` (`0x0033c4f9`), `ANC2H = 0`,
      `WED_RTQM_Q2H_MIB(1) = 14,862` vs `R2Q = 16,549,520` (**99.91%** HW
      bypass), `ba_add = 4 == ba_del = 4`, `ba_flush_win = 11`,
      `free_mpdu = 8192/8192`, `coh_wait = 0`, `fdbk_full = 0`,
      `mpdu_empty = 0`, `drop_err = 0`.
    - Zero `SLUB`/`BUG`/`Oops`/`WARNING`/`WATCHDOG`/`TX reclaim` in `dmesg`,
      `lg6151m-health` `10/10 ok`, max SoC temp `52.0–55.1 °C`, `drop_caches`
      returned `MemFree` to `1,426,648 kB` (`Slab: 85,884 kB`, zero leak).

## 2. `mtk_soc_eth` QDMA TX IRQ and reclaim

- **Race**: Under concurrent multi-queue wired forwarding (`eth0` `q=0` + `eth1`
  `q=1`), MT6990 QDMA (`netsys_v1`) completes queues out of order and permutes
  `txd2`. Polling against `dtx_ptr` races with `mtk_tx_map()` and drops DQL
  completions, while walking `cpu → … → nf` in reclaim loops over stale `drx`
  links and clamps `free_count` to `0` (permanent TX deadlock).
- **Required invariants**:
  - Poll against `drx_ptr` with `dma_rmb()`, never `dtx_ptr`.
  - Check `ctx == dtx && crx == drx` inside `page_lock` (and `budget > 0`)
    before declaring a lost completion, and leave the final `drx` anchor's
    `OWNER_CPU` untouched during reclaim.
  - Count live buffers and free descriptors along the acyclic `[nf, cpu)` free
    chain, and trigger DMA restart only when `mtk_queue_stopped(eth) &&
    free_count <= thresh`.
- **Verified**: `6.0.0-alpha.5.dev.3` passed all 18 `eth0 ↔ eth1` Gigabit NAT
  cases (`A_no_offload`, `B_sw_offload`, `C_hw_offload_ppe0`) with zero
  `TX reclaim`, zero `NETDEV WATCHDOG`, and zero hangs.
- **Patches**: Maintained in `openwrt/target/mt6990/patches-6.18/9865-net-ethernet-mediatek-mt6990-tx-reclaim-and-ppe-fixes.patch`.
- **Drained-ring timeout reclaim (`9865`)**: Because the root cause
  (`dtx_ptr` vs `drx_ptr`) is fixed directly in `mtk_poll_tx_qdma()`, the
  proactive per-jiffy `mtk_tx_lost_completion()` detector, the
  `mt6990_tx_reclaim` / `tx_orphan_once` module parameters, and the unused
  `tx_unfetched_*` / `tx_lost_*` counters have been removed. The drained-ring
  reclaim fallback in `mtk_tx_timeout()` and diagnostic dumps remain active
  when a queue has already stalled for the watchdog timeout.
- **Level-triggered GIC TX IRQ masking (`9842` / `9865`)**: MT6990's FE TX IRQ
  stays asserted until `tx_napi` clears `MTK_TX_DONE_INT | MTK_TX_DONE_INT0`.
  `mtk_mt6990_tx_irq_disable()` masks the GIC line while `tx_napi` is scheduled
  and tracks `MTK_TX_IRQ_DISABLED` so `mtk_stop()`/`mtk_open()` keep IRQ depth
  balanced.
- **HWRSS shared Ring 2/3 status register (`9875`)**: MT6990 silicon
  intentionally shares W1C status register `0x42a0` between ring 2
  (`0x04040000`) and ring 3 (`0x08080000`) with distinct mask registers
  `0x42a4` and `0x42ac` (verified against stock `mtk_hwrss_rx_init` and live
  `/proc/interrupts`). `mtk_get_stats64()` reads hardware MAC counters
  (`gdm1_cnt`), while per-ring `rss->rx_packets`/`rx_bytes` drive Net DIM.

## 3. MT6685 RTC has no battery retention

- **Hardware**: The board carries an MT6685 SPMI companion chip (USID 9, RTC
  block base `0x580`, binary seconds/minutes at `+0x12`/`+0x14`, reset calendar
  fields at `+0x16`/`+0x18`/`+0x1c`).
- **Behaviour**: The counter starts at zero at power-on (`uptime + ~3 s`) and
  loses state across power cuts. It cannot supply wall-clock time at boot.
  `lg6151m-time` + `sysntpd` client mode own boot time sync; never trust the
  pre-NTP clock.

## 4. MT6361 PMIC rails and keys

- Power key and reset key sit behind MT6361/evdev; see
  [mt6361-regulator.md](../reference/mt6361-regulator.md) for the recovered
  regulator map. `lg6151m-keyd` handles hold thresholds and per-slot reset.

## 5. CCCI / `mdinit` / `rpcd` / `mdfs` ABI constraints

- **Kernel comm gate**: `ccci_fsm_ioctl.c` refuses `CCCI_IOC_DO_START_MD` unless
  `current->comm` begins with `"ccci_mdinit"`. `lg6151m-mdboot` sets comm only
  around that ioctl.
- **Monitor FD ownership**: Closing `/dev/ccci_monitor` stops the modem; always
  open it with `O_CLOEXEC` and hold it for the daemon lifetime.
- **Ring blocking writes**: Writes to CCCI responder ports block for ~58 s when
  full; always use `port_write_bounded()` (200 ms budget).
- **Boot order**: `SET_MD_IMG_EXIST`, `RELOAD_MD_TYPE`, `GET_MD_TYPE`,
  `SET_BOOT_DATA`, and `ccb_register_users()` must run *before* `DO_START_MD`.
  `mdfs` must wait until `md1:2` before opening the port.
- **DPMAIF DL stall watchdog (`9893`) & `ccci_poll1` idle sleep (`9897`)**:
  With the IPI lost-wakeup race fixed via `atomic_cmpxchg`/`atomic_xchg` memory
  barriers, the `mt6990_dl_stall_kick` parameter and periodic rxq0 re-kick in
  `dpmaif_traffic_monitor_func()` are removed; read-only stall diagnostics
  remain in `dmesg`. Separately, `9897` replaces `msleep()` with
  `schedule_timeout_idle()` in `ccci_poll1` (`fsm_poll_main()`), eliminating
  the permanent false `+1.0` idle load average caused by `TASK_UNINTERRUPTIBLE`.
  Verified on `6.0.0-alpha.11.dev.7` (Slot B committed): vestigial sysfs
  params (`mt6990_tx_reclaim`, `tx_orphan_once`, `mt6990_dl_stall_kick`) are
  absent, `ccci_poll1` sits in `IW` state (zero `D`-state threads), and
  `/proc/loadavg` dropped from permanent `1.07 1.10 1.09` (`dev.6`) to
  `0.31 0.39 0.18` (decaying post-boot and post-download).

## 6. Linux 6.18.44 SLUB / `page_alloc` diagnostic notes

- `page_frag_free()` calls `free_frozen_pages()` directly, bypassing
  `__folio_put()`.
- In `6.18.44`, `struct slab` stores `slab_cache` at `lru.next`, and
  `__free_pages_prepare()` clears `page->page_type = UINT_MAX` *before*
  `free_page_is_bad()`, so `CONFIG_DEBUG_VM=y` alone can miss live-slab frees.
- Cortex-A55 on MT6990 is ARMv8.2-A (no ARMv8.5 MTE); `ARM64_MTE` is
  unselectable in OpenWrt without `KASAN_HW_TAGS` and must not appear in
  hardening fragments.

## 7. Reading `/sys/kernel/debug/clk/clk_summary` hung the SoC (`SYM-06`, resolved)

- **Historical symptom**: Previously on Linux `6.18.68`, reading
  `/sys/kernel/debug/clk/clk_summary` stalled the MT6990 bus immediately with
  no kernel panic log written to `/sys/fs/pstore`, resetting the box after the
  30 s `mtk-wdt` hardware watchdog expired (observed live on 2026-12-23).
- **Root cause**: Walking `.is_enabled` across peripheral sub-block clock
  gates (`msdc0` at `0x11230068`/`0x112300b4` while `11230000.mmc` was
  runtime-PM suspended with `perao_msdc50_hclk`/`perao_msdc0_slave` gated off,
  and unguarded sub-block gates on `msdc1`, `ssusb`, and `ssusb_phy`) accessed
  clock-gated/unpowered registers and stalled the interconnect bus. In
  addition, `mtk_get_clockgating()` in `drivers/clk/mediatek/clk-gate.c`
  ignored `regmap_read()` errors and read an uninitialized stack variable (hit
  by `imp_iic_top_wrap`'s out-of-range offsets `0xD44E00`/`0xED2E00`).
- **Fix (`clk-mt6990-peri.c` + `9807`)**:
  - `openwrt/target/mt6990/files-6.18/drivers/clk/mediatek/clk-mt6990-peri.c`
    caches the `mediatek,mt6990-scpsys` and `mediatek,mt6990-pericfg_ao`
    regmaps at probe and guards `msdc0`, `msdc1`, `ssusb`, and `ssusb_phy`
    gate `.is_enabled`/`.enable`/`.disable` callbacks on SPM power status
    (`0x0F38 & 0x0F3C`) and active-low `PERICFG_AO` bus-clock bits (`0x3C` /
    `0x40`).
  - `openwrt/target/mt6990/patches-6.18/9807-clk-mediatek-gate-guard-regmap-read-errors.patch`
    propagates `regmap_read()` errors from `mtk_get_clockgating()` and returns
    `0` (disabled) in `mtk_cg_bit_is_cleared()` / `mtk_cg_bit_is_set()`.
- **Verified on `6.0.0-alpha.11.dev.3` (Slot B, live)**:
  - With `11230000.mmc` `runtime_status=suspended`: `cat /sys/kernel/debug/clk/clk_summary`
    exited `0` immediately (`448` lines, unchanged `boot_id`),
    `clk_orphan_summary` exited `0` (`15` lines), `clk_dump` exited `0`.
  - `msdc0_axi_wrap_cken=N`, `msdc0_msdc_rx=N`, `msdc1_msdc_rx=N`,
    `imp_iic_wrap_i2c0..5=N`, `usb_t5ff_chgdt_en=N`, `mm_sel=Y`,
    `perao_msdc1_hclk=Y`.
  - After waking `11230000.mmc` via `dd` (`active`), `msdc0_axi_wrap_cken`
    dynamically transitioned `N -> Y` and `clk_summary` exited `0` (`448`
    lines), with zero `BUG`/`WARNING`/sleeping-in-atomic messages in `dmesg`.
- **Resolved bring-up clock/regulator items (`6.0.0-alpha.11.dev.4`, Slot A)**:
  - **`SYM-02` (`9815`)**: `spmi-mtk-pmif.c` now carries per-SoC required clock
    tables in `struct pmif_data` (`mt6990_pmif_arb` requires
    `vlp_pmif_clk_mux` and `vlp_spmimst_m_clk_mux` via `devm_clk_bulk_get()`);
    the optional-clock bootloader assumption fallback has been removed.
    Verified live: `12804000.spmi` holds both `vlp_pwrap_ulposc_sel` and
    `vlp_spmi_m_sel` (`en=1, prep=1`), `spmi-0`/`0-04`/`0-06`/`0-09` and
    `mt6361-pwrkey` bound cleanly, zero fallback warnings.
  - **`SYM-04` (`9890`)**: `md_reg_table[]` uses explicit `.optional = true`
    flags for the three MT6990 firmware-managed MT6361 rails (`cpu`,
    `vsram_modem`, `vrfdig`); `md1_pmic_setting_init()` only skips `-ENODEV`
    when `.optional` is set, propagates real errors, skips already-acquired
    rails across `-EPROBE_DEFER` retries, and `md_start_platform()` bounds
    `-EPROBE_DEFER` retries (100 × 10 ms) instead of looping forever. Verified
    live: `optional regulator(...) absent in DT, skip` logged cleanly for all
    three, `md1:4`, `+CFUN: 1`, `+CPIN: READY`, `+CSQ: 20, 99`, `wwan0` ping
    2/2 0% loss.
- **MT6990 `scpsys` full 22-domain modeling (`SYM-05`, `9808`, verified live on `6.0.0-alpha.11.dev.5`, Slot B)**:
  - Replaced all 14 `MT6990_ALWAYS_ON_DOMAIN` / `scpsys_power_noop` stubs in
    `drivers/pmdomain/mediatek/mtk-scpsys.c` (`9808`) with exact stock
    `vmlinux.elf` register offsets, status masks, SRAM power/sleep/ISO
    sequences, multi-step `infracfg` bus-protection tables (ACK-polled on
    enable, `ignore_clr_ack` on disable), per-domain clocks, and
    `pericfg`/SPM PCIe sequencing across all 22 domains (`0..21`).
  - Removed erroneous `.sram_pdn_bits = BIT(8)` on `xfi_top_0/1`,
    `xfi_phy_0/1`, and `sgmii_top_0/1` (stock defines none).
  - Wired all 5 stock subdomain edges: `ssusb_phy -> ssusb_top`,
    `xfi_phy_0 -> xfi_top_0`, `xfi_phy_1 -> xfi_top_1`,
    `xfi_phy_0 -> sgmii_top_0`, and `xfi_phy_1 -> sgmii_top_1`.
  - Marked the 5 stock `scpsys_probe` skip-list domains (`conn_on`, `disp`,
    `eth`, `medsys`, `hsm_top`) as `MTK_SCPD_KEEP_DEFAULT_OFF` so
    `mtk_register_power_domains()` skips initial power-on and calls
    `pm_genpd_init(genpd, NULL, true)`.
  - Bound `ethernet@15100000` (the node driven by `mtk_eth_soc.c`) to
    `<&scpsys MT6990_POWER_DOMAIN_NET>` so `netsys` drops
    `GENPD_FLAG_ALWAYS_ON` and uses symmetric power-on/off.
  - **`MSDC` (`6`) runtime PM (Batch 2, `9818` + `9808`, `GENPD_FLAG_ALWAYS_ON` removed)**:
    `msdc_runtime_suspend()` now calls `cqhci_suspend(mmc)` and clears
    `MSDC_INT` before `msdc_save_reg()`/`msdc_gate_clock()`, and
    `msdc_runtime_resume()` calls `cqhci_resume(mmc)` after
    `msdc_restore_reg()`. Both `mmc0` and `mmc1` attach
    `power-domains = <&scpsys MT6990_POWER_DOMAIN_MSDC>;`, and
    `MTK_SCPD_ALWAYS_ON` / `GENPD_FLAG_ALWAYS_ON` are removed from `9808`
    (zero `ALWAYS_ON` domains remain across all 22 MT6990 domains).
  - **Live verification (`6.0.0-alpha.11.dev.5`, Slot B committed + reboot verified in 65.5 s)**:
    - `dmesg` shows clean MD and NETSYS transitions (`E00=4000000d F30=00000000`,
      `E50=c000000d F20=7e07e07e`, MD off/on cycle `F38=39bd4258 -> 39bd4259`),
      zero `Failed to power on/off domain`, zero bus-protection timeouts, and
      zero `BUG`/`WARNING`/`Call Trace` lines.
    - `/sys/kernel/debug/pm_genpd/pm_genpd_summary` confirms all 22 domains
      match expected hardware state (`11 on` / `11 off-0`): `md`, `msdc`,
      `medsys`, `netsys` (`15100000.ethernet` active), `ssusb_phy`/`ssusb_top`
      (`11201000.usb` active), `pcie1` (`11e00000.phy1` + `11288000.pcie`
      active, MT7992E `0001:01:00.0` up), `xfi_phy_0/1`, and `sgmii_top_0/1`
      are `on`; `conn_on`, `audio`, `disp`, `mfg0`, `eip97`, `eth`, `hsm_top`,
      `pcie0`, `pcie2`, `xfi_top_0`, and `xfi_top_1` are `off-0`.
    - Subsystems verified before and after reboot: `eth0`/`eth1` UP with
      `tx-vlan-offload: on`, Wi-Fi radios UP, `md1:4` (`+CFUN: 1`,
      `+CPIN: READY`, `+CSQ: 19, 99`, `wwan0` ping 2/2 0% loss),
      `11230000.mmc` `suspended` with `clk_summary` returning 454 lines
      cleanly, and `lg6151m-health` 10/10 `ok`.
  - **Stock `spm_is_md1_sleep()` (`9895`)** is itself a no-op stub returning `0`.
- **Batch 2 clock/power/devlink cleanup (`6.0.0-alpha.12.dev.1` / `dev.3`, Slot B committed)**:
  - **`imp_iic_top_wrap` dual-window MMIO**: Replaced the truncated
    `syscon@11000000` (`0x1000`) mapping with `syscon@11d44000` carrying both
    4 KiB register windows (`0x11d44000` and `0x11ed2000`, gate offset
    `0xE00`, `CLK_OPS_PARENT_ENABLE`). `/proc/iomem` maps both windows and all
    six `imp_iic_wrap_i2c0..5` clocks read real hardware status (`N`).
  - **`sgmii_phy0`/`sgmii_phy1` via `scpsys` (`pm_runtime`)**: Removed direct
    SPM register bypass and nonexistent `SRAM_PDN` (`BIT(8)`) writes from
    `phy-mtk-mt6990-sgmii.c` (plus unused `mediatek,spm`/`mediatek,sgmii-id`
    DTS properties); `devm_phy_create()` runs before `pm_runtime_enable()` so
    child `phy->dev` does not pin `sgmii_top_0/1` on during `phy_reset()`.
  - **Orphan clocks (`12 -> 3`)**: Fixed 9 missing/mismatched parent links
    (`vlp_tl_vlp_ck`, `vlp_out_26m_ck`, `vlp_rgu_26m_ck`, `apll12_div4`,
    `apll12_tdmout_m/b`, `msdc0_msdc_rx`, `perao_usb_frmcnt`,
    `usb_t5ff_chgdt_en`). Only the 3 ATF/preloader-owned DRAM clocks
    (`emipll_ck -> emi_n_sel -> emi_n_ck`) remain orphaned.
  - **Removed `clk_ignore_unused` and `fw_devlink=off` from `bootargs`**:
    Marked genuinely unclaimed hardware-active clocks with `CLK_IS_CRITICAL`
    (`dvfsrc_sel`, `emi_546_sel`, `emi_624_sel`, `perao_i2c_slave`,
    `perao_usb_*`, `perao_med_*`, `perao_mdap_*`, `perao_p2p_*`,
    `usb_sif_usb_*`, `ifrao_sramrom`, `ifrao_ccif3`), disabled
    `dma-controller@11300000`, and disabled 11 unbound/unpopulated `scpsys`
    consumer DT nodes (`clkitg`, `disable_unused`, duplicate
    `netsys@15100000`, `crypto@10320000`, empty `pcie@11280000/11290000`,
    `gpufreq`, `mmsys_config@14000000`, `dispsys`, `mt6990-afe-pcm@11210000`,
    `consys@18000000`).
  - **Live verification (`6.0.0-alpha.12.dev.3`, Slot B committed)**:
    `boot_audit` 12/12 `ok`, `/proc/cmdline` free of `clk_ignore_unused` and
    `fw_devlink=off`, `12001000.power-controller/state_synced=1` (0 unbound
    consumers), `HW_OFF_TOTAL=110` unused clocks gated off, `devices_deferred`
    lists only `pwmleds`, `mmc0` `suspended` + `msdc off-0` (`clk_summary`
    455 lines clean while `off-0`, 8 MiB direct eMMC read + 512 KiB
    `conv=fsync` write/rm return to `msdc off-0`), `MT6990 MD off/on` ran
    cleanly (`md1:4`, `wwan0` ping 3/3 0% loss `31.1–48.6 ms`), `eth0`/`eth1`
    UP (`tx-vlan-offload: on`, `eth1` bounce via `scpsys` OK), `mt7996e`
    (`wed_enable=Y`) `ap-mld0`/`phy0.1-sta0` UP, `11201000.usb` `configured`/
    `usb0` UP, `[ccci_poll1]` `IW` (0 D-state), zero `dmesg` errors.
- **Batch 3 cleanup (`6.0.0-alpha.12.dev.5`, Slot A committed)**:
  - **Removed 2 dead non-MT6990 kernel drivers** in
    `openwrt/target/config-6.18-mt6990.fragment`: disabled
    `CONFIG_ARM_MEDIATEK_CPUFREQ` (matches `mt2701..mt8516` only) and
    `CONFIG_ARM_MEDIATEK_CCI_DEVFREQ` (matches `mt8183`/`mt8186` only; depends
    on `ARM_MEDIATEK_CPUFREQ`). Kept `CONFIG_MTK_REGULATOR_COUPLER=y` because
    upstream `drivers/soc/mediatek/Kconfig` forces it via `default ARCH_MEDIATEK`
    (`if COMPILE_TEST` prompt only) whenever `CONFIG_REGULATOR=y`. Kept
    `CONFIG_MT6990_GLOBAL_HANGDET=y` intentionally for bounded
    23 s RT-heartbeat panic capture inside the 31 s HW WDT window (`ramoops`).
  - **LVTS evaluation (`lvts_thermal.c` vs `soc_temp_lvts.c`)**: Retained
    `soc_temp_lvts.c` because upstream `lvts_thermal.c` does not model
    MT6990's dual-domain single-node 4-clock no-reset binding, `CALI_HT` dual
    formula, MT6980 RCK sequence, or sensor-0 `soc_max` aggregate zone.
    Removed 8 dead `__maybe_unused` v1/v4/v5 functions and their exclusive
    macros (-354 lines).
  - **Board DTS cleanup & 15.75 MiB `reserved-memory` reclaim**:
    Disabled `pwmleds` (`status = "disabled"`, no LCD panel or `disp_pwm0`;
    clears the last `devices_deferred` entry and retires the `0012` hunk in
    `openwrt/kernel/dts/v6-overlay.patch`). Reclaimed 15.75 MiB of `no-map`
    DRAM (`wocpu0..2_emi` 3 × 256 KiB and `wocpu_data` 15 MiB; removed
    `memory-region` from `wed0..2`; external WO blobs for `mt6990_wed_rx=1`
    are retired in favor of zero-blob AP-RRO `rx=3`, keeping on-chip `wo-dlm`
    SRAM and `ramoops@9dc40000` untouched).
  - **LK DTB invariant (learned from `dev.4` trial rollback)**: Removing stock
    vendor top-level nodes (`dfd_mcu@0c530000`, `gps@18C00000`,
    `gps-reserve-memory`, etc.) in `6.0.0-alpha.12.dev.4` caused 4 consecutive
    pre-`ramoops` (`< 0.041 s`, empty `pstore`) boot failures and automatic
    fallback to Slot B (`dev.3`), because closed-source MTK LK (`lk_a`/`lk_b`)
    queries stock DT paths (`/soc/dfd_mcu`, `/soc/gps`, `/reserved-memory`)
    before jumping to Linux. Keep those nodes intact (with unbound `scpsys`
    consumers disabled from Batch 2).
  - **Live verification (`6.0.0-alpha.12.dev.5`, Slot A committed)**:
    `boot_audit` 12/12 `ok` (`78.5 s`), `active_slot=a`, `state=committed`,
    `floor=6.0.0-alpha.12.dev.5` (Slot B retains `6.0.0-alpha.12.dev.3`).
    `MemTotal` rose from `1,736,696 kB` (`dev.3`) to `1,752,804 kB`
    (`+16,108 kB` / `+15.73 MiB`, `MemAvailable` `1,388,560 -> 1,406,944 kB`);
    all 4 `wocpu*` regions are absent from
    `/sys/firmware/devicetree/base/reserved-memory` while `ramoops@9dc40000`
    remains intact. `devices_deferred` is empty (`0` entries); all 13 LVTS
    thermal zones report valid temperatures (`47.361–53.125 °C`);
    `state_synced=1` (`UNBOUND_COUNT=0`), `HW_ON_TOTAL=263` /
    `HW_OFF_TOTAL=117`, orphans = 3 DRAM clocks only, `imp_iic_wrap_i2c0..5`
    all `N` with `11d44000`/`11ed2000` mapped; `mmc0=suspended` + `msdc off-0`
    (`clk_summary` 455 lines clean while `off-0`, 8 MiB eMMC direct read +
    512 KiB `conv=fsync` write/rm return to `msdc off-0`); `MT6990 MD off/on`
    clean (`md1:4`, `wwan0` ping 3/3 0% loss `30.332–39.390 ms`);
    `eth0`/`eth1` UP (`tx-vlan-offload: on`, `eth1` bounce via `scpsys`
    recovered `1Gbps/Full`); `mt7996e` (`wed_enable=Y`) `ap-mld0`/
    `phy0.1-sta0` UP; `11201000.usb` `configured`/`usb0` UP; `mt6361-pwrkey`
    and `gpio-keys` present; `[ccci_poll1]` `IW` (0 D-state); zero `dmesg`
    errors.
  - **Batch 4 cleanup (`6.0.0-alpha.12.dev.6`, Slot B committed, `floor=6.0.0-alpha.12.dev.6`)**:
    - **MT6361 minimal MFD + `LDO27` (`vusb`) regulator (`9824`, `9822`, `9882`, `9885`)**:
      Added `mt6361-core.c` (`compatible = "mediatek,mt6361"` at `0-04`,
      populating DT children as platform devices with zero SPMI writes) and
      `mt6361-regulator.c` (exposes only `LDO27`/`vusb` at `0x0864` bit 0,
      read-only 3.3 V; skips redundant writes when already enabled; modem-owned
      rails `BUCK6`/`BUCK8`/`LDO19` remain unclaimed per `9890`). Converted
      both byte-identical copies of `mt6361-pwrkey.c` to `platform_driver`
      (`mediatek,mt6361-keys`, strictly read-only `0x0c0` bit 4 per ADR-0044).
      Removed the `vusb33` fallback hunk from `9882` and switched `9885` to
      `dev_err_probe()`. Verified live: `0-04 -> mt6361-core`,
      `keys -> mt6361-pwrkey` (`input0`), `regulator -> mt6361-regulator`
      (`LDO27 (vusb) at 0x0864 (val=0x03, enabled)`, `regulator.5` `3300000 uV`),
      zero `vusb33 provider unavailable` warning, `11201000.usb` `configured`,
      `usb0` UP.
    - **Hardware CPUFreq DVFS enabled (`CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y`)**:
      Enabled `mtk-cpufreq-hw` with `CONFIG_CPU_FREQ_DEFAULT_GOV_SCHEDUTIL=y`
      (`# CONFIG_CPU_FREQ_DEFAULT_GOV_USERSPACE is not set`). Verified live on
      MT6990 silicon: `scaling_driver=mtk-cpufreq-hw`,
      `scaling_governor=schedutil`, 16 OPPs (`430000`–`2200000` kHz); idle
      resides at `430 MHz` (`7965` cs in `time_in_state`) and `dd | sha256sum`
      scaled `1492000 -> 2200000 kHz` immediately. (`cpu cpu0: supply cpu not
      found, using dummy regulator` is benign because MCUPM manages voltage
      internally.)
    - **Boot errors, taint, and `dmesg` flood cleanup**:
      - `mtk-devinfo.c`: switched to `subsys_initcall` (probes at `0.125 s`),
        eliminating `mtk-xsphy` `Failed to create device link (0x180)` and
        early LVTS `-EPROBE_DEFER`.
      - `soc_temp_lvts.c`: switched `nvmem_cell_get()` failure to
        `dev_err_probe()` as defense-in-depth.
      - Excluded colliding `kmod-gpio-button-hotplug` (`image-mt6990.mk`,
        `lg6151m-v6.defconfig`; 187/187 packages), removing all 4
        `Driver 'gpio-keys' is already registered` errors and its OOT taint
        (remaining `tainted=4096` is from `compat`/`mt76`).
      - `9874` (`mtk_eth_soc.c`): fixed `%pM` pointer bug
        (`eth->netdev[i]->dev_addr`) and lowered `dev_err` to `dev_info`
        (logs valid locally-administered random MAC addresses instead of
        bogus `struct net_device` header bytes).
      - `board/lg6151m/mt6990-fiberhome-lg6151m.dts`: added
        `device_type = "pci";` to `pcie@11280000`, `pcie@11288000`, and
        `pcie@11290000` (clears `Missing device_type` warning).
      - `medmcu_helper.c`: lowered `[MEDMCU] core_0 enable` from `pr_err` to
        `pr_info`.
      - `ccci_hif_dpmaif.c` (`9893`) & `ccci_hif_ccif.c`: gated routine 10 s
        traffic dumps behind `dpmaif_traffic_log` / `ccif_traffic_log` bool
        module params (default `false`) while keeping the `MT6990 MEDHW DL
        stall detected` `CCCI_ERROR_LOG` watchdog active. Verified live:
        `CCCI_SPAM_BEFORE=0 CCCI_SPAM_AFTER=0` over 15 s; `dmesg` retains
        `[    0.000000]` boot banner (`843` lines).
      - Refreshed stale header/comments in `9807` and `9816`.
    - **Live regression (`6.0.0-alpha.12.dev.6`, Slot B committed, Slot A
      retains `dev.5`)**: `boot_audit` 12/12 `ok` (`39.3 s`),
      `MemTotal=1,752,804 kB`, `devices_deferred` empty (`0`),
      `state_synced=1` (`UNBOUND_COUNT=0`), 13 LVTS zones valid
      (`48.065–54.807 °C`), `HW_ON_TOTAL=264` / `HW_OFF_TOTAL=109`, orphans =
      3 DRAM clocks only, `mmc0=suspended` + `msdc off-0` (`clk_summary` 455
      lines clean while `off-0`, 8 MiB direct read + 512 KiB `conv=fsync`
      write/rm return to `msdc off-0`), `md1:4` + `wwan0` ping 3/3 0% loss,
      `eth0`/`eth1` UP (`tx-vlan-offload: on`), `mt7996e` (`wed_enable=Y`)
      `ap-mld0`/`phy0.1-sta0` UP, `[ccci_poll1]` `IW` (0 D-state).
    - **Remaining benign/stock-DT and physical-bench-only items**:
      - Stock-DT / firmware-bounded log noise exposed now that `dmesg` retains
        boot: `mt6361-regulator` 37× `Failed to create device link (0x180)`
        with parent `0-04` (from stock child `interrupts` referencing parent
        SPMI node), `debugfs: '11d44000.syscon' already exists in 'regmap'`,
        4× `spmi spmi-0` vendor subnodes without `reg`
        (`md1_sim{1,2}_hot_plug_eint`, `md1_pmic1_eint`, `md_attr`), and
        duplicate stock EVB `i2c-3` `0x28` (`ps5169@28` + `mhl_switch@28`,
        neither populated on CPE).
      - `mt6361-pwrkey` stays polled read-only per ADR-0044 (no vendor SPMI
        RCS IRQ map extracted).
      - `mt7996e`: `eeprom load fail, use default bin` (factory board default
        calibration EEPROM per `999`).
      - `ccci1/rpc`: single `Unknown op_id=0x00004016` returning `FS_NO_OP`.
      - Physical bench only (requires operator hands): `RESET` hole pad
        (pio 6 vs pio 110 press probe) and `LED-PWR` channel identification.

## 8. `mtu3` USB gadget `SSUSB_IP_DEV_PDN` / `force-vbus` ordering

- **Symptom**: After moving `ssusb_device_mode_program()` out of atomic
  `mtu3_start()` into `mtu3_gadget_start()` (to avoid sleeping in
  `phy_set_mode()` under `mtu->lock`), `U3D_MISC_CTRL` read back `0x80000000`
  without `VBUS_FRC_EN | VBUS_ON` (`0x3`), leaving `/sys/class/udc/11201000.usb/state`
  stuck in `not attached` and `usb0` `DOWN`.
- **Root cause**: `ssusb_gadget_init()` calls `mtu3_stop()` (`SSUSB_IP_DEV_PDN=1`)
  at probe. Writing `U3D_MISC_CTRL` before `mtu3_start()` runs
  `mtu3_dev_power_on()` / `mtu3_csr_init()` loses the forced-VBUS bits.
- **Required invariant (`9885`)**: Run sleepable `phy_set_mode()` in
  `mtu3_gadget_start()` before taking `mtu->lock`, cache
  `mediatek,force-vbus` during `get_ssusb_rscs()`, and re-apply the atomic-safe
  MMIO helper `ssusb_device_mode_regs_program()` (`FORCE_IDDIG` +
  `VBUS_FRC_EN | VBUS_ON`) inside `mtu3_start()` right after `mtu3_csr_init()`.
- **IDDIG polarity (`9882`)**: Gate MT6990's inverted `P2D_RG_IDDIG` polarity in
  `phy-mtk-xsphy.c` on `xsphy->mt6990_power_seq` so other SoCs keep upstream
  polarity.
- **Live verification (`6.0.0-alpha.11.dev.5`, Slot B, before and after reboot)**:
  `/sys/class/udc/11201000.usb/state` reports `configured`, `mtu3` logs
  `gadget (super-speed-plus) pullup D+`, `usb0` is `UP` and bridged into
  `br-lan` (`entered forwarding state`), and the connected Windows host
  enumerates `UsbNcm Host Device` as `Up` at `426.0 Mbps`.

## 9. Single-wiphy multi-radio (`mt7996e`) cross-band STA roaming & MLO 5 GHz AP teardown

- **Symptom**: Under dual-band Wi-Fi relay on `radio1` (`phy0.1-sta0`, 5 GHz)
  co-located with the MLO AP (`ap-mld0`, `radio0` 2.4 GHz + `radio1` 5 GHz),
  wireless LAN latency jumped from normal low-latency 5 GHz RTT to ~60 ms
  jitter (`17–95 ms`), with `ap-mld0` reduced to a single active link
  (`link ID 0`, 2.4 GHz Ch 1 20 MHz) and `phy0.1-sta0` associated on
  `2412 MHz` despite being configured on `radio1` (`band=5g`).
- **Root cause**:
  1. Upstream OpenWrt `wifi-scripts` (`usr/share/ucode/wifi/supplicant.uc`)
     emitted `freq_list=5180 ... 5825` only at the top-level global scope
     (`wpa_s->conf->freq_list`), not inside `network={ ... }`
     (`ssid->freq_list`). In `wpa_supplicant`, top-level `freq_list` is only a
     scan-frequency hint (`scan.c`), whereas `wpa_scan_res_match()`
     (`events.c`) enforces `freq_allowed(ssid->freq_list, bss->freq)` only on
     the per-network `freq_list`.
  2. Because MT7992E exposes both 2.4 GHz (`radio0`) and 5 GHz (`radio1`) under
     a single `cfg80211` wiphy (`phy#0`), 2.4 GHz BSSes from `radio0` live in
     the shared `phy#0` scan cache. When `phy0.1-sta0` suffered a transient
     `CTRL-EVENT-BEACON-LOSS` and temporarily ignored its 5 GHz BSSID,
     `wpa_supplicant` matched the same upstream SSID on a cached 2.4 GHz BSS
     (`2412 MHz`) and associated `phy0.1-sta0` on 2.4 GHz.
  3. `hostapd` (`channel_follow=1`) then attempted to switch `radio1`'s 5 GHz
     `ap-mld0` link to `2412 MHz`, failed with
     `Configured VHT capability [VHT_CAP_MAX_MPDU_LENGTH_MASK] exceeds max value supported by the driver (2 > 0)`
     and `ap-mld0: Unable to setup interface.`, permanently killing the 5 GHz
     MLO link until `wifi reload radio1`.
- **Root-cause fix**:
  - `openwrt/target/wifi-scripts/supplicant-network-freq-list.patch` (applied
    via `openwrt/target/overlay.tsv`): in `setup_sta()`, emit `freq_list`
    inside `network={ ... }` whenever `config.mode == 'sta' && !config.mlo &&
    config.freq_list`, enforcing strict per-radio band locking in
    `wpa_scan_res_match()` while preserving multi-radio MLO STAs.
  - Defense-in-depth in `lg6151m-wifi-relay`: `probe_sta_assoc()` validates the
    associated frequency/channel against `CFG_DEVICE`'s band (`radio0`
    `2400–2500 MHz` / Ch `1–14`, `radio1` `>= 4900 MHz` / Ch `> 14`), and
    `cmd_daemon()` monitors MLO AP active link count while the co-located STA
    is connected, reloading `CFG_DEVICE` and reassociating clients (with a
    25 s dwell and 90 s cooldown) if an MLO AP stays degraded at `< 2` links.
- **Live verification (`6.0.0-alpha.12.dev.7`, Slot A committed, Slot B
  retains `dev.6`)**: `boot_audit` 12/12 `ok` (`39.3 s`), `lg6151m-health`
  `10/10 ok`, `/var/run/wpa-supplicant-phy0.1-sta0.conf` contains
  `freq_list=5180 ... 5825` inside `network={ ... }`, `phy0.1-sta0` associated
  on `5785 MHz` (Ch 157, 40 MHz) and healthy in `wanprobe`, and `ap-mld0`
  reports both `link ID 0` (`2412 MHz`) and `link ID 1` (`5785 MHz`, 40 MHz)
  `ENABLED` with zero `Unable to setup interface` / `VHT_CAP` errors.
