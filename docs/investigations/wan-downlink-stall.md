# The 5G downlink stalls after ~5.7k packets

> **Symptom.** The bearer transmits forever and stops receiving after a fixed
> amount of traffic. Every boot showed the same shape: `wwan0` rx frozen at
> roughly 5.7k packets, tx still advancing, the dpmaif DL descriptor ring empty
> and fully released (`pit rd/wr/rel` equal), and only a reboot brought the
> downlink back.

## Resolution (2026-11-11)

**Root cause.** The MT6990 downlink runs through the MEDMCU (the AP-side
SCP/RV33 data path). For every downlink frame it leaves one HNAT flow record in
the host ring `HNAT_INFO_HOST` (MEDHW `DST_RB0`, 46,240 B = 5,780 records) and
expects the host to return it with a `MEDHW_SSR1_DST_RB0_DEC` write. Who
returns it depends on the build: the PPE hook (HW NAT), or
`ccmni_set_ppe_rx_info()` (flow offload), or `ccmni_recycle_med_hnat_info()`
(MEDMCU). This image sets `CONFIG_HW_NAT=y` but ships no MediaTek HW NAT
module, so `ppe_hook_rx_modem` stays NULL;
[0004](../../patches/kernel/0004-ccci-dpmaif-deliver-without-ppe.patch) made the
driver deliver those frames itself, which fixed "transmits and never receives",
but **nothing returned the HNAT record**. The ring filled after ~5.7k frames and
the MEDMCU, having nowhere to write the next flow record, stopped producing
downlink data altogether.

**Fix.**
[0006](../../patches/kernel/0006-ccci-dpmaif-recycle-med-hnat-info.patch)
recycles the record on both paths that skip the PPE - delivery and drop - when
no hook is registered. With a PPE hook present nothing changes.

**Verification** (kernel `6.18.44-v5 #21`, p25 = `sha256 8a74def5…2043`, raw
data in (local workstation capture)):

- five PC downloads through the device's NAT, 12.6-14.0 MB each, all HTTP 200;
- `wwan0` rx **91,164,989 B / 73,303 packets**, rx errors 0, rx_drop 0 - the old
  ceiling was 5,749 packets;
- `ping 8.8.8.8` from the device still replies, dmesg has no `recycle fail`,
  `mismatch`, `BID out of range` or `rx alloc fail` line;
- the MEDMCU's own log now reads `hnat_info_host med_w:3943 r:3942` - the reader
  keeps up. On the stalled boots it read `hnat_info_host(med_w:5749 r:0)`.

## What is ruled out

- Not the carrier: the gateway, the operator DNS and 8.8.8.8 all fail together,
  and a fresh dial on a fresh boot works.
- Not the LAN or WiFi: the bridge forwards, DHCP leases are alive, the APs stay
  up across the stall.
- Not the delivery patch alone: [0004](../../patches/kernel/0004-ccci-dpmaif-deliver-without-ppe.patch)
  only flips `ppe_result = 1` when no PPE hook exists; it does not touch PIT or
  BAT bookkeeping - and it left the HNAT record unconsumed, which was the defect.

## The two paths that can stop the downlink

`dpmaif_send_med_skb_to_net()` ends with the only code that returns a buffer to
the modem:

```
END:
    cur_skb->skb = NULL;
    ret = dpmaif_alloc_med_rx_buf(...);       /* new skb for this slot */
    if (ret < 0) return ret;                  /* no recycle on failure */
    if (drv_dpamif_med_bat_recycle_cmd(false, skb_idx, 1) < 0)
        return DATA_CHECK_FAIL;               /* no recycle on failure */
```

Two earlier `return`s skip that block entirely:

1. `ccci_skb_to_list(&rxq->skb_list, new_skb)` fails (queue full / thread not
   draining) - the skb is not queued **and** its BAT entry is never recycled;
2. `dpmaif_alloc_med_rx_buf()` returns `LOW_MEMORY_SKB` - the slot is not
   refilled and the modem never gets the entry back.

## Measured on a stalled device (2026-11-11, alpha.16.dev.1, kernel #20)

Three reproductions, each after a fresh boot: a 6.3 MB, a 6.5 MB and a 7.1 MB
download stop the downlink at **rx 5748-5749** packets. The byte totals differ;
the packet count does not. The count was per boot, not per bearer.

| observation | value while stalled | meaning |
|---|---|---|
| `wwan0` rx / tx | rx frozen, tx still advances | the bearer and the uplink are alive |
| `ping` bearer gateway / 8.8.8.8 | 100% loss | no downlink anywhere, LAN side healthy |
| MIPC `--query cells` | serving N41, PCI 838, RSRP -88, 60 MHz | modem registered, radio fine |
| `mipc_wan_cli --once` | `md1:4`, netd port open | modem control plane alive |
| `MEDHW_SSR1_DST_RB1_WIDX` (0x15b380d0) | 0x256 = 598 = 2 x 5749 mod 10900 | producer index frozen at what the host had consumed |
| `FIFO2_PATH_STS` (0x15b14038) | 0x1675 = 5749 | one BAT recycle per packet, all consumed |
| dmesg `MT6990 DL q0: pit rd/wr/rel` | 598/598/598 | ring empty and fully released |
| PIT NAT memory at `0x9ff14480` | unchanged over 10 s | the producer writes nothing new |
| MEDMCU log | `hnat_info_host(med_w:5749 r:0)` | the one ring that never moved |
| `/proc/stat` | CPUs idle, no softirq spin | no driver spin, no error log anywhere |

The host did all of its work: every descriptor the producer wrote was read, every
BAT entry handed back, every PIT entry released. The one counter that stayed at
zero - `hnat_info_host` read index - was the defect.

## Recovery paths measured before the fix

- **Soft reboot** restored the downlink.
- **A fresh data call did not.** `v5modem-up.sh` on a stalled boot reached
  `md1:4`, deactivated the call and dialled a new one (`ccmni2`
  `10.35.225.72/28`) - the new bearer received nothing either.
- **Modem TRM** (`echo ccci_trm > /sys/kernel/ccci/mdsys1/control`): the modem
  restarted but stayed at `md1:2`, and there was no bearer afterwards.
- **MEDMCU reset** (`echo '666 1 1' > /sys/devices/virtual/misc/medmcu/scp_reset`):
  the SCP restarted, but the dpmaif rings were not re-armed and the downlink
  stayed dead.

## What remains

- The stall was a build-configuration mismatch, not a hardware limit: an image
  with a real PPE/HW NAT module never takes this path. If HW NAT is ever
  packaged, the recycle stays correct (it only runs when the hook is NULL).
- A long soak (24 h, mixed traffic) is still open and belongs to checklist row
  55 (Modem: 24h stability); the measurement above covers 91 MB in one run.
- The re-dial path still needs the two fixes recorded in
  (local workstation capture) (rename target and an rx-progress
  check) before a watchdog may call it.
