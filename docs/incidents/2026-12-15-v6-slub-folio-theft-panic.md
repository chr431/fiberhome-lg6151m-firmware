# 2026-12-15: uncommanded reboot on V6 Slot B from SLUB folio-theft panic

## Timeline

All UTC times from device clock and `pstore` timestamps (local time CST = UTC+8);
the box was running V6 `6.0.0-alpha.1.dev.1` (Linux `6.18.44`, Slot B `committed`).

| UTC time | kernel uptime | what |
|---|---|---|
| 2026-12-14T15:11:35Z | 0 s | Boot of `6.0.0-alpha.1.dev.1` (Slot B) after PR #106 sysupgrade deploy (`boot_audit` 12/12 ok, `committed`) |
| 16:06:23Z – 16:06:26Z | 3,291.38 s – 3,293.93 s | Wired uplink drops during overnight outage while `wwan0` (`dpmaif`) traffic rises (`tx` 6249 → 6337); `mtk_soc_eth 15100000.ethernet` logs 32+ read-only `TX poll stood down from the unfetched descriptor` race counters (`0018`/`0019`); zero `NETDEV WATCHDOG` warnings and zero `mtk_tx_reclaim` runs |
| 16:06:26Z | 3,294.466953 s | **WARNING** (CPU 1, `uci` pid 5879, `ovl_release -> kfree(0xffffff8010044ed0)`): `WARNING at free_large_kmalloc+0xac/0xe4`, `page dumped because: Not a kmalloc allocation` (`pfn:0x90044`, `flags:0x0`, `raw[1]=dead0000000019c0`, `index=0x90044000`) |
| 16:06:26Z | 3,294.468608 s | **Oops #1** (1.7 ms later, same `uci` pid 5879, `ovl_open -> __kmalloc_cache_noprof`): `Unable to handle kernel paging request at virtual address 004458d2d6cff9e2` (corrupted `kmalloc-16` freelist `0x474458d2d6cff9da`) |
| 16:06:26Z | 3,294.531787 s | `Kernel panic - not syncing: Oops: Fatal exception`; `Rebooting in 3 seconds..` |
| 16:06:30Z | 0 s | Clean warm reboot (`boot.reason=4`, `mtk-wdt bootstatus=0`) back into Slot B (`committed`); `pstore` preserved `dmesg-ramoops-{0,1}` and `console-ramoops-0` |

## Impact

- One uncommanded reboot ~55 minutes into uptime (~40 s service interruption).
- Slot B remained `committed` and recovered automatically with all 9 `lg6151m-health` checks `ok`.

## Root cause

### 1. Lineage with V5 alpha SLUB crashes (Crash #5)

This panic shares the exact mechanism proven in [2026-12-02: uncommanded reboot on alpha.41 from SLUB corruption during dpmaif TX release](2026-12-02-dpmaif-tx-slub-panic.md) (Crashes #1–#4):

1. An unbalanced `folio_put()` / `put_page()` drops a live SLUB slab folio's `_refcount` (`1 -> 0`) and returns it to the buddy allocator while SLUB still holds it on `kmem_cache_cpu->slab`/`freelist`.
2. Without `CONFIG_DEBUG_VM=y` (nor `init_on_free=1` / `debug_pagealloc=on`), `check_pages_enabled` was `false`, so `__free_pages_prepare()` erased `PGTY_slab` silently without `BUG: Bad page state`.
3. The stolen page (`pfn:0x90044`, physical `0x90044000`) was reallocated as a network `page_pool` DMA page (`raw[1]=dead0000000019c0` with `POISON_POINTER_DELTA`, `index=0x90044000`). When `uci` closed its overlayfs file (`ovl_release -> kfree`), `free_large_kmalloc()` caught the non-slab page; 1.7 ms later `ovl_open` (`kmalloc-16`) dereferenced the overwritten freelist pointer and panicked.
4. **Narrowed suspect set on V6:** V6 replaced V5's userspace daemons and in-tree `mt76` with OpenWrt userspace + `mt76-2026.07.01` (`wed_enable=N`), yet reproduced the exact same failure when wired congestion coincided with `wwan0` traffic. The offending extra `folio_put()` therefore lives in the shared `6.18.44` kernel (`eccci`/`dpmaif`/`ccmni` `RECYCLE` pool / `head_frag==1` SKB release path, or `6.18.44` `mm/`/`net/core/`).

### 2. Audit of `mtk_soc_eth` TX patches (`0016`, `0018`–`0021`)

- **Ruled out as SLUB cause:** V5 Crash #1 (`1795723956`) predated all of `0016`–`0021`, and in Crash #5 `mtk_soc_eth` only emitted read-only `TX poll stood down` telemetry from `0018`/`0019` (no `mtk_tx_reclaim()` execution, no `NETDEV WATCHDOG`, no SKB free).
- **Still required on V6:** V6 runs the same `6.18.44` `mtk_eth_soc` + MT6990 QDMA (`netsys_v1`) via [series.map](../../openwrt/kernel/series.map). Within the first 2.5 minutes after reboot, `mtk_soc_eth` logged 16 real `TX poll stood down` race events, proving the `xmit` vs. `poll` descriptor boundary race of `0018` is active on V6; `0016` (TX IRQ pairing), `0018`–`0020` (in-poll lost-completion reclaim), and `0021` (QDMA `txd2` linked-list `free_count` + `eth0` GSO `thresh` livelock fix) remain essential for wired stability.

## Response

- Pulled and SHA-256 verified `/sys/fs/pstore/{console-ramoops-0,dmesg-ramoops-0,dmesg-ramoops-1}` read-only `(local workstation capture)`.
- Added the live-slab `__folio_put()` diagnostic guard and `CONFIG_DEBUG_VM=y` to capture the exact offending caller stack on any recurrence without crashing.

## Prevention

1. Added `patches/kernel/0022-mm-swap-guard-stray-folio-put-on-slab-folio.patch` (historical diagnostic guard, later retired after PPE0/PPE1 root fix `0022-net-ethernet-mtk_soc_eth-mt6990-quiesce-ppe.patch` landed) (`WARN_ONCE` + `dump_page` + `folio_ref_inc` + early return in `__folio_put()` when `folio_test_slab(folio)` is true), registered in [series.map](../../openwrt/kernel/series.map).
2. Enabled `CONFIG_DEBUG_VM=y` in [config-6.18-hardening.fragment](../../openwrt/target/config-6.18-hardening.fragment) so `check_pages_enabled` is active on boot.
3. Added `patches/kernel/0023-mm-page_alloc-guard-stray-free-on-slab-folio.patch` (historical diagnostic guard registered as `998a`, later retired after PPE0/PPE1 root fix landed) to guard `folio_test_slab(folio)` inside `__free_pages_prepare()` before `page->page_type = UINT_MAX` (Crash #6 addendum below).
4. Enabled `CONFIG_SLUB_DEBUG=y` and `CONFIG_SLUB_DEBUG_ON=y` (`SLAB_CONSISTENCY_CHECKS | SLAB_RED_ZONE | SLAB_POISON | SLAB_STORE_USER`) in [config-6.18-hardening.fragment](../../openwrt/target/config-6.18-hardening.fragment) and synced them in [v6_build_fast.sh](../../openwrt/scripts/v6_build_fast.sh) so the next corruption captures exact `Allocated in ...` and `Freed in ...` stack traces (Crash #7 addendum below).

## Crash #6 Addendum (2026-12-15T03:20Z, `t=34656s`)

- Running the `0022` + `CONFIG_DEBUG_VM=y` diagnostic kernel on Slot B with active 5 GHz Wi-Fi (`phy0.1-ap0`) and `wwan0` traffic, the box hit a second panic at `t=34656.117s` (`lg6151m-wanprob` pid 30844, `copy_process+0x958 -> __vmalloc_node_noprof -> find_vm_area() == NULL -> memcg_charge_kernel_stack(NULL)` at offset `0x2c`), tainted `G O` with **no** `0022` `[W]` warning and **no** `DEBUG_VM` `[B]` `Bad page state`.
- Source audit of `6.18.44` revealed why both probes missed it:
  1. `page_frag_free()` (`mm/page_frag_cache.c`) calls `free_frozen_pages()` directly without going through `__folio_put()` (`0022`), narrowing the primary suspect to `page_frag_free()` / `skb_free_frag()` / `free_frozen_pages()` callers.
  2. In `6.18.44`, `struct slab` stores `slab_cache` at `lru.next` rather than `page->mapping` (which is `NULL` on active per-CPU slabs), and `__free_pages_prepare()` (`mm/page_alloc.c`) clears `page->page_type = UINT_MAX` **before** calling `free_page_is_bad(page)`, letting a live SLUB slab pass `CONFIG_DEBUG_VM=y` silently.
- Pulled `/sys/fs/pstore/{console-ramoops-0,dmesg-ramoops-0,dmesg-ramoops-1}` with SHA-256 verification `(local workstation capture)` and added `0023` to intercept 100% of buddy-free paths before `page_type` is cleared.

## Crash #7 Addendum (2026-12-15T13:46Z, `t=35361s`)

- Running the `0022` + `0023` + `CONFIG_DEBUG_VM=y` diagnostic kernel on Slot A, the box hit a third panic at `t=35361.829s` (~9.82 h uptime; `Comm: lg6151m-led`, `kernfs_fop_open -> __kmalloc_cache_noprof+0x138/0x280`), tainted `G O` with **zero** `0022`/`0023` warnings and **zero** `Bad page state` reports — ruling out stray `free_pages()` on a live slab folio for this crash.
- Register forensics: `x21=0x48` (72 B request), `x0=0x30` (freelist offset 48 B, `kmalloc-96`), `x2=0xab8caf915fd0090a` (`s->random`), `x8=0x9b0a7780df2ff6f5`, faulting on `x8 + 0x30 = 0x000a7780df2ff725`. Decoding `swab64(x8 ^ x2)` yields `0xffffff8011d88630` (`0xffffff8011d88600 + 0x30`), a valid kernel linear-map address, proving that the freelist pointer at `+0x30` of already-freed `kmalloc-96` object `0xffffff8011d88600` was overwritten with `0x0000000000000000` (Use-After-Free, Out-of-Bounds write, or DMA zero-overwrite).
- Pulled `/sys/fs/pstore/{console-ramoops-0,dmesg-ramoops-0,dmesg-ramoops-1}` with SHA-256 verification `(local workstation capture)` and enabled `CONFIG_SLUB_DEBUG=y` + `CONFIG_SLUB_DEBUG_ON=y` (`SLAB_CONSISTENCY_CHECKS | SLAB_RED_ZONE | SLAB_POISON | SLAB_STORE_USER`) to capture the exact `Allocated in ...` and `Freed in ...` stack traces on any recurrence.

## Evidence

- `(local workstation capture)`: `console-ramoops-0`, `dmesg-ramoops-0`, `dmesg-ramoops-1`, `SHA256SUMS` (pulled 2026-12-15 from Slot B `pstore`).
- `(local workstation capture)`: Crash #6 `console-ramoops-0`, `dmesg-ramoops-0`, `dmesg-ramoops-1`, `SHA256SUMS` (pulled 2026-12-15 from Slot B `pstore`, `t=34656s`).
- `(local workstation capture)`: Crash #7 `console-ramoops-0`, `dmesg-ramoops-0`, `dmesg-ramoops-1`, `SHA256SUMS` (pulled 2026-12-15 from Slot A `pstore`, `t=35361s`).
