# SoC/Modem/FE root cause of `0x80000000..0x80017fff` (`5a 0a 50 5a`) corruption

## Question

Following the [low-DRAM hardware isolation](2026-12-17-low-dram-slub-corruption-isolation.md) on `dev13-low32m`, which SoC bus master, domain, or offload path writes `bits [19:12] = 0` inside `0x80000000..0x8001ffff` during active `wwan0` traffic, and does a clean driver/SoC root fix exist without forfeiting low DRAM via `no-map` DTS reservation?

## Method

1. **EMIMPU (`0x1021a000`) domain exclusion (`dev13-low32m`)**: Read active EMIMPU regions (`R00`–`R31`) via `soc_probe`, confirmed AP CPU domain (`d2`) via `R00_DOM_2` (`d2=5` caused all `0x80000000..0x8001ffff` CPU reads to return `0x00`), and blocked all 15 non-`d2` domains on `R00` (`0x80000000..0x8001ffff`, `R00_ONLY_D2`, `APC_LO=0x00b6da2d`, `APC_HI=0x00b6db6d`), as well as `d1`, `d3` (`MEDMCU`), and `d7` individually.
2. **ARM64 EL1 linear-map Read-Only trap (`dev13-low32m`, `diag_probe` v15.1)**: Walked `TTBR1_EL1`, set the 32 × 4 KiB PTEs covering `0x80000000..0x8001ffff` read-only (`pte_wrprotect` + `tlbi vmalle1is`), and ran an 8 s `wwan0` UDP flood (`RO_LINEAR_TRAP_5A`).
3. **32-bit LE bitmask & direction bisection (`diag_probe` v12–v15)**: Probed 25 fill modes across bytes `+0..+95`, unidirectional `wwan0` UDP TX (`WWAN_TX_NO60K`), and HTTP RX (`WWAN_RX_ONLY`).
4. **MEDMCU/DPMAIF offload isolation build (`dev14-nomed`)**: Built a trial Slot B kernel (`--no-commit`) with `#define _DPMAIF_MED_SUPPORT_` commented out in `ccci_config.h` and `medmcu_init()` skipped in `medmcu_helper.c`, and tested under `wwan0` UDP TX stress.
5. **Frame Engine (`0x15100000`) & PPE (`0x15102200` / `0x15102600`) live verification (`dev12` & `dev13-low32m`)**: Dumped `FE`, `CDMM`, `MDMA`, `FDMA`, and `PPE0`/`PPE1` registers; performed a live toggle and `MTK_PPE_TB_BASE` redirection test (`diag_probe` v15.2); and built/tested a candidate driver fix (`dev15-ppefix`) on Slot B (`--no-commit --bar health`) keeping `MEDMCU` and `_DPMAIF_MED_SUPPORT_` active.

## Evidence

### 1. Bus domain, CPU MMU exclusion, and 32-bit bitmask rules

- **EMIMPU (`0x1021a000`)**: `R00` defaults to all zeros (leaving `0x80000000..0x8000ffff` unprotected). Allowing only AP domain `d2` while blocking all 15 non-`d2` domains (`R00_ONLY_D2`, including `d1`, `d3` `MEDMCU`, `d7`) left corruption unchanged (`low_mon_hits=20`, `vio=0` at `0x80003a81..3ba1`). The corrupting master shares AP EMI domain `d2`.
- **EL1 stage-1 RO proof**: With `0x80000000..0x8001ffff` mapped strictly Read-Only (`ro=1`), `RO_LINEAR_TRAP_5A` triggered **zero EL1 permission faults** while `0x80001800, 1860, 18c0, 1920` still mutated `5a 5a 5a 5a -> 5a 0a 50 5a` (`low_mon_hits=20`). The writer is a `d2`-domain DMA master bypassing CPU page tables.
- **Exact trigger rule**: Corruptions only required bytes `+0..+3` (`fill_04b5a`: 16 hits) at 4-entry `0x60` (96 B) clusters aligned to `0x180` (384 B). Tested 32-bit LE words cleared `bits [19:12]` (`W & ~0x000ff000`) for `0x5a5a5a5a`, `0x55555555`, `0x5f5f5f5f`, `0x50505050`, `0x505a5a50`, `0x5a50505a`, `0x505a5050`, `0x50505a50`, `0x50505a00`, `0x10505050`, and `0x500f5050`, while `0x005a5a00`, `0x005a5050`, `0x70505050`, `0x50500f50`, `0x50500050`, `0x5a00005a`, `0x3c3c3c3c`, `0xa5a5a5a5`, `0xaaaaaaaa`, `0xffffffff`, and `0x00000000` produced `0` hits (`bits [29:28] == 01` and `bits [15:12] == 5` required). `WWAN_TX_NO60K` hit (`12` hits); isolated `WWAN_RX_ONLY` had `0` new hits.

### 2. Isolating the `MEDMCU` + `FE` + `PPE0`/`PPE1` chain

- **`dev14-nomed` (`_DPMAIF_MED_SUPPORT_` off, `medmcu_init` skipped)**: Booted with all 12 health checks passing (`modem.wwan = up`), transmitted 87,115 cumulative `wwan0` packets (`127.88 MB`), and produced **`low_mon_hits=0`** across `NOMED_5A_12S`, `NOMED_RO_5A_12S`, and TX counter verification.
- **Unconfigured `PPE0` (`0x15102200`) and `PPE1` (`0x15102600`) left active with `TB_BASE = 0`**:
  - [`972-net-ethernet-mediatek-add-mt6990-support.patch`](../../openwrt/target/mt6990/patches-6.18/972-net-ethernet-mediatek-add-mt6990-support.patch) and [`972a-net-ethernet-mediatek-register-mt6990.patch`](../../openwrt/target/mt6990/patches-6.18/972a-net-ethernet-mediatek-register-mt6990.patch) register `mt6990_data` with `.offload_version = 0` and `.ppe_num = 0`, `.foe_entry_size = MTK_FOE_ENTRY_V2_SIZE` (96 B), and `MT6990_CAPS` omits `MTK_RSTCTRL_PPE1`. Consequently, `mtk_eth_soc.c` never disables or resets `PPE0`/`PPE1`.
  - Live register dumps (`dev12` and `dev13-low32m`) showed both `PPE0` (`0x15102200`) and `PPE1` (`0x15102600`) active with `GLO_CFG = 0x0000020d` (`MTK_PPE_GLO_CFG_EN` bit 0 set), `FLOW_CFG = 0x0000000e`, `TB_CFG = 0x0016f000` (`ENTRY_NUM = 0` => 1024 entries × 96 B = `0x18000` / 96 KiB table spanning `0x80000000..0x80017fff`; `SCAN_MODE = 2`), and **`MTK_PPE_TB_BASE = 0x00000000`** (which maps to DRAM PA `0x80000000` on Frame Engine's bus).
  - In `medmcu_helper.c` (`fe_pdma_tx_dma_init()`), `MDMA` TX descriptors set `txd_info5.FPORT = 4` (`PSE_PPE1_PORT` in `mtk_eth_soc.h`). Every `wwan0` packet traversing the `MEDMCU`/`FE` path triggers `PPE` 4-entry `0x180`-aligned FOE bucket lookup/aging in `0x80000000..0x80017fff`; any `SLUB_RED_INACTIVE` word (`0x5a5a5a5a`) matching `MTK_FOE_IB1_STATE = 01` (`UNBIND` at `bits [29:28]`) has `bits [19:12]` cleared (`5a 0a 50 5a`). All 10 historical Lineage C addresses (`0x80001800..0x80017880`) sit strictly below `0x80018000`.
- **Live `PPE` toggle & `TB_BASE` redirection (`dev13-low32m`)**:
  - `A_BASELINE_PPE_ON` (`glo=0x20d`, `tb_base=0x0`): `low_mon_hits=16` at `0x80016381, 63e1, 6441, 64a1`.
  - `B_PPE_OFF` (`glo=0x20c`): `low_mon_hits=0`.
  - `C_PPE_ON_SAFE_TB` (`glo=0x20d`, `TB_BASE = 0xb72c0000` pointing to an allocated 256 KiB DMA buffer): **`low_mon_hits=0`** in `0x80000000..0x8001ffff`, while the identical offset inside the DMA buffer (`0xb72d6381, 63e1, 6441, 64a1` = `0xb72c0000 + 0x16381..`) mutated (`total_hits=8`, `5a -> 0a 50`).

### 3. Verified driver root fix (`dev15-ppefix`)

- Patching `mtk_hw_init()` in `mtk_eth_soc.c` (inside `MTK_HAS_CAPS(eth->soc->caps, MTK_SOC_MT6990)` when `!eth->soc->offload_version`) to zero `PPE0` (`0x2200`, `0x2204`, `0x221c`) and `PPE1` (`0x2600`, `0x2604`, `0x261c`), leaving `_DPMAIF_MED_SUPPORT_` and `MEDMCU` enabled:
  - Passed `deploy.py --bar health` (`12/12` checks OK, `modem.wwan = up`).
  - `MEDMCU` initialized normally without re-enabling `PPE0`/`PPE1` (`glo=0`, `flow=0`, `tb_cfg=0`, `tb_base=0`).
  - Under heavy `wwan0` UDP TX stress (`DEV15_5A_12S`: `122 -> 35,326` pkts / `52.20 MB`; `DEV15_MIX_12S`: `35,326 -> 70,665` pkts / `104.58 MB`), `wwan0` stayed `UP` (`net.wwan = ok`, `net.wanprobe = ok`) with **`low_mon_hits=0` and `vio=0`**.

## Conclusion

The `0x80000000..0x80017fff` (`5a 0a 50 5a`) corruption has an exact, software-eliminable SoC/driver root cause: `MT6990`'s Frame Engine (`0x15100000`, AP EMI domain `d2`) boots with `PPE0` (`0x15102200`) and `PPE1` (`0x15102600`) enabled (`GLO_CFG = 0x20d`, `TB_CFG = 0x0016f000`, `TB_BASE = 0x00000000` => `0x80000000..0x80017fff`), and `mtk_eth_soc.c` (`mt6990_data` with `offload_version = 0, ppe_num = 0`) never quiesces or resets them, so `MEDMCU` (`MDMA` `FPORT = 4` / `FE`) traffic causes `PPE` to read-modify-write 96 B FOE entries in live low DRAM. Quiescing `PPE0` and `PPE1` in `mtk_hw_init()` when `!eth->soc->offload_version` eliminates the corruption completely without sacrificing DRAM via a `no-map` DTS reservation and without disabling `MEDMCU` offload.

## Open items

1. Land the `PPE0`/`PPE1` quiesce fix (also clearing `PPE2` if present / `MTK_PPE_CACHE_CTL` for completeness) into the MT6990 patch series (`972-net-ethernet-mediatek-add-mt6990-support.patch` or a follow-up `972e-*` patch) when ready to target `main`.
2. Revisit the separate Lineage B high-PA freepointer corruptions (`#7`–`#9` in [low-DRAM isolation](2026-12-17-low-dram-slub-corruption-isolation.md)) only if they recur outside `0x80000000..0x80017fff`.

## Addendum (`dev.13` 7h44m soak -> `PPE1` `MD_TOAP_BYP` preservation)

- A 7 h 44 m live soak on `6.0.0-alpha.1.dev.13` (with both `PPE0` and `PPE1` zeroed) ran with **zero panics or reboots** (stable `boot_id`, zero new `pstore` entries), confirming that shutting off the unconfigured PPE path stops the low-DRAM crash trigger under real uptime.
- However, zeroing `PPE1` completely caused `wwan0` to stop receiving downlink packets (`TX = 12,413`, `RX = 0`; `[ccci1/dpmaif] MT6990 DL q0: pit rd/wr/rel=0/0/0`): `MEDMCU` MDMA TX descriptors route through `FPORT = 4` (`PSE_PPE1_PORT`), which requires `PPE1` enabled (`MTK_PPE_GLO_CFG_EN`) with `MTK_PPE_MD_TOAP_BYP_CRSN0..2` (`0x0e`) to forward cellular RX frames to the AP.
- Final root fix (`dev.14` / updated patch `0024`):
  - Disable `PPE0` completely (`GLO_CFG = 0, FLOW_CFG = 0, TB_CFG = 0`) and point its `TB_BASE` at a zeroed 128 KiB coherent dummy FOE buffer.
  - Keep `PPE1` enabled solely in Modem-to-AP bypass mode (`MTK_PPE_MD_TOAP_BYP_CRSN0..2`, `MTK_PPE_GLO_CFG_EN | IP4_L4_CS_DROP | IP4_CS_DROP | FLOW_DROP_UPDATE`) while zeroing `MTK_PPE_TB_CFG` and pointing `PPE1`'s `MTK_PPE_TB_BASE` at the 128 KiB dummy FOE buffer instead of `0x0` (`0x80000000`).
