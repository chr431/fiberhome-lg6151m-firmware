# LAN/ETH TX stall and modem downlink stall (recovered in g21; the TX stall's lost completion is still sought - 0018 to 0020)

> **Summary.** Two recurring data-plane stalls observed on `alpha.39`/`alpha.40`
> (g19) — wired Ethernet TX queue hangs on `eth0`/`eth1` and cellular downlink
> stalls on `wwan0` — were traced to distinct driver bugs in `mtk_eth_soc.c`
> and `ccci_hif_dpmaif.c`, fixed in patches
> [0016](../../patches/kernel/0016-net-ethernet-mtk_soc_eth-mt6990-tx-irq-and-timeout-recovery.patch)
> and
> [0017](../../patches/kernel/0017-ccci-dpmaif-fix-med-dl-ipi-wakeup-race-and-watchdog.patch),
> built as generation `g21` (`5.0.0-alpha.41.dev.2`), and verified on the box.
> For the TX stall g21 is the recovery, not the cause: the watchdog restarts
> the DMA of both ports, which bounces the link with nothing wrong with it.
> Section 4 is the cause as read on 2026-12-01 and what the box said of it
> the same day: the MT6990 completion loop does step onto the one descriptor
> the engine has not fetched - in a quarter of the frames, under a flood -
> and that step alone is not the lost completion, which is still not
> reproduced. Patches [0018](../../patches/kernel/0018-net-ethernet-mtk_soc_eth-mt6990-tx-poll-edge-and-reclaim.patch) to
> [0020](../../patches/kernel/0020-net-ethernet-mtk_soc_eth-mt6990-tx-reclaim-runs-in-the-poll.patch) are on the box as
> `5.0.0-alpha.41.dev.10` (`g25`): the step is stopped, the poll looks for
> the loss itself, and the reclaim runs in the poll - proved there with a
> completion lost on purpose (section 4.6). The cause of the box's own
> losses is still not seen.
> Raw evidence: (local workstation capture),
> (local workstation capture),
> (local workstation capture),
> (local workstation capture),
> (local workstation capture),
> (local workstation capture).

## 1. LAN/ETH TX stall (`mtk_eth_soc.c`)

### Observed signature

Three separate occurrences (`eth0` on 2026-11-28, `eth1` on 2026-11-28, `eth0`
on 2026-11-29) showed identical state:

- `NETDEV WATCHDOG: transmit queue N timed out` repeating every 5 s while the
  other port on the shared QDMA ring kept transmitting normally;
- `MT6990 TX state: free=2045 size=2048 thresh=17 ... ctx==dtx crx==drx int=0x0 mask=0x10000000`
  (initial `free_count` is `2048 - 2 = 2046`, so exactly 1 descriptor was
  unreclaimed);
- On 2026-11-29, sysfs read while stopped showed
  `tx-0/byte_queue_limits/inflight = 54`, `limit = 0`, `tx_packets` frozen.
  With DQL `limit = 0`, one unreclaimed 54-byte frame holds
  `__QUEUE_STATE_STACK_XOFF` permanently;
- Only a full DMA stop/restart (`ip link set eth1 down; eth0 down; eth0 up; eth1 up`)
  recovered the port.

### Root causes

1. **No recovery path in `mtk_tx_timeout()`:** `mtk_tx_timeout()` returned early
   unless `mtk_hw_reset_check()` saw an `MTK_INT_STATUS2` fault bit. None of
   those bits are set in this stall, so `eth->pending_work` was never scheduled.
   Waking the netdev queue or scheduling TX NAPI alone cannot recover when
   `ctx == dtx && crx == drx` and DQL holds `inflight > limit`.
2. **Unpaired GIC TX IRQ disable in `mtk_handle_irq_tx()`:** `disable_irq_nosync(irq)`
   ran before `napi_schedule_prep(&eth->tx_napi)`, while `enable_irq()` runs only
   inside `mtk_napi_tx()`'s `napi_complete_done()` path. Any re-entry while NAPI
   was already scheduled unbalanced the IRQ disable depth.
3. **Unsafe reset path in `mtk_pending_work()` on MT6990:** The generic path
   dumps WDMA/PPE registers and invokes `mtk_hw_warm_reset()` (`ETHSYS_RSTCTRL`),
   which is untested on MT6990 and unnecessary to clear QDMA/DQL state.

### Fix (`0016`)

Scoped strictly to `MTK_SOC_MT6990`:

- Move `disable_irq_nosync(irq)` inside `if (likely(napi_schedule_prep(&eth->tx_napi)))`
  for 1:1 pairing with `enable_irq()`.
- In `mtk_tx_timeout()`, log queue/DQL/`MTK_INT_STATUS2` state; if HW pointers
  still show unpolled work (`ctx != dtx || crx != drx`), schedule one balanced
  TX NAPI poll; otherwise fall through to `schedule_work(&eth->pending_work)`.
- In `mtk_pending_work()`, run the proven clean DMA stop/restart cycle
  (`mtk_stop()` on all running netdevs, 15 ms pause, `mtk_open()` on all),
  which calls `mtk_dma_free()` -> `netdev_tx_reset_subqueue()` + `mtk_tx_clean()`
  while preserving `IFF_UP`, IP addresses, routes and bridge membership.

## 2. Modem downlink stall (`ccci_hif_dpmaif.c`)

### Observed signature

On 2026-11-28 ((local workstation capture)), `wwan0` froze at
13,471 RX packets while TX continued advancing (15,718 -> 18,017), with 0 RX
errors/drops and `MT6990 DL q0: pit rd/wr/rel=5144/5144/5144` repeating every
10 s. (Patch [0006](../../patches/kernel/0006-ccci-dpmaif-recycle-med-hnat-info.patch)
was already present and HNAT recycling had passed the 5,780-entry ring ceiling.)

### Root causes

1. **IPI lost-wakeup race:** In `dpmaif_rxq0_tasklet()` and `dpmaif_rxq0_work()`,
   the consumer read `should_ipi_re_process == 0` *before* clearing
   `ipi_processing = 0`. A `med_rx_isr()` -> `dpmaif_ipi_rx_request()` landing in
   that window saw `ipi_processing == 1`, set `should_ipi_re_process = 1`, and
   returned without scheduling the tasklet.
2. **`ipi_processing` leak on early return:** When `rxq->que_started != true`
   (or on `ERROR_STOP`), the tasklet/work returned without clearing
   `ipi_processing`, causing every subsequent MEDHW DL IRQ to be absorbed.
3. **Blind 10 s monitor:** `dpmaif_traffic_monitor_func()` printed only the
   software-cached `rxq->pit_wr_idx` (updated only inside `dpmaifq_poll_med_rx_pit()`),
   so a stalled tasklet hid unread hardware PIT descriptors behind equal
   `rd/wr/rel` numbers.

### Fix (`0017`)

- Use `atomic_cmpxchg()` with a Dekker barrier re-check in
  `dpmaif_ipi_rx_request()` and `atomic_xchg()` / `atomic_cmpxchg()` in
  `dpmaif_rxq0_tasklet()` and `dpmaif_rxq0_work()`, keeping `rx_wakelock`
  balanced across re-schedules.
- Clear `should_ipi_re_process` and `ipi_processing` and relax `rx_wakelock` on
  both `que_started != true` and `ERROR_STOP` paths.
- In `dpmaif_traffic_monitor_func()`, read the live hardware write index via
  `drv_dpmaif_dl_get_med_wridx(0)`, print `hw_wr=%u`, and kick
  `dpmaif_ipi_rx_request(0, NULL, 0)` if unread PIT entries sit idle in hardware.

## 3. On-device verification (2026-11-29, `g21` / `5.0.0-alpha.41.dev.2`)

Deployed via the update chain (`out/update-5.0.0-alpha.41.dev.2.v5u`, 89,344,000 B):

- **Identity & integrity:** `5.0.0-alpha.41.dev.2` (`git 5fdd8cc`, `dirty: false`,
  `#1 SMP 2026-11-29T05:31:58Z`), `p25` `ff3ff1e6...`, `p26` prefix `71232260...`,
  `p39` `f0755929...` unchanged, `bootctrl` `0f000100000e00010000`, floor
  committed to `5.0.0-alpha.41.dev.2`, health `46 ok / 0 down / 0 unknown`.
- **LAN TX stress (`lan-tx-stress.txt`):** 50 MiB streamed out of `eth0` in
  3.18 s (39,092 TX packets, 0 errors, 0 drops, DQL `inflight=0`, `limit=18888`,
  zero `NETDEV WATCHDOG` or unbalanced IRQ warnings).
- **Modem DL stress (`modem-dl-verify.txt`, `modem-dl-burst.txt`):** 7.26 MB /
  5,975 RX packets over `wwan0` plus 700/700 rapid ICMP burst (50 pkt/s, 0%
  loss, 29.5–223.1 ms), PIT ring wrapped cleanly (`10548 -> 608`) with live
  `hw_wr` matching `pit rd/wr/rel` and 0 RX errors/drops.

## 4. Where the lost completion comes from (2026-12-01: read, then measured)

Read from the g21 tree (`/root/v5/kernel/g21`, the base plus patches 0001 to
0017), with the three stalls' dumps and the box read only. Nothing was
written to the box that night, and no stall was reproduced. Evidence
(local workstation capture) (`README.md`).

### 4.1 What the registers say

In every one of the sixteen dumps of the stall of 2026-11-29
((local workstation capture)): `ctx == dtx`, `crx == drx`,
`int=0x0`, `mask=0x10000000`, `free=2045`, and `next` (the software's
`next_free`) equal to `ctx`. Two pointer families, in the driver's terms:

| register | who writes it | what it names |
|---|---|---|
| `ctx_ptr` | the xmit path: `state.txd->txd2` | the descriptor after the last one queued - exclusive |
| `dtx_ptr` | the engine | the first descriptor not fetched yet - exclusive: at rest it equals `ctx` |
| `crx_ptr` | the poll: `cpu`, the last descriptor freed - inclusive |
| `drx_ptr` | the engine | the last descriptor released - inclusive: at rest it equals `crx` |

The stalled state so reads: the engine has fetched everything queued
(`dtx == ctx`), released everything it fetched that it will release
(`drx == crx`), and nothing is pending for it (`int=0x0`); the software has
freed everything released. Yet DQL holds one 54-byte frame in flight on the
stuck queue - a TCP ACK - and the ring is one descriptor short.

### 4.2 The chain

1. `netdev_tx_sent_queue()` counted the frame, and its completion never
   came: `dql_completed()` was never called for it.
2. `dql_completed()` raises the limit only when the queue is starved - no
   longer in progress, or everything queued before the last round completed.
   With a frame that never completes, in progress is never zero: every later
   completion takes the decrease branch, and once `slack_hold_time` has
   passed the limit is cut by the lowest slack found. A few rounds take it
   from 47 704 (the reading of that night) to under 54, the next to 0.
3. `netdev_tx_sent_queue()` stops the queue (`STACK_XOFF`) whenever
   `dql_avail() < 0` - with the limit at 0 and 54 bytes that never leave,
   after every send. `netdev_tx_completed_queue()` clears the bit only when
   `dql_avail() >= 0`, which is never again. Five seconds on, the watchdog.
4. `mtk_poll_tx()`'s own `mtk_wake_queue()` clears the driver's stop bit
   only; the stack's stays.

### 4.3 The poll's last step

`mtk_poll_tx_qdma()` on MT6990, as g21 carries it (lines 2840 to 2882):

```c
	cpu = ring->last_free_ptr;             /* the last descriptor freed */
	dma = mtk_r32(eth, reg_map->qdma.dtx_ptr);
	desc = mtk_qdma_phys_to_virt(ring, cpu);
	while ((cpu != dma) && budget) {
		next_cpu = desc->txd2 & ~mask;    /* the descriptor after the anchor */
		if ((desc->txd3 & TX_DMA_OWNER_CPU) == 0)     /* the anchor's DDONE */
			break;
		desc = mtk_qdma_phys_to_virt(ring, next_cpu);
		tx_buf = mtk_desc_to_tx_buf(ring, desc, ...);
		if (!tx_buf->data)
			break;
		/* free tx_buf; ring->last_free = desc; free_count++; */
		cpu = next_cpu;
	}
```

The anchor is inclusive and `dma` is exclusive, and the condition compares
the two: the last iteration runs with the anchor at `dtx - 1` and frees the
descriptor **at `dtx`**, the one the engine has not fetched. Only that
descriptor having no buffer stops it there - and a free descriptor has none,
so at rest the loop takes that one step and breaks on the NULL every time.

A descriptor the xmit path is filling has one. `mtk_tx_map_info()` writes
the descriptor (owner: the engine) and then `tx_buf->data =
MTK_DMA_DUMMY_DESC`; `mtk_tx_map()` ends with `state.tx_buf->data = skb`,
`netdev_tx_sent_queue()`, `atomic_sub()` and the `ctx_ptr` write. The two
netdevs share the ring under `eth->page_lock`, which the poll does not take;
both Ethernet interrupts are on CPU0 (`/proc/interrupts`: GIC 432 and 440,
every count in the first column), so the poll runs on CPU0 and an xmit in
another CPU's process context interleaves with it. When the poll's last step
lands on that descriptor after its buffer is set and before the `ctx_ptr`
write, the poll frees it: it unmaps it, clears the buffer, returns the
descriptor to the count and moves the release pointer onto it. The xmit path
goes on: it attaches its skb to a descriptor behind the release pointer,
counts it, and tells the engine. The engine takes it and releases it - `crx
== drx` for good, as the dumps read - and no poll ever visits it again.

Why the g21 stress test did not find it: 50 MiB of TCP left `eth0` with its
xmit in the same softirq context as the poll on CPU0, serialized with it.

### 4.4 What the box said (2026-12-01, the next morning)

The test below was run on the bench with the operator present
((local workstation capture)). Two readings, and neither
is what 4.3 promised.

1. **The step is common.** On `g22` the guard stood down 262,144 times in
   1,037,769 frames of the single-sender flood: in ten seconds the walk's
   last step met a buffer at `dtx_ptr` in a quarter of the frames or more.
   (A paced flood, 7,400 frames a second, met none: with 135 µs between
   frames the polls run in the gaps.)
2. **The stall did not follow.** On `g21`, the same floods sent 33 million
   frames without one watchdog, and DQL's `inflight` was back at zero after
   each of them: one sender for 10 s (1.03 M frames) and for 180 s (19.4
   M); three senders at once (2.0 M - 45 % of their sends were refused by a
   stopped queue, which locks their fills to the polls' wake-ups); three
   paced senders (0.66 M); one sender with its period swept from 9.7 to 58
   µs a frame (11 M). A step that lands on the descriptor a quarter of the
   time and never orphans a buffer is not, by itself, the loss.
3. **The count says the same.** All three stalls read `free=2045`: the
   orphan's descriptor was taken off the count by the xmit path and never
   put back. A buffer freed while it is being filled (4.3) leaves the
   count whole - the poll returns the descriptor before the xmit path
   takes it again, 2046 - so the stalls are not that one step alone. (The
   one to forty-four descriptors between `crx` and `ctx` in six of the
   sixteen dumps of 2026-11-29 are the other port's frames in flight,
   `next` and `last` keeping the same distance: not a disorder.)

From the machine code of the g21 build, for what it settles:
`mtk_start_xmit()` calls `mtk_tx_map_info()` out of line at both of its
sites, so the `MTK_DMA_DUMMY_DESC` store of 4.3 is in the callee and is
not folded away. Ruled out on the bench: `devmem` reads of the QDMA
pointers return zero for every register, the enabled bits included, so
the engine's timing was not read from outside the driver.

What is not known, then, is which meetings lose a completion, and what
else the loop does to the ring's bookkeeping. A flood cannot say. It takes
the ring's own word at the moment a completion is lost, not five seconds
later at the watchdog.

### 4.5 What the three kinds said (`dev.9`, `g24`)

The guard's three counts, read after each flood (`round.sh`, 14:38
local; each figure is the highest power of two its line had reached):

| stage | frames | meetings | committed | being filled | anchor in flight |
|---|---:|---:|---:|---:|---:|
| boot and two minutes of the box's own traffic | - | 64 | 32 | 2 | 16 |
| one sender, 10 s | 1,043,720 | 32,768 | 32,768 | 2 | 16 |
| one sender, its period swept from 9.7 to 58 µs, 6 s each | 2,067,407 | 131,072 | 131,072 | 2 | 8,192 |
| three senders, 10 s | 2,034,108 | 131,072 | 131,072 | 2 | 8,192 |

No watchdog, no lost completion, `inflight=0` after.

So the walk's last step, taken 262,144 times in 1,037,769 frames on
`g22`, meets almost always a buffer the xmit path has committed - freed
early, with its completion counted, harmless - and sometimes a release
anchor still in flight, where it breaks. The meeting 4.3 names, a
descriptor being filled, was met twice in the box's own traffic at boot
and not once in five million flood frames; and the guard reads
`ctx_ptr` first (an MMIO read, about a microsecond) and the buffer after
it, so what it can still see being filled is a long build - a frame of
several descriptors, whose skb stands at the last one and is completed
there. Harmless too. The step is common, and none of its three meetings
is the loss.

### 4.6 The reclaim, and what the fault injection found

`tx_orphan_once` (`/sys/module/mtk_eth/parameters/tx_orphan_once`,
0600; the module is `mtk_eth`) loses one completion on purpose: 1
leaves the buffer attached behind the release anchor, 2 drops it with no
pointer left.

1. **`dev.9` (`g24`: 0018 and 0019), 14:42 local, mode 1.** The detector
   found it within a second - `54 byte(s) in flight by the stack's
   count, and no buffer left between the release anchor and the
   allocation pointer: a completion was lost`, with the ring as it stood
   - and scheduled the reclaim, then a work item. The work item's
   `napi_disable()` took the box down: it waits with the NAPI marked
   disabled, the poll completing re-arms the interrupt source and the
   line, the next completion's interrupt finds `napi_schedule_prep()`
   refused, and the handler returns without acknowledging or masking it
   - a storm on CPU0 that keeps the poll from ever running again, until
   the MT6990 hang detector panics, 27 s later (`pstore
   dmesg-ramoops-0`). `mtk_stop()` is safe because it stops the engine
   first; the reclaim could not.
2. **`dev.10` (`g25`, with 0020: the reclaim runs in the poll itself),
   15:15 local, mode 1.** Detected 10 ms after the injection (`1 behind
   the anchor`); in the same pass the reclaim returned the orphan - `1
   returned early ... completed` - and made the count say what the ring
   says (2046). No watchdog, no link bounce, TX never stopped (a slow
   probe saw the port's `tx_packets` advance every second),
   `inflight=0`.
3. **`dev.10`, 15:16 local, mode 2.** Nothing to return. The reclaim
   passed four times while the flood kept the queue's frames in the ring
   - it does not start a count again while the queue holds a buffer -
   and in a gap between frames, five seconds on: `eth0 tx-0 counts 54
   byte(s) in flight and holds no buffer in the ring: its count is
   started again`. `inflight=0`, the limit back from its reset value to
   6,912 within seconds, no watchdog, the box not rebooted.

Both runs under the device lock, with a safety net that would have
applied the old repair (one down/up of both ports) had `tx_packets`
stood still for six seconds; it was not needed.

### 4.7 Patches 0018 (`g22`), 0019 and 0020 (`g25`, `5.0.0-alpha.41.dev.10`)

1. **The loop stops before the descriptor at `dtx_ptr`** (0018) - `if
   (next_cpu == dma) break;` - with the SDK's anchor order and DDONE rule
   unchanged for everything before it.
2. **The guard counts what it met** (0019), in the three kinds of 4.5.
3. **The poll looks for the loss itself** (0019). At most once a jiffy,
   with the pass's completions counted and the xmit path locked out: a
   queue the stack counts bytes for, and no buffer left between the
   release anchor and the allocation pointer, is a completion no poll
   will ever deliver. It is logged - the queues, every buffer and where
   it stands, the four pointers.
4. **The reclaim runs in that pass** (0018, 0019, 0020): in the poll,
   where the ring has no other software user and no interrupt is
   touched, with `page_lock` held - what the engine released and no poll
   took is completed, the buffers behind the release pointer, the
   anchor's own included, are returned, and the free count says what the
   ring says. Then, under the xmit path's lock order (the queue's lock,
   then the page lock), the count of a queue that still holds bytes with
   no buffer of its own anywhere in the ring is started again. The
   transmit timeout asks for the same with the state bit and, if no poll
   is coming, one more; the DMA restart of both ports stays as the last
   resort, for a queue still stopped after it.
5. **`tx_orphan_once`** (0019): the test of 3 and 4 from the box's own
   shell.

`5.0.0-alpha.41.dev.9` (`g24`: 0018 and 0019 before 0020) was on the box
for half an hour and carried the storm of 4.6.

### 4.8 The test, and what is left

`txflood` (`txflood.c`, sha256 `7601496f...`; `txflood2` adds `--spin
N`, a busy loop after each frame) sends 54-byte frames out of one port
from one chosen CPU through a packet socket. What it showed is 4.4 and
4.5; what the injection showed is 4.6. On the box now:
`5.0.0-alpha.41.dev.10`. What is left to see is the detector's line in
the box's own traffic, with the ring as it was at that moment - the
cause the floods could not give - or its silence over the days that
produced three stalls before.

**Still open**: the loss itself, as 4.4 says; the first occurrence of
2026-11-28, whose first minutes are not on record; and the mid-run
carrier loss of row 18 in
[hardware-driver-gaps](../archive/reference/hardware-driver-gaps.md), which is a
different failure.
