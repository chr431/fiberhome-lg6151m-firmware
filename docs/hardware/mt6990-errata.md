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
  - UCI keeps `flow_offloading_hw='0'` by default (opt-in) because HW PPE
    bypasses `tc`/CAKE SQM, `.has_accounting` is currently `false`, and
    IPv6/PPPoE/VLAN/24h soak remain to be verified.
  - Verified on `6.0.0-alpha.5.dev.3` (`eth0 ↔ eth1` Gigabit NAT):
    `933–949 Mbps` unidirectional / `1486 Mbps` bidirectional at `1.7–2.2%`
    CPU (`0.1%` softirq, `6.8–9.2` ETH IRQ/s, `BND=2/8`), with `wwan0`
    (`5/5`, 0% loss) and `ap-mld0` unaffected.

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

## 6. Linux 6.18.44 SLUB / `page_alloc` diagnostic notes

- `page_frag_free()` calls `free_frozen_pages()` directly, bypassing
  `__folio_put()`.
- In `6.18.44`, `struct slab` stores `slab_cache` at `lru.next`, and
  `__free_pages_prepare()` clears `page->page_type = UINT_MAX` *before*
  `free_page_is_bad()`, so `CONFIG_DEBUG_VM=y` alone can miss live-slab frees.
- Cortex-A55 on MT6990 is ARMv8.2-A (no ARMv8.5 MTE); `ARM64_MTE` is
  unselectable in OpenWrt without `KASAN_HW_TAGS` and must not appear in
  hardening fragments.

## 7. Reading `/sys/kernel/debug/clk/clk_summary` hangs the SoC

- **Symptom**: On Linux `6.18.68`, reading `/sys/kernel/debug/clk/clk_summary`
  stalls the MT6990 bus immediately with no kernel panic log written to
  `/sys/fs/pstore`, and the box resets after the 30 s `mtk-wdt` hardware
  watchdog expires (observed live on 2026-12-23; `bootctrl` remained intact
  and the device recovered cleanly into the committed slot).
- **Root cause**: The debugfs clock summary walk queries an unpowered MT6990
  clock domain register, hanging the interconnect bus.
- **Required rule**: Never read `/sys/kernel/debug/clk/clk_summary` on MT6990
  in scripts, diagnostics, or automated audits.
