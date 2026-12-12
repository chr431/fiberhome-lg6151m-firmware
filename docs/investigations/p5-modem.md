# P5 Modem: CCCI, CCMNI and MIPC control-plane skeleton

## Question

Can V5 own the modem control plane without vendor user-space code, and what is
the smallest verified set of facts (CCCI state, ttyCMIPC ports, MIPC framing,
ccmni data interface) that a V5 daemon can rely on? Secondary question: which
of the three modem bootstrap daemons must stay quarantined.

## Method

0. The C code in this tree is host tested: `tests/unit/c/run_libmipc_tests.sh`
   compiles and runs the three test binaries with a Linux compiler; on the Windows
   host the unittest wrapper runs that runner inside WSL, so the same vectors are
   exercised there.
1. Host-only static analysis, no device writes. Every claim below is tagged
   `verified` (observed twice, from independent sources), `observed`
   (single source, reproducible) or `unverified`.
2. Sources used:
   - vendor `libmipc_msg.so` (aarch64 ELF) disassembled with
     `aarch64-linux-gnu-objdump`; the port table was recovered by resolving
     `.rela.dyn` R_AARCH64_RELATIVE entries over the `.data` table.
   - vendor client `mipc_wan_cli` and the `ccci_*` binaries inspected for
     linkage and command surface only.
   - the V4 gateway client `mipc_cellular` (in the V4 public tree), which was
     reverse engineered and verified against live modem traffic in V4.
   - the V5 kernel image and `System.map` built for `6.18.44-v5`.
   - V4 init scripts that drive the data call (`ccmni_up.sh`,
     `mipc_wan.init`, `mtk_wan_mipc.sh`).
3. Raw evidence, including the full disassembly notes and the resolved port
   table, is kept outside git under (local workstation capture).

### Reproduction of the static evidence

The vendor MIPC library is an aarch64 ELF that exists only in the V4 analysis
tree, never in this repository. Two commands reproduce the header findings:

- `aarch64-linux-gnu-objdump -d --start-address=0x3854 --stop-address=0x3954 libmipc_msg.so`
  shows `mipc_msg_init` and `mipc_msg_init_with_txid` building the 16-byte
  header: magic `0x1984` + `0x2454` shifted into place, `type` stored as a
  byte at offset 8, `msgid` as a halfword at 10, `txid` at 12, and a zero
  `len` at 14.
- the port table lives in `.data` at `0x20030` as 16-byte
  `{name, device}` pairs resolved through `.rela.dyn`
  (`R_AARCH64_RELATIVE`). A small resolver script that reads
  `.rela.dyn`, follows the addends into `.rodata` and prints the pairs
  reproduces the 21-row table in E3 exactly; the helper is kept with the raw
  evidence outside git.

`mipc_msg_serialize` is at `0x4094` and allocates `16 + payload`, which is
what rules out a checksum: no other bytes are emitted.

## Evidence

### E1. MIPC frame header (verified)

16-byte header, little endian, no CRC and no trailer:

| Offset | Width | Field | Observed value |
|---|---:|---|---|
| 0 | 4 | magic | `0x24541984` (wire bytes `84 19 54 24`) |
| 4 | 4 | seq | 0 in every captured frame; reserved |
| 8 | 1 | type | `0x10` for request/response traffic |
| 9 | 1 | reserved | 0 |
| 10 | 2 | msgid | message id; response is request + 1 |
| 12 | 2 | txid | transaction id; `0xffff` for asynchronous traffic |
| 14 | 2 | len | payload length |
| 16 | n | payload | TLV stream |

Two independent sources agree: the vendor `mipc_msg_init` and
`mipc_msg_init_with_txid` constructors, and the V4 `mipc_cellular` client
that was validated against live traffic in both directions.
`mipc_msg_serialize` allocates `16 + len`, copies the header, then the
payload, and returns that length: nothing else is added, so **MIPC has no
integrity field of its own**. The kernel CCCI transport is the integrity
boundary.

Message id bit 14 (`0x4000`) marks asynchronous traffic; such a message is
sent with `txid = 0xffff`. This is inferred from the constructor (a `tbz` on
bit 14 switches the txid to `0xffff`) and is consistent with the observed
`0x0409` network scan, whose result arrives asynchronously.

### E2. TLV encoding (verified)

`u16 tag, u16 len, value`, and each record is padded so that its total size is
a multiple of 8 bytes: `record = (4 + len + 7) & ~7`. A result TLV with tag
`0x0000` and a 4-byte value carries the vendor status code, 0 meaning
success.

### E3. Port registry (verified)

The port is **not** in the frame: it is the `/dev/ttyCMIPC<N>` node the client
opens, with single-opener semantics (a second opener gets EBUSY). The vendor
library maps a client name to a device node with a 21-entry table; an
unregistered name sleeps 30 seconds and falls back to `/dev/ttyCMIPC0`.

| Client name | Device | Port |
|---|---|---:|
| system | /dev/ttyCMIPC1 | 1 |
| atcid | /dev/ttyCMIPC2 | 2 |
| atci | /dev/ttyCMIPC2 | 2 |
| netagent | /dev/ttyCMIPC3 | 3 |
| mtk_agpsd | /dev/ttyCMIPC4 | 4 |
| meta_tst | /dev/ttyCMIPC4 | 4 |
| wwan | /dev/ttyCMIPC5 | 5 |
| mipc_wan_cli | /dev/ttyCMIPC6 | 6 |
| led_ctrld | /dev/ttyCMIPC7 | 7 |
| dipcd | /dev/ttyCMIPC8 | 8 |
| ratswitchd | /dev/ttyCMIPC8 | 8 |
| ipfilter | /dev/ttyCMIPC9 | 9 |
| thermal_core | /dev/ttyCMIPC9 | 9 |
| mdlog_md_version | /dev/ttyCMIPC9 | 9 |
| mcf_cmd | /dev/ttyCMIPC9 | 9 |
| lppe_service | /dev/ttyCMIPC9 | 9 |
| mnld | /dev/ttyCMIPC9 | 9 |
| telephony | /dev/ttyCMIPC10 | 10 |
| netd | /dev/ttyCMIPC11 | 11 |
| voice_server | /dev/ttyCMIPC12 | 12 |
| sub_monitor | /dev/ttyCMIPC13 | 13 |

Ports 0 and 14 are not in the table. Port 0 is the documented fallback; port 14
exists in the kernel node set and was probed last by the V4 client. The V4
client measured free-port probe order `11, 12, 8, 7, 6, 5, 4, 3, 0, 14, 13`.

### E4. Modem readiness gate (verified on the vendor side)

The vendor library treats the modem as usable only when `/sys/kernel/ccci/boot`
starts with `md1:4` and `/dev/ttyCMIPC0` exists; otherwise it sleeps one
second and retries forever. The V5 daemon adopts the same gate but reports the
state instead of blocking silently.

### E5. Message ids in use (observed)

Recovered from the V4 client header comments, which record live verification:

| Request | Response | Purpose |
|---|---|---|
| `0x0423` | `0x0424` | serving cell and neighbour list; TLV `0x010a` count, `0x810b` / `0x010b` array, 0xB8-byte records |
| `0x044f` | `0x0450` | band info, TLV `0x0109` (CQI, band, ARFCN, bandwidth text) |
| `0x0433` | `0x0434` | band lock, TLV `0x0101` UMTS / `0x0102` LTE / `0x0103` NR bitmaps |
| `0x0451` | `0x0452` | NR disable mode, TLV `0x0100` u8 (3 = SA, 5 = NSA, 7 = both) |
| `0x042d` | `0x042e` | set NR disable mode |
| `0x0409` | `0x040a` | network scan, asynchronous result |
| `0x0003` | `0x0004` | AT command channel, TLV `0x8100` carries AT text |

The AT channel (`0x0003`) is the only registration/signal path currently known
to V5, and its response encoding has not been captured on this device; it is
therefore `unverified`.

### E6. V5 kernel support (verified)

The built `6.18.44-v5` image has `CONFIG_MTK_CCCI_DEVICES=y`,
`CONFIG_MTK_ECCCI_DRIVER=y`, `CONFIG_MTK_ECCCI_CCIF=y`,
`CONFIG_MTK_ECCCI_DATA_PLANE_TYPE=3` and `CONFIG_MTK_NET_CCMNI=y`
(`CONFIG_MTK_ECCCI_C2K` and `CONFIG_MTK_ECCCI_CLDMA` are off). The image
contains the `ttyCMIPC0`..`ttyCMIPC14` node names, and `System.map` exposes
411 CCCI/CCMNI symbols including `ccci_port_send_msg_to_md`,
`ccci_port_recv_skb`, `ccci_port_get_dev_name`,
`ccci_port_queue_status_notify`, `ccmni_start_xmit`, `ccmni_send_pkt`,
`ccmni_rx_callback`, `ccmni_md_state_callback` and `ccmni_change_mtu`.

There are **no `mipc_*` symbols in the kernel**, so the MIPC multiplexing
layer is user space only; the kernel provides one tty channel per port plus the
ccmni data interface. That is the architectural split V5 code depends on.

### E7. Data plane (observed in V4, unverified on V5)

V4 dials through `mipc_wan_cli --data_call_act_type` with a JSON body carrying
the APN, IP type and bearer mask, then lands the returned `ifname`,
`v4_addr`, `v4_mask` and `v4_mtu` on the ccmni interface itself, because
the vendor netagent was the only component doing that. The APN value is read
from `/data/gw/cellular.conf` at run time and is never printed by V5 code.

### E8. Current device state (observed, read-only)

`/sys/kernel/ccci/boot` has been seen at `md1:5` (stale exception state left
over from an earlier session), at `md1:1`, and at `md1:0`, the last one with
no modem write in between. The modem state therefore changes on its own, and a
single sample is not evidence of a stuck state. `md1:3` and `md1:4` have not
been observed yet on this unit in the V5 tree, so the daemon must sample md1
repeatedly after a boot (0 s, 5 s, 10 s, 30 s) instead of assuming a fast
transition to 4.

### E9. V5 v1 boot reality (verified on device, read-only)

After the night rootfs v1 boot (uptime 453 s), with no vendor modem stack running:

| Observation | Value |
|---|---|
| `/sys/kernel/ccci/boot` | `md1:0 | md2:n/a | md3:n/a | md4:n/a | md5:n/a` |
| md1 sampled at 0/5/10/30 s | 0, 0, 0, 0 |
| `/dev/ttyCMIPC*` | 15 nodes, 0, 14..14 |
| `/sys/class/net` ccmni | 21 devices, all NOARP and DOWN |
| ttyCMIPC holders (fd scan) | 0 processes |
| `/proc/modules` | 6 entries (WiFi stack); CCCI and CCMNI built in |

So the kernel control surface is fully present, and the modem is simply not
booted: `md1:0` means the MD firmware never ran. In V4 the boot is triggered by the userspace daemon `ccci_mdinit`, which V5 v1 does not
have (S30modem is a no-op). The approved read-only MIPC gate requires md1 state 4,
so no MIPC frame could be sent in this window; none was attempted.

The same dmesg carries the kernel CCCI port layout, which is a better port map than
the vendor client table: `ccci_ctrl(0/1)`, `ccci_fs(14/15)`,
`ccci_rpc(32/33)`, `ccci_poll(67/68)`, `ccci_ccb_meta` and
`ccci_ccb_dhl(277/277)`, `ccmni0(20/22)` ... `ccmni20(158/160)`.
Whether those numbers are port ids or queue ids, and how they relate to the
`ttyCMIPC0..14` node indexes, is still unknown.

### E10. Modem boot experiment: the MD does boot, but the handshake needs NVRAM (verified on device)

Approved bounded run on image v2 with the vendor `ccci_mdinit` staged from the V4 tree
(11 files, device-side sha256 verified, ~1.5 MB). Preconditions: `md1:0`, no vendor daemon
running, 21 ccmni. A musl loader and eight libraries were staged under
`/data/v5/modem/lib/`; the probe did not take the loader path and fell back to direct exec
with `LD_LIBRARY_PATH` (the transcript records `no staged loader; trying direct exec`).
It sampled `md1` every 2 s and tore the daemon down with SIGTERM after 90 s.

Observed dmesg sequence:

``
ccci_mdinit: md_init Ver:v2.1, CCCI Ver:6, ppid=1710, pid=1717
ccci_mdinit: md_init ver:2.12
ccci_mdinit: [Warning]wrong parameter 1, so use original version!
ccci_mdinit: Open ipc port 2 fail
ccci_mdinit: CCCI_IOC_RELOAD_MD_TYPE: 0x5a00003f   (and GET_MD_TYPE: 12)
ccci_mdinit: read nvram ready mode failed to open /tmp/nvram_init, errno=-2  (retry 1..50)
[ccci1/fsm]md_state change from 0 to 2
[ccci1/fsm]md_state change from 2 to 3
[ccci1/fsm]md_state change from 3 to 5
[ccci1/mcd]EX CCIF HS state:0 / state:3
[ccci1/mcd]give DHL some time to flush data
``

`md1` curve: 0 at t=2..22 s, 0 -> 3 at t=24 s, 3 steady to t=62 s, 3 -> 5 at t=64 s,
final `md1:5`. `CCCI_IOC_SET_MD_IMG_EXIST` lines: **0**. Teardown was clean (SIGTERM, daemon
exited, no `kill -9`); `md1:5` persists, so a reboot is needed before another attempt.

What this proves and what it rules out:

- **Rules out** "V5 cannot reach the modem at all" and "LK did not load the MD image": the
  kernel accepted the MD type (`0x5a00003f`), the MD progressed 0 -> 2 -> 3, and the
  exception is a handshake timeout, not a load failure.
- **Proves** the control path works up to the MD handshake and that the missing pieces are
  user-space data services, not the CCCI kernel driver.
- **Identifies** the two concrete gaps: `/tmp/nvram_init` never appears (its producer is the
  vendor `nvram_daemon`, which needs the NVRAM partitions and `/dev/block/{nvram,para,proinfo}`
  plus the `/mnt/vendor/nvdata/APCFG` view), and no file service answers during `md1:3`
  (`ccci_fsd` was deliberately not part of this run). With the NVRAM flag absent, `ccci_mdinit`
  never issues `CCCI_IOC_SET_MD_IMG_EXIST`, so the MD image is never declared.
- `md1:3` is therefore best read as "MD up, waiting for its file service", and `md1:5` as the
  timeout when that service never arrives.

## Conclusion

- The MIPC control plane is a plain length-prefixed TLV protocol over a per-port
  tty. A V5 implementation does not need any vendor library: `src/libmipc`
  implements the header codec, the TLV codec, the port registry, the timeout and
  retry policy, and receive reassembly; the MIPC, state-machine and query-decoder
  tests total 161 host checks with hex vectors taken from the evidence above.
- `src/v5modemd` owns discovery and state: it reads the CCCI boot state, probes
  the CMIPC nodes, opens one port, follows the IDLE/READY/REGISTERED/DATA/FAULT
  state machine and publishes `modem.*` facts plus v5logd lines.
- Reading the modem should not require `ccci_mdinit`, `ccci_fsd` or
  `ccci_rpcd_com` **once the modem is booted**: they own modem boot, the modem
  file service and RPC, not the MIPC port protocol. The device evidence in E9
  sharpens this: on V5 v1 nothing boots the modem at all (`md1:0` for the whole
  window), so the boot trigger is a real dependency, not a formality.

## Integration notes for image v2

The daemon ships in the image but is **not started by default**. It opens a
single-opener MIPC port, so an unconditional boot start could take a port the
vendor stack needs and break modem bring-up without a clear error.

- Binary: `/usr/sbin/v5modemd`, mode 755, static aarch64 musl build from
  `src/libmipc` and `src/v5modemd`; no writable path is required.
- Service definition: `/etc/init.d/v5modemd` (procd shape, same as the other V5
  services) is inert unless a matching `/etc/rc.d` symlink is created.
- Opt-in probe: appending one line to `/data/v5/etc/modem.up` runs
  `/usr/sbin/v5modemd --once`, which prints the CCCI/MIPC status block and exits.
- `--ports` lists every CMIPC node with its registry names, the processes that
  hold it and its free/busy state, using probe open/close only; `--once` reports
  the same holder set as `modem.port_holders`. That is the precondition check for
  the read-only query below: a port held by another process is reported and never
  forced.
- Read-only MIPC query is a separate opt-in flag (`--query cells`, `--query band`,
  `--query at`) and additionally requires `md1` state 4 and a free port; the
  daemon never retries a busy port, never uses `kill -9` and closes gracefully.

## Open items

M5 gap list, most blocking first:

1. **Modem boot trigger.** V5 v1 never leaves `md1:0`, so no MIPC traffic exists
   at all. A bounded experiment (executed in the 2026-11-09 night window; see md-boot-window evidence) is prepared under
   `_local/work/p5-modem/experiment/`: start the staged vendor `ccci_mdinit` from
   `/data/v5/modem`, sample md1 every 2 s for 60 s, tear down with SIGTERM. Result
   `md1:4` means the kernel side is ready and only the boot daemon is missing;
   staying at 0 or hitting 5 means the blocker is deeper (NVRAM view or LK
   firmware loading).
2. **Data call message ids.** `data_call_act_type` and `data_call_deact_apn`
   are only known as `mipc_wan_cli` subcommands; their MIPC ids and TLV schema
   were not recovered. Until they are, the data path stays on the vendor CLI.
3. **Registration and signal.** The AT channel (`0x0003`, TLV `0x8100`) is the
   only known path. Its request framing (line terminator, UCS2 handling) and its
   response encoding need one device capture.
4. **Port ownership on V5.** Which ports the V5 image actually needs, and whether
   any V5 service may take a port that a quarantined vendor daemon also wants, is
   undecided. The V5 daemon defaults to the measured probe order.
5. **ccmni addressing.** Whether the kernel or user space must set the address and
   MTU after a data call on V5 (V4 needed a netagent replacement) is unverified.
6. **Modem state range.** `md1` states other than 0, 1 and 5 are not yet observed
   on this unit; the state names in `modem_fsm.h` are a working hypothesis, not a
   datasheet.
7. **Recovery path.** `md1:5` (exception) recovery without a reboot is unknown;
   V4 evidence only shows that a reboot clears it.

B2 quarantine recommendation, updated after the device window:

- `ccci_mdinit` is **required** for any modem function on V5: with it absent the
  MD never boots (`md1:0`, E9). It is the first quarantine slot and the one the
  experiment in open item 1 targets.
- `ccci_fsd` is expected to be required as soon as the MD boots, because the
  modem file service is what serves the NVRAM view; V4 evidence shows it asserts
  when `/mnt/vendor/protect_f/md/nv_config` is missing, and V5 v1 does not mount
  protect1/protect2 at all.
- `ccci_rpcd_com` is unproven either way: nothing in this window exercised RPC.

So the three daemons still consume the entire B2 budget, and no evidence yet shows
any of them replaceable. Keep `mipc_wan_cli` and `libmipc_msg.so` out of the V5
image regardless: `mipc_wan_cli` is a client, not a boot dependency, and its
function is what `v5modemd` is meant to replace.

## Read-only surface check on alpha.8 (2026-11-10)

Observed over SSH on the running alpha.8 image, no writes beyond `/data`, no
module load:

| Surface | Observation |
|---|---|
| CCCI character devices | `/dev/ccci_*` present (fs, ctrl, poll, rpc, rpc_k, ap_log, aud, bt, ccb_*, cdma_ipc0, ...) with major 246 |
| CCMNI netdevs | 21 interfaces (`ccmni0`..`ccmni20`), all `operstate=down` |
| MIPC TTYs | `/dev/ttyCMIPC0`, `ttyCMIPC1`, `ttyCMIPC10`, ... |
| Modem images | `/dev/block/md*` nodes are **absent**; nothing has created them, so the image-existence evidence the readiness shim requires cannot pass yet |
| Kernel | `ccci1/pot` port table printed at boot; `ccci0/dpmaif` registered |
| `md1` state | no `md` block device and no modem daemon, so the MD stays un-booted |

This confirms the kernel half of the CCCI/CCMNI surface is complete on V5 and
that the gap is exactly the user-space bootstrap plus the protect/NVRAM view
described above. It does not change the B2 recommendation.

## Vendor-chain bootstrap result (2026-11-10)

The prepared experiment was run on alpha.8 with the vendor daemons only
(`nvram_daemon` -> `ccci_rpcd_com` -> `ccci_fsd` -> `ccci_mdinit`, staged under
`/data/v5/modem`), after building the missing `/dev/block` aliases from the GPT
map and mounting `nvcfg`/`nvdata`/`protect1`/`protect2` under
`/mnt/vendor`. Evidence: (local workstation capture).

**The MD leaves state 0 for the first time on V5.** With all four daemons up,
`/sys/kernel/ccci/boot` goes `md1:0` -> `md1:3` in about 2 s and then
`md1:5` two seconds later:

```
[ccci1/rpc]  GPIO_SIM1_SIO/SCLK/SRST, GPIO_SIM2_*        (requests served)
[ccci1/fsm]  exception 4, from fsm_main_thread
[ccci1/fsm]  mdee_info_prepare_v5, ee_case(0x0)
[ccci1/fsm]  assert para0 = 0x00000101, para1 = 0xffffffff, para2 = 0xffffffee
```

`para2 = 0xffffffee` is -18. `md1_postfix = 1_unlwtg_n`; LK reports
`LK load MD success`. The `SET_MD_IMG_EXIST` gate is satisfied, so the V5
readiness shim's image-existence precondition is real and passes.

Mounting the NVRAM/protect views read-only or read-write does not change the
outcome, and the views are populated (`protect_f/md` holds `LD*`/`ER1D`/`AA01`/
`DEV_INFO`; `nvdata/md/NVRAM` holds `CALIBRAT`, `NVD_CORE`, `NVD_DATA`,
`NVD_IMEI`). So the assert is not a mount or path problem: the modem firmware
starts, asks for SIM GPIOs, and asserts while still in `md1:3`.

Two operational facts for the next window:

- After an exception the FSM parks at `md1:1` and `echo 0 > /sys/kernel/ccci/md_en`
  blocks; only a reboot clears it. Treat a failed modem boot as terminal for
  that session.
- A read-write mount of the vendor views changes `p3`/`p4`/`p5`/`p6` bytes
  (ext4 superblock metadata plus modem boot traffic). `/nvcfg/e2p`, the board's
  WiFi calibration file, was not rewritten and keeps its 2023 mtime.
- `/nvcfg/e2p` exists and is the per-board calibration blob the mt76 driver
  cannot read from efuse. Whether its format matches what mt76 expects is an
  open question worth one experiment, and it is a read-only input.

### md1:4 reached: the daemons need their arguments (same day, evening)

The assert above was self-inflicted. The vendor init scripts in the p39 rootfs
show that all three daemons are started **with arguments**:

| daemon | vendor command (p39 `/etc/init.d/*`) | what V5 ran first |
|---|---|---|
| `nvram_daemon` | `/usr/bin/nvram_daemon` | same |
| `ccci_fsd` | `/usr/bin/ccci_fsd 0 0 100` | **no arguments** |
| `ccci_rpcd_com` | `/usr/bin/ccci_rpcd_com 0` | **no arguments** |
| `ccci_mdinit` | `/usr/bin/ccci_mdinit 0` | **no arguments** |

The first argument selects the MD instance (0 = md1) and the third fsd argument
is the debug level. Started bare, `ccci_fsd` never attaches to the modem file
service, so the MD's first NVRAM access fails and it asserts in
`mcu/service/nvram/src/dev_access/dev_fs.c:224` with `0x101/-18`.

With the vendor arguments the same chain reaches **md1:4** two seconds after
`ccci_mdinit` starts:

```
p5up: md1 before=0
p5up: t=2s md1=4
p5up: REACHED md1:4
[   28.934435] [ccci1/fsm]md_state change from 0 to 2
[   29.402668] [ccci1/fsm]md_state change from 2 to 3
[   30.373598] [ccci1/fsm]md_state change from 3 to 4
[   30.379606] ccci_rpcd_com: md status is: MD_STA_EV_READY, close(g_drdi_fd)
[   30.380805] ccci_rpcd_com: MD ready md_state_polling_thread stop
[   31.631414] [ccci1/sys]swtp_send_tx_power_mode send swtp to md ret=0
```

That is the first MD_READY on V5. The data path is also alive: `dpmaif`
reports TX queues and CIF interrupt counters move, and `/dev/ttyCMIPC*` plus
21 `ccmni*` interfaces are present. The log also holds a miss that was
recorded here as harmless and is not (`ccci_fsd: fail open
/vendor/etc/md/cacerts/ikev2`, because V5 has no `/vendor` tree): the static
substitution audit ranked it, finding 1, with the modem's missing operator
APN table in
[substitution-audit-2026-11-30](substitution-audit-2026-11-30.md).

What this changes: the modem is no longer blocked on the AP side. The remaining
work is the V5-owned control plane (AT/MIPC over `/dev/ttyCMIPC*`, SIM and
registration state, then a data call), and it can be developed against a live
MD instead of a hypothesis. The B2 quarantine recommendation is unchanged:
`ccci_mdinit`, `ccci_fsd` and `ccci_rpcd_com` are still vendor binaries and
still required for this state.

### AT works: the response tag is 0x0100, and the modem boots in CFUN 0

`v5modemd --query at` returned nothing at first because it looked for the AT
answer under TLV tag `0x8100`. The modem answers on `0x0100`:

```
request  msgid 0x0003, payload 00 81 03 00 "AT\r"
response msgid 0x0004, payload 00 00 04 00 00 00 00 00   (result = 0)
                          00 01 05 00 "OK\r\n"          (tag 0x0100, len 5)
```

`v5modemd` now accepts both tags, and `--query raw --msgid HEX
[--raw-payload HEX]` dumps every frame that arrives, which is how the tag was
identified.

Two operational facts came out of the first successful AT session:

- **The modem boots in `CFUN=0`.** `AT+CPIN?` answers `+CME ERROR: 14` (SIM
  not inserted) until `AT+CFUN=1` is sent; after that the same query returns
  `+CPIN: READY`. Any V5 bring-up must set CFUN before touching the SIM.
- **No RF signal yet.** With the SIM ready the modem reports `+CREG: 0,2`
  (searching), `+CSQ: 99,99` and `+COPS: 0`. That is a radio/antenna
  condition, not an AP-side one, and it is what blocks a data call: without a
  registered network there is no bearer to bring `ccmni` up.

```
AT+CFUN?  -> +CFUN: 0        (before)
AT+CFUN=1 -> OK
AT+CPIN?  -> +CPIN: READY
AT+CREG?  -> +CREG: 0,2
AT+CSQ    -> +CSQ: 99, 99
AT+COPS?  -> +COPS: 0
```

### Why the radio stays silent: three PMIC rails, and the protocol behind them

The modem core boots and the SIM is readable, so the failure is downstream of
CCCI. The kernel's own modem power-on path names the suspect exactly: it asks
for three regulators on the MT6361 before it releases the MD
(`drivers/misc/mediatek/eccci/platform/md_sys1_platform.c`, `md_reg_table[]`,
`_CTRL_PLANE_GEN98_` branch):

| order | rail | voltage |
|---:|---|---:|
| 1 | `cpu` (MT6361 BUCK6, not the application CPU) | 800 mV |
| 2 | `vsram_modem` (LDO19), 2 ms later | 800 mV |
| 3 | `vrfdig` (BUCK8) | 725 mV |

All three are declared `regulator-always-on` in the device tree, so on a kernel
with the driver they are enabled during regulator init and re-volted at every
modem boot. V5 has neither the driver nor the bus:

1. `CONFIG_SPMI` is off, `/sys/bus/spmi` does not exist and the mainline
   `spmi-mtk-pmif` driver does not know `mediatek,mt6990-spmi`, so the
   `mt6361@4` node cannot even be probed.
2. No Linux 6.18 driver registers an MT6361 regulator; the image enables only
   `CONFIG_REGULATOR_MT6380` and `CONFIG_REGULATOR_RT5190A`.
3. So the lookup returns `-ENODEV` at every power-on and the driver logs
   `optional regulator(vsram_modem) absent, skip` — the rails are never touched.

Starting the vendor's own modem services from the p39 rootfs
(`lppe_service`, `libmodem-afe-ctrl-server-bin`) and cycling
`AT+CFUN=0`/`AT+CFUN=1` does not change the reading: `+CSQ: 99,99`,
`+CREG: 0,0`, `+COPS: 0`. Antennas are confirmed connected by the operator, and
`AT+CGDCONT=1,"IP","cmnet"` is accepted, so the missing piece is not an APN or
a software gate.

**Register map recovered (2026-11-10).** The MT6361 is an undocumented SPMI
part, so the three rails' enable/selector registers were recovered from the
vendor kernel Image: BUCK6 `0x0441` bit 0 with selector `0x0232[7:0]`,
BUCK8 `0x04a1` bit 0 with selector `0x0230[7:0]`, LDO19 `0x0764` bit 0 with
selector `0x023a[6:0]` and vsel-on bit `0x0229` bit 2. The full table, the
reproduction method and its limits are in
[mt6361-regulator.md](../reference/mt6361-regulator.md).

That does **not** prove the rails are off: nothing in this tree can read an SPMI
register yet, and the bootloader may have left them enabled. Two hypotheses
remain, and one read separates them:

- **Rail hypothesis** — `vsram_modem`/`vrfdig` are unpowered, so the modem's RF
  section never starts and every measurement comes back as the "not known"
  values `+CSQ: 99,99`. Decisive test: read `0x0441`, `0x04a1` and `0x0764`.
- **Calibration hypothesis** — `ccci_rpcd_com` serves DRDI from
  `/dev/block/md1img` offsets because the GPT has no `md1drdi` partition, and a
  wrong DRDI would also leave the radio silent while the core runs.

Consequence: a data call cannot be reached on this image. The next step is not a
guess at the bench: it is the read-only SPMI probe in
[mt6361-regulator.md](../reference/mt6361-regulator.md) section 4, which needs
`CONFIG_SPMI`, a compatible match for the MT6990 PMIF and one register read per
rail before anything is written.

## Vendor MIPC client, read statically (2026-11-10)

`mipc_wan_cli` (aarch64 musl, 134,544 B, SHA-256
`20f1357f0a8695c7a45e5ea7c1d2c75d149b6d8151526c285b3bc89e76f71838`, from the
p39 rootfs) is the only shipped component that knows the data-call message ids.
It was read, never run:

- The tool is **table driven**. A command table in `.data` holds 43 entries of
  32 bytes `{name, flag, reserved, id}`, ids up to `0x77`. The data-path names
  are `data_call_act`, `data_call_deact`, `data_call_deact_apn`,
  `data_call_get`, `data_call_act_type`, `data_call_get_ipv4_addr` and
  `data_call_get_ipv6_addr`, alongside the APN set (`apn_profile_get/_set`,
  `apn_ia_get/_set`) and `check_ia`.
- The framing call is `mipc_msg_init(msgid, type)`: `w0` is the message id
  (stored as a halfword at header offset 10) and `w1` the type (`0x10` for
  request and response traffic, stored at offset 8). That argument order comes
  from `libmipc_msg.so` itself, not from reading the caller.
- The message id is usually **not** an immediate: it is loaded from the command
  table, which is why a string-xref search over the CLI finds nothing. One
  literal survives at `0x4060c8` (`msgid = 0x050d`); the rest need a table walk
  or one runtime capture.

So a V5-owned data-call client can be written against verified framing (header
layout, TLV codec, port registry, `msgid`/`type` argument order) but **not**
against verified data-call ids yet. The complete command table (49 verbs) and
the measured request/response id for every command that could be run safely are
now in [mipc-wan-cli-behavior](mipc-wan-cli-behavior.md). The cheapest way to close that gap is one
attended run of the vendor CLI against a live modem with an `LD_PRELOAD` shim
over `mipc_msg_serialize`, which records `{msgid, payload}` per frame without
changing what the modem sees. Raw evidence:
(local workstation capture).

## 2026-11-10: SPMI on V5, and the rails are not the problem

The read that section 4 of [mt6361-regulator.md](../reference/mt6361-regulator.md)
asked for was done on hardware. The bus came up with a two-part kernel change
(SoC id plus tolerant clock lookup, as modules, so nothing was flashed), and
`src/v5pmic` read every rail:

| register | rail | modem down | booted, RF idle | after `CFUN=0` -> `1` |
|---|---|---:|---:|---:|
| `0x0441` | BUCK6 `cpu` | 0x03 | 0x00 | 0x03 |
| `0x04a1` | BUCK8 `vrfdig` | 0x03 | 0x0f | 0x03 |
| `0x0664` | LDO11 `vrf13` | 0x03 | 0x00 | 0x03 |
| `0x0704` | LDO16 `vrf09` | 0x03 | 0x00 | 0x03 |
| `0x0764` | LDO19 `vsram_modem` | 0x03 | 0x03 | 0x03 |

Two conclusions, and the first one retires an earlier finding of this document:

- **The modem powers its own RF rails.** They follow the MD's functional level:
  off while the radio is idle, on after `AT+CFUN=1`. The kernel's failed
  `md_reg_table` lookup leaves nothing unpowered, so "the RF rails have no
  driver, therefore no radio" was **wrong**. The part's map is still worth
  having (it is the only way to read the state at all), it is just not the
  blocker.
- **The radio is still deaf.** With `md1:4`, `CFUN=1` and `+CPIN: READY`, the
  modem reports `+CSQ: 99,99`, `+CESQ` all-99, `+CREG: 0,2` and `+COPS: 0`. A
  native MIPC scan (`0x0409`) comes back as `0x040a` with result TLV 0 and **no
  cell list**; `AT+COPS=?` returns nothing within 110 s. The modem completes a
  scan and sees zero cells while every rail it needs is powered.

That leaves three candidates, in the order they can be tested:

1. **RF calibration** served over `ccci_fsd`/`ccci_rpcd_com` (DRDI is carved
   out of `md1img` because the GPT has no `md1drdi`). The modem's own log is
   the instrument: `emdlogger1` from the p39 rootfs maps the CCB ring
   successfully, so a working invocation should expose calibration errors.
2. **The rest of the vendor userspace.** Everything so far was brought up with
   four daemons; the vendor runs `atcid`, `lppe_service`, `ratswitchd`,
   `telephony`, `mipc_wan` and more. One of them may be what switches the RF
   path out of its idle state.
3. **The antenna path itself**, which no software reading can rule out.

## 2026-11-10 evening: the radio works - it was the DRDI RF set index

The modem asks the AP once per boot, over CCCI RPC, for
`mediatek,md_drdi_rf_set_idx`: the index of the RF configuration set it should
load from the DRDI blob. The vendor 5.15.134 kernel answers it from **item 5 of
the per-device qraw partition** (24 bytes at `0xc9`: a 20-byte
`QLDRDISETIDX` magic plus an unaligned LE32 index), but only when the machine
is `fiberhome,lg6851f`. This board reports `fiberhome,lg6151m`, the DT property
does not exist, and our kernel therefore handed the modem the sentinel
`0xf0f0f0f`:

```
[    1.201890] [ccci0/rpc]get_md_dtsi_val 1, mediatek,md_drdi_rf_set_idx -- 0xf0f0f0f
```

The qraw item exists on this board and says **12**:

```
/dev/mmcblk0p42 @ 0xc9: 51 4c 44 52 44 49 53 45 54 49 44 58 00 ... 0c 00 00 00
```

[patches/kernel/0003](../../patches/kernel/0003-ccci-drdi-rf-set-idx.patch) lets
the lookup run for this machine as well (the magic still decides whether the
value is trusted). After one p25 flash and a reboot:

```
[   72.544997] [ccci0/rpc]get_md_dtsi_val 1, mediatek,md_drdi_rf_set_idx -- 0xc
AT+CSQ    -> +CSQ: 18, 99          (was 99, 99)
AT+COPS?  -> +COPS: 0,2,"46015",11  (NR, was 0)
AT+CGATT? -> +CGATT: 1
```

So the "deaf receiver" was never a power, calibration or antenna problem: the
modem was told to load a non-existent RF set and did not start its radio. The
PMIC work above is still what made this diagnosable, and the SPMI rail map is
what makes "the rails are fine" a measurement instead of a guess.

### Resolved: the downlink frames were being dropped by our own kernel

The uplink reached the modem and nothing came back, and the cause was in the
V5 kernel, not in the AP-side user space or in the modem:

`dpmaif_send_med_skb_to_net()` hands a received frame to the stack only when
`ppe_result` is non-zero, and `ppe_result` comes from the PPE hook
`ppe_hook_rx_modem`. That pointer is initialised to NULL in
`net/nat/foe_hook/hook_ext.c` and only MediaTek's HW NAT module assigns it;
this image builds `CONFIG_HW_NAT=y` *without* that module, so the pointer
stays NULL, the guard is skipped, `ppe_result` stays 0 and the else branch
does nothing. **Every downlink frame was consumed and discarded**, which is
exactly the observed "tx grows, rx stays 0, dpmaif queue released".

[0004-ccci-dpmaif-deliver-without-ppe](../../patches/kernel/0004-ccci-dpmaif-deliver-without-ppe.patch)
delivers the frame when no hook is registered and leaves the hook in charge
when one is. On the same bearer the data path then works end to end:

```
ping 8.8.8.8            3/3 replies, 63..184 ms
nslookup www.baidu.com  resolves through the operator DNS
HTTP (nc, port 80)      HTTP/1.0 200 OK, Content-Length 17143
```

The boot chain owns it: `S30modem` runs `/data/v5/etc/modem.up`, which runs
`/data/v5/bin/v5modem-up.sh` (stage the vendor CCCI chain, wait for `md1:4`,
`AT+CFUN=1`, dial, configure `ccmni`, install the default route). The link is
up about forty seconds after power-on, with no manual step
(alpha.10 release note (pre-beta archive)).

**Still open on this path:** the dial itself runs the vendor `mipc_wan_cli`.
Our `0x0201` is byte-identical to the vendor's on the wire (payload replayed
from an `LD_PRELOAD` capture, same header type `0x01`, txid, port and
`0x0305`/`0x0301` registration) and the modem still refuses it with
`00 00 04 00 01 00 15 00` while accepting the vendor client on the same boot.
The discriminator is outside the frames we can see and is recorded rather than
guessed at. LAN NAT over the bearer is also not configured yet.

### Where the data path stood before the fix

The dial works, and the precondition was the missing piece: **a PDP context that
is already active blocks the MIPC data call**. Deactivate first, then dial:

```
AT+CGACT=0,1                    -> +CGEV: ME PDN DEACT 1
mipc_wan_cli --data_call_act_type '{"apn":"...","ip_type":3}'
  -> { "ifname": "ccmni2", "cid": 1, "v4_addr": "10.16.252.107", "v4_mask": 29,
       "v4_gw": "10.16.252.108", "v4_dns1": "...", "v4_mtu": 1500, "result": 0 }
```

The vendor CLI only runs with the p39 loader
(`/mnt/p39/lib/ld-musl-aarch64.so.1 --library-path ...`); with the system
loader it segfaults. Our own `v5modemd --query data-call` sends the same
message (0x0201 with 0x0102/0x0103/0x0104/0x0105/0x8106@64B/0x0108/0x0109) and
gets the same answer, so the codec was right and the earlier refusal was state,
not wire format.

**Traffic still does not flow, and it is not the AP-side configuration.**
Measured with a *vendor* dial (which returns ifname, address, mask, gateway and
MTU) and the interface configured exactly from that answer:

```
ccmni1:  tx=10 -> 13 packets, tx_drop=0, rx=0
dpmaif:  net txq0-3(status=0xf)[8400]: 8400-0-0 8400-0-0 8400-6-6 8400-0-0
         Current txq pos: w/r/rel=(0,0,0)(0,0,0)(12,12,12)(0,0,0)
```

The dpmaif queue is released (`rel == w`), so the modem consumed the uplink,
and nothing returns - not even from the on-net DNS server. Ruled out this
round: address/mask/gateway/MTU, the interface choice (`ccmni0`/`ccmni1`/
`ccmni2` all tried), on-link versus gateway routes, the post-dial `0x0303`
commit message, the data-plane type (`DATA_PLANE_TYPE=3`, the mt6990 CPE path)
and MEDMCU support.

Our own `0x0201` dial is still refused while the vendor client succeeds on the
same boot with the same bytes (payload replayed from an `LD_PRELOAD` capture,
type 0x01, txid, port, client name and a fresh boot all tried). The
discriminator is outside the frames: recorded as open, and not on the critical
path while the vendor client is available as an oracle.

### Resolved 2026-11-23: the frame was right; the configuration was not

The 0x0201 request was not the discriminator. A vendor capture of an **accepted**
`data_call_act` (the SIM's APN, IPv4) differs from V5's request in ways that
matter only to the modem's state machine:

- the accepted request carries **APN type 1** (default bearer); V5 sent
  `0x10`, which returns result 0 but leaves a context that does not forward;
- the vendor dials on `mipc_wan_cli` (ttyCMIPC6); V5's boot dial used the
  AT/wwan port;
- the vendor/phone context is **IPv4**; V5 asked for v4v6;
- the device-local APN in `/data/v5/etc/modem.conf` was not the one this SIM
  forwards on (the value is local and never recorded here);
- the boot script ran `v5modemd doc apply` after the bearer was up. Its second
  MIPC channel killed the data call even with `reattach:false`.

After those were corrected, a V5 dial held 0 % loss for 63 s in a manual test,
and the boot path held 0 % loss for 120 s with DNS, TCP and a wired LAN HTTP 200.
The keep loop now requires `!bearer_up` for a registration-return redial, uses
a `SIM_RETURN` trigger after a positive absence, and a changed
`/run/v5/modem.keep` resets the history with a 15 s quiet window so it cannot
race the bring-up that just dialled. The bring-up also resolves the bearer by
what exists (the renamed `wwan0`) and ignores `wwan-old*` addresses.

The boot audit on `5.0.0-alpha.37.dev.19` (git `f00abad`, clean) passed the
down bar in 60.8 s: 36 ok / 0 degraded / 0 down / 3 unknown. Evidence:
(local workstation capture).

### Where the data path stood before that

With the radio up, the context activates from the AT side:

```
AT+CGDCONT=1,"IPV4V6","<apn>"   -> OK
AT+CGACT=1,1                    -> +CGEV: ME PDN ACT 1
AT+CGCONTRDP=1                  -> DNS 198.51.100.1 / 198.51.100.2
AT+CGPADDR=1                    -> 10.82.152.232
```

and the kernel logs `[ccci1/rpc]remap port ccmni1 Tx to cldma2`, so the modem
does bind `ccmni1` to the active context. What is still missing is the AP-side
establishment: `ifconfig ccmni1 <addr>/28 up` alone carries no traffic (100%
loss to every gateway candidate), because the flow is normally set up by the
MIPC data call that `netagent`/`mipc_wan_cli` performs. `v5modemd --query
data-call` sends `0x0201` with the full TLV set and gets a 32-byte answer whose
status TLV is not zero (`00 00 04 00 02 01 15 00`), so the request reaches the
modem and is refused — the missing piece is in the request, not the transport.

## What to do next, cheapest first

1. **Capture one `data_call_act` frame from the vendor CLI** with an
   `LD_PRELOAD` shim over `mipc_msg_serialize`. That yields the exact request
   the modem accepts, which is the difference between the current refusal and a
   working bearer.
2. Then wire the data call into `v5netd`/`v5wan`: address, mask, gateway, DNS
   and MTU onto `ccmni<N>`, plus the route and NAT that
   [v5nft](../../src/v5nft) already owns.
3. Fold the modem bring-up into the image's boot chain (S30modem is still a
   no-op) so alpha.10 boots into service instead of needing `/data/v5` scripts.

## 2026-12-03: registration is the modem's own report, `+C5GREG` first

Checklist row 52 (registration/signal) stayed `partial` on one reading:
`AT+CREG?` and `AT+CEREG?` answer `0,0` on an NR bearer, so since alpha.25
the registration fact was inferred from `AT+COPS?` naming an operator, and
home could not be told from roaming. A third report ends that (evidence
(local workstation capture)):

- **`AT+C5GREG?` answers `+C5GREG: 0,1` on the same bearer**
  (`beta-probe-2.txt`, dev.4, 13:36Z) - the registration report of NR SA,
  the one nobody had asked. CEREG, CREG and CGREG all answer `0,0` at the
  same moment, and `AT+COPS?` names the operator with AcT 11.
- **The cells and band queries answer on the box** (same reading):
  `--query cells` 19 cells - the serving one on N79 and eighteen
  neighbours, each with RSRP, SINR and RSRQ - and `--query band` N79,
  100 MHz, CQI 10.

`v5modemd`'s keep loop reads the three reports in that order and stops at
the first that says registered (`read_registration()` in
[v5modemd.c](../../src/lg6151m-modemd/lg6151m-modemd.c); the parsers are
[modemd_query.c](../../src/lg6151m-modemd/modemd_query.c)): CFUN 0 means no
registration and the loop does not ask; `modem.reg` carries the modem's
own word - `home`, `roaming`, `searching`, `denied` or `none` - and a new
fact, `modem.registered`, is `1` for home or roaming and `0` otherwise.
`AT+COPS?` is asked for the access technology only. The health row
`bearer.registration` judges `modem.registered=1`, and so do the time
service's route gate and the LED's signal logic (which had compared against
a `"roam"` the fact never held).

**On the box** (`dev5-verify-1.txt` to `dev5-verify-5.txt`,
`5.0.0-alpha.43.dev.5` on slot B, uptime 104 s to 700 s): `modem.reg=home`,
`modem.registered=1`, `modem.act=11`; the row `bearer.registration` `ok`
since 41.7 s with no transition this boot, where the previous boot (dev.4,
the COPS-based fact) logged five in the incident file between 14:08 and
14:18; the plane 53 ok / 0 degraded / 0 down / 1 unknown, as on dev.4;
`v5modemd`, `v5timed` and `v5led` at 0 restarts.

