# Low-DRAM (`0x80000000..0x8001ffff`) SLUB corruption hardware isolation

## Question

Across ten V5/V6 SLUB-related crashes (`#1`–`#10`) plus two `dev5` captures and live `dev12` reproductions, why did `SLUB_RED_INACTIVE` (`0x5a 5a 5a 5a`) bytes repeatedly mutate to `0x5a 0a 50 5a`, and is the root cause in the Linux SLUB/VM/KASAN/TLBI layers or below Linux in the SoC/modem/DRAM path?

## Method

1. **Pre- vs. post-boot verification (`dev12`)**: Ran `/sys/kernel/slab/*/validate` immediately after cold boot (`up 3m`, zero errors) and after workload corruption (`kmem_cache` padding `0xffffff80000128a1..a2` mutated `5a 5a -> 0a 50`).
2. **Low-32 MiB quarantine kernel (`dev13-low32m`)**: Reserved `0x80000000..0x81ffffff` (`32 MiB`) via DTS `reserved-memory` (`diag-low32m@80000000`, non-reusable) without altering SLUB, moving all Linux slabs (`12,000–15,000+`), DMA pools (`dma_pa_range >= 0x84cc9000`), and 16 MiB canary pages above `0x84710000`.
3. **In-kernel monitor (`diag_probe` v8–v11)**: Scanned all kernel slabs, object padding, hardened freepointers, 4,096 canary pages, ARMv8 RAS error banks, and the quarantined `0x80000000..0x807fffff` region using `dc civac` + `dsb sy` cache-invalidating reads and runtime pattern switches (`0x5a`, `0x55`, `0xa5`, `0xaa`, `0xff`, `0x00`, `0x3c`, plus 128 B interleaved `[5a, ff, 00, aa]`).
4. **Workload & subsystem bisection**: Isolated individual stress components (`idle`, `memcheck`, `tlbi_race`, `churn96`, LED sysfs loop, LAN UDP flood, `wwan0` UDP traffic, and `ip link set wwan0 down` / `ifup wwan` A-B-A cycling).

## Evidence

### 1. Classification of historical SLUB crashes (`#1`–`#10`)

- **Lineage A (`#1`–`#4` on V5 `alpha.41`, `#5`–`#6` on V6 `dev.1`)**: Live-SLUB folio theft via unbalanced `folio_put()` / `page_frag_free()` / `free_frozen_pages()` prior to pre-clear guard [`0023-mm-page_alloc-guard-stray-free-on-slab-folio.patch`](../../patches/kernel/0023-mm-page_alloc-guard-stray-free-on-slab-folio.patch) (`998a`) and `CONFIG_DEBUG_VM=y`. Zero occurrences observed after `0023` landed (see [2026-12-02-dpmaif-tx-slub-panic.md](../incidents/2026-12-02-dpmaif-tx-slub-panic.md) and [2026-12-15-v6-slub-folio-theft-panic.md](../incidents/2026-12-15-v6-slub-folio-theft-panic.md)).
- **Lineage B (`#7` at `PA 0x91d88630`, `#8` at `PA 0x918bf408`, `#9` at `PA 0x9190d000`)**: Isolated high-PA freepointer corruptions (`raw = 0x0`, bits `10..18` flip, and `raw = 0x1`) outside `0x80000000..0x8001ffff` without the `5a 0a 50 5a` signature.
- **Lineage C (`dev5`×2 `0x80016fe1`, `Crash #10` `dev12` `0x80015fc1`, `dev12` `validate`/`diag_probe` `0x80003f61`/`3fc1`/`c361`/`10c21`/`128a1`)**: All live-reproduced corruptions fall exclusively inside `0x80000000..0x8001ffff` (first 128 KiB of DRAM).

### 2. Controlled isolation results on `dev13-low32m`

- **Linux allocator isolation**: Across all `dev13-low32m` runs (`dma_pa_range=[0x84cc9000..0xb543b000]`), Linux slabs and high canary pages recorded **`allslab_hits=0`, `objpad_hits=0`, `fp_hits=0`, `corrupt_hits=0`, `ras_hits=0`**. Meanwhile, the untouched `0x80000000..0x8001ffff` window suffered hundreds of hits.
- **Spatial pattern**: Hits occur in 4-entry clusters separated by `0x60` (96 B) inside `0x80000000..0x8001ffff` (`0x80005101/51c1`, `0x80007981/7a41`, `0x80012d81/2e41`, `0x8000d201..d321`, `0x80017401..7521`, `0x80004801..4921`, `0x80008581..86a1`, `0x80012ae1..2ba1`), dynamically shifting base addresses across boots and runs.
- **Data-dependent bit transform (A-B-A verified)**:
  - `0x5a 5a 5a 5a` → `0x5a 0a 50 5a` (`0x5a5a -> 0x500a`, bits `[19:12]` zeroed; `20` and `32` hits)
  - `0x55 55 55 55` → `0x55 05 50 55` (`0x5555 -> 0x5005`, bits `[19:12]` zeroed; `22` hits)
  - `0xa5`, `0xaa`, `0xff`, `0x00`, `0x3c` → **`0` hits** under identical 10 s–12 s traffic bursts, including simultaneous 128 B interleaved `[5a, ff, 00, aa]` tests at `0x80008580..86a0` where only `0x5a` mutated.
- **Subsystem gate (A-B-A verified)**:
  - Idle, `memcheck` (256 MB), `tlbi_race`, `churn96`, LED loop, and LAN UDP floods with `wwan0` down produced **`0` hits**.
  - Active `wwan0` (`dpmaif` / `MD1`) traffic triggered hits every ~2 s (continuing ~5 s after TX stopped, then ceasing); bringing `wwan0` back with `ifup wwan` immediately restored hits (`12+4` hits at `0x80008581..86a1`).

## Conclusion

The active, reproducible SLUB corruption on `dev12` (`5a 0a 50 5a`) is **not** a Linux SLUB, KASAN, TLBI, or kernel allocator bug. Something in the **WWAN / Modem / DPMAIF / MEDMCU / EMI hardware or co-processor path** alters 32-bit words whose byte content matches `0x5_5_5_5_` (`0x5a`, `0x55`) by zeroing bits `[19:12]` in 4 × 96 B (`0x60`) clusters inside physical `0x80000000..0x8001ffff` whenever `wwan0` is active. Quarantining `0x80000000..0x81ffffff` (`dev13-low32m`) completely protects Linux SLUB and DMA allocations (`0` slab hits).

## Open items

1. Audit SoC/Modem/MEDMCU/DPMAIF/EMI-MPU registers, `mblock` layout, and stock boot DTB to determine whether the stray `0x80000000..0x8001ffff` corruption can be eliminated at its SoC/Modem source rather than only worked around via DTS reservation.
2. Add a small `no-map` DTS reservation covering `0x80000000..0x801fffff` (2 MiB) if no SoC/Modem-side register/configuration root fix is feasible.
