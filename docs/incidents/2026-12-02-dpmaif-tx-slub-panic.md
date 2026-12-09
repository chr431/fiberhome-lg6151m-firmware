# 2026-12-02: uncommanded reboot on alpha.41 from SLUB corruption during dpmaif TX release

## Timeline

All UTC times from device clock and pstore timestamps (local time CST = UTC+8);
at the time of the crash the box was on `5.0.0-alpha.41`, kernel `6.18.44-v5 #1` (`g25`, slot A).

| UTC time | kernel uptime | what |
|---|---|---|
| ~2026-12-01T14:33:56Z | 0 s | Boot of `5.0.0-alpha.41` (`g25`) started after release deploy |
| 16:08:28Z | 5,671.929 s | Last `mtk_soc_eth` message before crash: normal g25 stand-down counter (`2048 times`); zero watchdog warnings, zero orphan reclaims |
| 16:09:44Z | 5,747.688 s | Sudden 5G `wwan0` traffic burst: `dpmaif` `txq2` jumps from `w/r/rel=(42,42,42)` (`tx=21`) to `(536,532,532)` (`tx=268`, `rx=905`) |
| 16:09:50Z | 5,754.052 s | **Oops #1** (CPU 2, `dnsmasq` pid 2032, `udpv6_sendmsg -> __ip6_append_data -> ip_generic_getfrag`): `usercopy: Kernel memory overwrite attempt detected to SLUB object 'kernfs_node_cache' (offset 80, size 328)!` -> `Kernel BUG at usercopy_abort+0x6c/0xa0` |
| 16:09:50Z | 5,754.069 s | **17 ms later, WARNING** (CPU 0, `kworker/u16:1` pid 6388, `Workqueue: md1_tx2_worker dpmaif_tx_done`): `WARNING at free_large_kmalloc+0xb4/0xf8` via `kfree -> skb_free_head -> skb_release_data -> dev_kfree_skb_any_reason -> ccci_free_skb -> dpmaif_relase_tx_buffer+0x11c/0xa80`; `page dumped because: Not a kmalloc allocation` (`pfn:0x81852`, `refcount:1`, `flags:0x0`) |
| 16:09:51Z | 5,755.078 s | **Oops #2** (CPU 3, `dnsmasq` pid 7914, `udp_sendmsg -> __alloc_skb -> kmalloc_reserve -> get_freepointer+0x10/0x28`, size `0x400` = `kmalloc-1k`): data abort on corrupted freepointer `0x7fde895c957ffaad` |
| 16:09:51Z | 5,755.151 s | **Oops #3** (CPU 2, `dpmaif_rx_push` pid 1551, `ccmni_rx_callback -> __icmp_send -> __alloc_skb -> kmalloc_reserve -> get_freepointer+0x10/0x28`, size `0x400` = `kmalloc-1k`): data abort on corrupted freepointer `0x7f368058957ff8ad` |
| 16:09:51Z | 5,755.214 s | `Kernel panic - not syncing: Oops: Fatal exception in interrupt`; `Rebooting in 10 seconds..` (`panic=10`) |
| 16:10:01Z | 0 s | Clean warm reboot (`boot.reason=4`) back into `5.0.0-alpha.41` (`TRY_A` cleared `01 -> 00` by `S98v5boot`); `S05v5logd` archived all three ramoops dumps to `/data/v5/logs/pstore/1796141391-dmesg-ramoops-{0,1,2}` |

## Impact

- One uncommanded reboot ~96 minutes into uptime, with ~40 s service
  interruption (reboot + `rcS` bring-up).
- Automatic recovery succeeded without operator intervention: slot A stayed
  active (`0f 00 01 00 00 0e 00 01 00 00`), `pstore` captured the complete
  crash trace, and all core services returned to healthy state (only
  `uplink.login` read `down` from upstream EAP failure, unrelated).

## Root cause

### 1. Recurring pattern across 4 boots (pstore inventory)

A full read-only audit of all 13 archived `pstore` dumps on `/data/v5/logs/pstore/`
established that the `2026-12-01T16:09Z` crash is **not** a one-off `alpha.41`
regression. Across six distinct archived crashes, **four** share the exact same
SLUB failure signature (two others are unrelated: `1795583684` is a `247 s` early
boot `hung_task`, and `1796107358` is the intentional `MT6990-HANGDET` fault test
from patch `0019`):

| # | pstore archive (UTC) | uptime | taint / modules | corrupted slab cache(s) | victim(s) & decoded proof |
|---|---|---|---|---|---|
| 1 | `1795723956` (`2026-11-26T20:12:36Z`) | 19,050 s | `Not tainted` (pre-`0016`–`0020`, no `mt6361_pwrkey`) | `kmalloc-128` (`order=0`) | CPU 2 `napi/mtk_eth-0`: `x0 ^ x1` proves raw freepointer at `0xffffff802767f4c0` was `0x0` (zeroed page) |
| 2 | `1795980307` (`2026-11-29T19:25:07Z`) | 11,025 s | `G D W O` (9,999 Oopses) | `kmalloc-16` (`order=0`) on 3 CPUs + `kmalloc-4k` (`order=3`) on CPU 2 | CPUs 0/1 `kmalloc-16` raw freepointer `0x0`; CPU 2 `v5qos`/`v5modemd` read unobfuscated `slab->freelist = 0x3a000` (which overlays `folio->__folio_index`) |
| 3 | `1795986577` (`2026-11-29T21:09:37Z`) | 6,253 s | `G O` | `radix_tree_node` (`order=2`) | CPU 2 `mt76-tx phy0`: `delete_node` WARN (`private_list.next == 0`) followed 9.3 ms later by `kmem_cache_alloc_noprof` Oops on raw `0x0` freepointer in the same 4 KiB page |
| 4 | `1796141391` (`2026-12-01T16:09:51Z`) | 5,754 s | `G B O` (`alpha.41` / `g25`) | `kmalloc-1k` (`order=2`), 3 distinct slabs | `0xffffff8004e94000` reallocated as a genuine `kernfs_node_cache` order-0 slab (`usercopy_abort`) + `0x0` freepointer (`dpmaif_rx_push`); `0xffffff8001852000` (`pfn 0x81852`) split to an order-0 page (`flags=0x0`, `refcount=1`, `LIST_POISON2`, `page_type=0xffffffff`) caught by `dpmaif_relase_tx_buffer -> kfree`; `0xffffff8000e0a000` zeroed freepointer (`dnsmasq`) |

### 2. Proven low-level mechanism (Linux 6.18 MM)

All four crashes share one mathematically proven mechanism: **live SLUB slab
folios are being silently freed back to the buddy allocator while SLUB still
holds them on `kmem_cache_cpu->slab`/`freelist` and live objects still point
into them.**

Why this happens silently without a single `BUG: Bad page state` message on
`6.18.44-v5`:

1. A live SLUB folio has `folio->_refcount = 1`, `folio->mapping = slab->slab_cache`
   (non-NULL), and `page->page_type = PGTY_slab`. Normal SLUB reclaim in
   `__free_slab()` (`mm/slub.c:3364-3368`) clears `folio->mapping = NULL` and
   `__folio_clear_slab(folio)` before calling `free_frozen_pages()`.
2. When an **unbalanced / extra `folio_put()` / `put_page()`** (directly, via
   `page_frag_free()` / `skb_free_frag()`, or via a double-free of a
   `head_frag == 1` SKB) hits a physical page that has since been reallocated
   to SLUB, `folio_put_testzero()` drops `_refcount` `1 -> 0` and invokes
   `__folio_put()` (`mm/swap.c:97`) -> `free_frozen_pages()` ->
   `__free_pages_prepare()` (`mm/page_alloc.c:1427-1436`).
3. `__free_pages_prepare()` unconditionally wipes `page->page_type = UINT_MAX`
   (erasing `PGTY_slab`) and **only** calls `free_page_is_bad(page)` (which
   would catch the still-non-NULL `page->mapping == slab->slab_cache`) when
   `is_check_pages_enabled()` is true.
4. In `g25`, `# CONFIG_DEBUG_VM is not set` and none of `init_on_alloc=1`,
   `init_on_free=1`, or `debug_pagealloc=on` are enabled, so the static key
   `check_pages_enabled` (`mm/mm_init.c:2544`) is **false**. The live slab
   folio is silently returned to the buddy allocator, split into order-0 pages,
   and handed out to unrelated callers (`kernfs_node_cache`, `__GFP_ZERO`
   allocations, page-cache folios writing `__folio_index`), which zero or
   overwrite SLUB freepointers and crash innocent victims seconds to minutes
   later.

### 3. Hypotheses ruled out by forensic evidence

- **LAN TX stall (`mtk_eth_soc.c` patches `0016`–`0020`) and `mt6361_pwrkey`:**
  **Ruled out as cause.** Crash #1 (`1795723956`) predates all of `0016`–`0020`
  and ran `Not tainted` without `mt6361_pwrkey`. In Crash #4, `mtk_soc_eth` had
  zero `NETDEV WATCHDOG` warnings, zero orphan reclaims, and zero link bounces.
- **RAM / hardware / rogue DMA bitflip:** **Ruled out.** DMA cannot place a
  `struct page` onto buddy free lists, split an order-2 folio into order-0
  pages with `LIST_POISON2`, or allocate one sub-page to `kernfs_node_cache`.
- **`mt7996e` WED / HWRRO (`CVE-2026-90371`):** **Ruled out.** Live sysfs
  confirms `/sys/module/mt7996e/parameters/wed_enable` is `N`
  (`MT76_HWRRO_OFF`).
- **`mtk_eth_soc` `page_pool`:** **Ruled out.** MT6990 is `netsys_v1`
  (`mtk_page_pool_enabled()` is `false`); `mtk_eth_soc` uses `napi_alloc_frag`
  / `skb_free_frag`.
- **SLUB sheaves (`973a`):** **Ruled out.** Patch `973a` is already present in
  `g25` (`mm/slub.c:2625`), and `sheaf_capacity > 0` is only configured for
  `maple_node` and `vma_area_struct`, not `kmalloc-*` or `radix_tree_node`.
- **`dpmaif_relase_tx_buffer()` simple self-double-free:** **Ruled out as the
  primary cause.** `txq->worker` runs with `max_active=1`, clears
  `cur_drb_skb->skb = NULL` immediately on release, and in Crash #4
  `dpmaif_relase_tx_buffer()` was freeing a `kmalloc-1k` (`head_frag == 0`) TX
  SKB whose slab folio had already been stolen before `kfree()` ran.

### 4. Static audit findings and ranked suspects (open until runtime capture)

Host-side source audit covered `mm/{slub.c,page_alloc.c,swap.c,mm_init.c}`,
`drivers/misc/mediatek/{eccci/,ccmni/,medmcu/rv33/}`,
`drivers/net/ethernet/mediatek/mtk_eth_soc.c` (+ V5 patches `0001`–`0020`),
`drivers/net/wireless/mediatek/mt76/` (+ comparison against the `openwrt-mt6990`
`mt76` patch queue), `net/nat/foe_hook/`, and `net/core/{skbuff.c,gro.c}`.

No single unconditional double-`put_page()` line was found statically; the
offending extra `folio_put()` is a subtle race or edge-case among three ranked
suspects:

1. **Active `head_frag == 1` SKB (`page_frag` / `page_pool`) forwarding path**
   (`wwan0` `dpmaif`/`ccmni` with `ENABLE_WQ_GRO` + `NETIF_F_GRO_FRAGLIST` <->
   `br-lan` <-> `mtk_eth_soc` `frag_list` / `mt7996e` `page_pool`, including
   `net/core/skbuff.c` `hwnat_*` hooks): strongest temporal correlation (all
   four crashes occurred with `wwan0` active; Crash #4 fired 6.3 s after
   `wwan0` woke from 11+ min idle).
2. **`eccci` `ccci_bm.c` `RECYCLE` pool / `port_proxy.c` concurrency:** a
   second `ccci_free_skb()` on a pooled SKB sees cleared `CCCI_BUF_MAGIC` and
   falls through to `dev_kfree_skb_any()` while the SKB remains in
   `skb_pool_4K`, creating a delayed double `page_frag_free()`.
3. **Linux `6.18.44` core `mm/` or `net/core/` (`page_pool` / `gro` / `skbuff`)
   bug** fixed in a later `6.18.y` stable release.

**Additional latent bugs found during audit (worth backporting independently):**
because V5 builds in-tree `drivers/net/wireless/mediatek/mt76/` rather than the
OpenWrt `package/kernel/mt76/` overlay, `g25` is missing four `mt7996`
memory-safety patches from the upstream MT6990 OpenWrt tree:
- `998-mt7996-fix-tx-link-array-oob.patch` (OOB index `0xf` into 15-element
  `link[]` in `mt7996_tx()` under MLO — `hostapd.mlo` is active on this box)
- `994a-mt7996-quiesce-async-work-before-reset.patch` (stale work / RCU link
  frees across SER/reset)
- `996-mt7996-reject-short-mcu-events.patch` and
  `997-mt7996-validate-ps-sync-events.patch` (truncated MCU / PS-sync TLV
  bounds checks)

None of these four directly triggers a silent `folio_put()` outside reset/MLO
error paths, so they are tracked as independent safety fixes rather than the
proven primary cause of the four SLUB crashes.

## Response

- Read-only evidence collection and full pstore inventory completed (all 13
  files on `/data/v5/logs/pstore/` classified; no device writes or reboots).
- Archived Crash #4 dumps plus the three earlier SLUB dumps (`1795723956`,
  `1795980307`, `1795986577`) under
  (local workstation capture).
- **Later the same day:** the boot storage pass trimmed the box's own archive
  (the `logs` class sat at its cap, and a file written before the clock is
  stepped is always the oldest entry -
  [storage-budget](../reference/storage-budget.md), the fourth defect). The
  three Crash #4 dump parts and a console tail were still in the ramoops
  zone; they were pulled read-only before the next reboot and are in
  (local workstation capture) with their
  hashes. The archive is `/data/v5/crash/`, a storage class of its own, since.
- Completed host-side static audit of `mm/`, `eccci`/`ccmni`, `mtk_eth_soc`,
  `mt76`/`mt7996e`, `foe_hook`, and `net/core/`.

## Prevention (open)

1. **Deterministic 1-shot runtime capture (highest priority, after or alongside
   [ADR-0050](../adr/0050-dual-v5-ab-slots.md) A/B safety net):**
   - Build a diagnostic dev kernel with `CONFIG_DEBUG_VM=y` (which enables
     `check_pages_enabled` at boot in `mm/mm_init.c:2544`; alternatively
     `init_on_free=1` on `bootargs` enables the same static branch at higher
     runtime cost) and optionally `slub_debug=F`.
   - Add a 5-line diagnostic guard at the top of `__folio_put()` in
     `mm/swap.c`: if `unlikely(folio_test_slab(folio))`, log
     `WARN_ONCE(1, ...)` with `slab_cache->name` and return without calling
     `free_frozen_pages()`. This captures the **exact offending caller stack**
     on the first stray `folio_put()` while preventing cascading slab
     corruption and crash.
2. **Backport the 4 missing `mt7996` memory-safety patches** (`994a`, `996`,
   `997`, `998`) to the V5 kernel patch queue.
3. **Evaluate a `6.18.y` stable bump** once the diagnostic stack trace
   identifies whether the offending caller lives in vendor `eccci`/`mt76`/
   `mtk_eth_soc` or upstream `net/core`/`mm`.

## Evidence

- (local workstation capture)
  (Crash #1: `kmalloc-128`, `Not tainted`, `napi/mtk_eth-0`)
- (local workstation capture)
  (Crash #2: `kmalloc-16` + `kmalloc-4k` `slab->freelist = 0x3a000`, 9,999 Oopses)
- (local workstation capture)
  (Crash #3: `radix_tree_node` zeroed page, `mt76-tx phy0`)
- (local workstation capture)
  (Crash #4: Panic#4 Part1, lines 976, 1082-1337)
- (local workstation capture)
  (Crash #4: Oops#2 Part1)
- (local workstation capture)
  (Crash #4: Oops#3 Part1)
- (local workstation capture)
- (local workstation capture)
