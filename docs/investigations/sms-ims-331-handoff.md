# SMS +CME ERROR: 331: handoff after four sessions

Paused on 2026-11-30 (about 00:27 local) with SMS send and receive **not
working on the box** and the remaining cause **not identified**. This note is
the state, what sessions two to four measured, and the leads in order; the
measurements themselves are
[modem-ims-netagent](modem-ims-netagent.md). Raw logs and the probe scripts
are in (local workstation capture) (untracked): `logs/` and
`scripts/` from the first session, `logs2/` and `scripts2/` from the second,
which also holds the build script and logs of the proof image. A third
session ran the same night (22:40-23:45 local): the slot-B round the Lead
approved, ended by the Lead before the stock system was up - section 6 and
`README-slotb-round.md` in the same folder. A fourth session followed the
same night (23:49-00:25): the stock daemons run on slot A, under a trace -
section 7 and `README-vendor-on-A.md`.

## 1. State at the pause

**Repository** (branch `feat/sms-gui`, nothing committed, on `b043f74`):

| Area | State |
|---|---|
| `v5modemd sms list/send/delete`, `sms.c` codec, host tests | done, host-green; on the box list and delete work, send is refused by the modem |
| `v5webd` `/api/v1/sms*`, SPA page, i18n | done, host-green; the page was served by the proof image; no send verified |
| `libmipc`: TLV identity = low 15 bits; subscriptions report the modem's result | done, host-green, exercised on the box all evening |
| `netagent.c` (codec) + `netagent_run.c` (Linux side) | the vendor library's contract; on the box: subscriptions, the bearer's IFUP/IFDOWN decoded and confirmed, URCs captured. Never exercised on an MD1-owned interface, because none ever came up. Hand-started (`v5modemd netagent`, `V5M_TRACE=1`); no service, by ADR-0047 |
| `v5modem-up.sh` mounts `mcf1`/`mcf2` read-only (+ two tests, red-first) | done; on the proof image the modem read its databases |
| [ADR-0047](../adr/0047-modem-ims-netagent.md) amended, [ADR-0048](../adr/0048-modem-configuration-databases.md) drafted, investigation rewritten | done |
| `v5t` loop and gate | green at the end of the session, after the last document edits: 1132 tests over 113 modules in 48.7 s, contracts 15 ok, gate 127 s of its 150 s |
| Phase 3 production wiring (netagent service, NDP on `ccmni*`, the bearer rename, `modem.ims`) | **not started**, deferred by ADR-0047 until IMS registers |
| the receive path (IND `0x4001` on the resident port, `AT+CNMI`, `+CMTI`/`+CMT`) | **not written**: the channel is measured, nothing can be received until there is a domain |

**Device** (`192.168.9.1`, device lock released):

- Running `5.0.0-alpha.41.dev.2`, floor `dev.2`, no job pending. The proof
  image `alpha.41.dev.3` went on by the update chain at 21:53 local, was
  audited (every identity check but `release.dirty`, which a dirty tree
  fails), committed and rolled back at 22:10 local: audit at the down bar
  62.1 s, 44 ok / 0 down / 2 unknown. Slot A holds g21 (`ff3ff1e6...`) and
  dev.2 (`71232260...`); p39 `f0755929...` unchanged. Both rows are in
  `_local/flash-state.tsv` and
  [VERSIONS.tsv](../../VERSIONS.tsv).
- `/data/v5/rollback/` still holds the dev.2 pair (the chain's own
  lifetime). No trial process runs; `/data/v5/dev` and `/data/v5/sms-trial`
  are removed; the RAM-only firewall rules and forwarding are gone with the
  reboots.
- Modem settings the first session changed are back where it found them,
  each read back: `voice_support` 0, `sms_support` 0, `mncmcc_pass_flag` 0,
  `CEUS` 1. Left as they were left: `sms_over_ip` 1 (its original) and
  `AT+CGSMS` 2 (the first session did not record the original; `sms send`
  sets it on every send). `AT+C5GUSMS=1` was tried once and reads back
  `0, 1` as before.

## 2. What the second session found

1. **The modem ran without its configuration databases.** `v5modem-up.sh`
   mounted four NVRAM views and not `mcf1`/`mcf2`; eighteen opens per modem
   start answered `-9`. With them mounted the modem read them, and defined
   its PDP context table from them. IMS still did not register.
2. **The netagent was wrong on the wire twice**: TLVs compared on 16 bits (no
   address ever configured) and the `ccmni` index read from the wrong byte.
   Both corrected from `libnetagent.so`. Still no registration.
3. **`0x0314` always answers 21** - not a verdict.
4. **URCs are IND `0x4001`**, TLV `0x0100`; measured receiving `+ESIMS` and
   `+EIF`.
5. **Airplane mode raises no interface event; an ME reset re-establishes the
   internet bearer only.** No IMS transaction, port reservation or SIP was
   ever seen.
6. **The databases are read at modem start only**, and a modem restart on a
   live box is not available: MD1 stayed at `md1:1`/`md1:2` until a soft
   reboot.
7. **Under the vendor firmware the netagent is not needed to send**: V4's
   record has `AT+EMGS` delivering with `netagent` and the other three RIL
   daemons retired.

## 3. Ranked leads for the next session

1. **A reference reading under the vendor firmware.** Nothing in V5 can say
   what the firmware that registers does differently; two sessions of
   guessing have not found it. Read `+CIREG`, `+CSMS`, `+QCFG="ims"` and the
   `AT+ESBP=7,...` flags there, with the vendor daemons running, and capture
   the AT stream on port 2 (`atcid`) and IND `0x4001`. The Lead opened
   [ADR-0010](../archive/adr/0010-attended-vendor-first.md)'s window for it on
   2026-11-29 and the slot-B round ran the same night (section 6): the way
   there and back is settled, the reading is not, because the stock system
   was not brought up. How to bring it up is the next decision. The Lead
   states the SIM is known good (2026-11-30): a swap is not a lead.
2. **`mtk_ia` - measured, and retired as a lead** (section 7): it is the
   initial-attach APN tool. Its whole wire sequence is on record and running
   the stock binary moved neither `+CIREG` nor `+CSMS`.
3. **`0x0601`'s answer** (`0x0111=4`, `0x0105=4` against `+CPMS: "MT",0,100`)
   and `0x0907`'s `0x1c`: both undecoded, both cheap to read.

## 4. What not to redo

- The vendor `ESRVSTATE`/`ECNCFG`/`EIMSCFG` sequence, with or without the
  databases; `voice_support`/`sms_support`/`mncmcc_pass_flag`; `CEUS`; an
  `ims` context activated by hand; `sms_over_ip`; `AT+C5GUSMS=1`; radio
  cycles of either kind expecting an IMS transaction; the netagent alone as
  the fix.
- A RAM-only mount of the databases followed by a reset: nothing is re-read.
- Ending `v5mdboot` to restart the modem: it stays down until a reboot.
- A proof image built from a dirty tree: `deploy.py` applies it, the audit
  fails on `release.dirty` and the job stays pending. Commit first.
- Re-signing `boot-g21.img` for an image that does not move the kernel: the
  signature is not reproducible, the registered file
  (`ff3ff1e6...`, `_local/build/g21/boot-g21.img`) gets overwritten and
  `deploy.py` refuses. This session restored it by reading p25 back. Use the
  registered file; sign only the update kernel.

## 5. Open work on the repository side

- Commit in small pieces: `libmipc`; the netagent codec and runtime;
  `v5modem-up.sh` and its tests; the SMS codec and `v5modemd` commands; the
  `v5webd` API, page and i18n; the documents. The pieces were not seen
  failing together beyond the host suites and one proof image.
- The Lead's word on [ADR-0048](../adr/0048-modem-configuration-databases.md):
  it changes what the modem reads at every start, and the image that carried
  it was rolled back only because its audit could not pass.
- Row 53 of [checklist-state.tsv](../reference/checklist-state.tsv) stays as
  it is until SMS is device-verified.
- The first session's table of modem settings and its ranked leads 1, 2 and
  5 are superseded by this note; its "what not to redo" list still holds.
- Two tool defects the slot-B round met: `lk_bootctrl.py` refuses the tracked
  `_local/flash-state.tsv` - rows since 2026-11-19 carry a
  sha256 prefix where it demands an md5 - so the slot-A gate cannot be run
  from the ledger (the round used a two-row copy of the newest p25 and p26
  rows); fixed 2026-11-30 with a red-first test - the tool reads each
  partition's newest row, names the older rows it cannot use, and refuses
  rather than verify against an older md5. `lk_console.py`'s `resume()` refused a live shell because
  busybox appends `ESC[6n` to its prompt; fixed with a red-first test.

## 6. The slot-B round (third session, 2026-11-29 22:40-23:45 local)

The Lead approved booting slot B on one condition, its overwrite behaviour
([ab-slot-vendor-overwrite](ab-slot-vendor-overwrite.md)). The round is
recorded in `README-slotb-round.md` under the evidence folder (`scripts3/`,
`logs3/`).

- **The overwrite did not fire.** `lk_bootctrl.py` wrote the B-active block
  with `TRY_A` 0 and read it back, the stock boot-done script never ran (no
  `[QL_AB]` line in the kernel log), and both slot-A images verified on the
  box before the return write. The flags came back to
  `0f 00 01 00 00 0e 00 01 00 00`, p25, p26 and p39 hash as before, and the
  boot audit at the down bar said ok.
- **The round trip needs no power cycle.** A soft `ssh reboot` into the trap;
  the raw shell on slot A becomes a loop that respawns `sh`
  (`while :; do sh; done`), so no port close can end the boot; the flags are
  written with `--no-reboot`; a timed `echo b > /proc/sysrq-trigger` is armed
  from that shell while the next tool already holds the console, so LK is
  caught again and the raw shell is on the vendor kernel (`5.15.134`,
  `bootslot=b`, root p39). The return is `lk_bootctrl.py --slot a --yes
  --resume`, which verifies both images first.
- **The stock system was not brought up.** From the raw shell `/sbin/init`
  needs a `/dev/null` first: the squashfs has none, and ash gives every
  background job `/dev/null` as stdin. With a tmpfs on `/dev`, procd ran
  preinit, which failed on the read-only `/tmp`, and `kmodloader`, and then
  no service: it sat in `epoll_wait` with one zombie child. Nothing in the
  scripts read says what mounts `/tmp` and `/dev` in a stock boot. The Lead
  ended the investigation at 23:32.
- **Read on the way**: `/etc/preinit` is `exec /sbin/init` unless `PREINIT`
  is set, and `mount_root` is commented out, so the stock root stays a
  read-only squashfs; the console gets a getty only when `/fhconf/uart_conf`
  exists, and it does not. The stock userland is 64-bit musl with the same
  loader path as V5's (`ELF64`, `/lib/ld-musl-aarch64.so.1`; an earlier
  "32-bit" here was read off a kernel stack frame and was wrong), so its
  daemons run under V5's kernel from a read-only mount of p39: `atcid`,
  `atci_service` and `mtk_ia` need little beyond `libmipc_msg.so` and a
  `ttyCMIPC` port, `mobilenetwork` needs the whole FH config tree and
  ubus (`logs3/50`). V5's `/dev` has no `nvram`, `mtd` or `ubi` node. Under V5
  the modem's clock is its uptime (`+CCLK` reads `70/01/01` plus the time
  since MD1 started), and `fh_conf` holds the stock firmware's own SMS store
  with files from September and October 2026: the stock stack received SMS
  on this box.
- **Not a content fingerprint**: after the round the md5 of `expdb`,
  `nvcfg`, `nvdata` and the two `protect` partitions had moved. The control
  (section 7) showed the four mounted ones move within one V5 boot and
  across a plain V5 reboot, so that change carries no information; `expdb`
  moved once, across the slot-B round, and not since.

The IMS reading under the stock firmware is still the open item, and how to
start the stock system is the Lead's choice: a stock boot of slot B with no
shell (the console then carries the `rcS` output and nothing else), the
stock firmware's own network side, or the mounts procd needs supplied from
the raw shell.

## 7. The stock daemons run on slot A (fourth session, 2026-11-29 23:49 - 11-30 00:25 local)

The Lead approved running stock components on slot A with the network
allowed to drop. They run from a read-only mount of p39 under V5's kernel,
through the stock loader, with an `LD_PRELOAD` shim (`scripts3/mipc_trace2.c`)
that logs every `ttyCMIPC`/`ccci` open, every ioctl and every MIPC frame, and
`refprobe` listening on a free port. Evidence and timeline:
`README-vendor-on-A.md` in the evidence folder.

- **`mtk_ia` is the initial-attach APN tool.** It opens `/dev/ttyCMIPC5`
  ("wwan"), announces its port (`0x0301`, type `0xff`, the name "wwan"),
  subscribes IND `0x4405`, queries registration (`0x0405`), sets the attach
  APN (`0x0101`: `0x8106` and `0x8105` hold an empty user and password in
  64-byte fields, `0x0107` `ffffffff`, `0x0108` 1, `0x0101` the APN in 100
  bytes, `0x0102` 3, `0x0103` 3, `0x0104` 0), then `0x0403` radio off and
  1.3 s later on. `+CIREG` and `+CSMS` do not move, and `+CGDCONT?` reads
  empty until the next modem start.
- **`atcid` writes a modem field at every start**: port 2 ("atci"), one
  line, `AT+EGMR=1,9,"51"`. The field is NVRAM record `MT6K_004` (byte 593
  holds the two digits, then a 19-byte region); this box holds `31`, the
  value the November snapshots carry, so the `51` is a default taken without
  the stock configuration. It was put back and the record is byte-identical
  to the snapshots again. What the field means is not known; `51` for one
  whole modem start did not register IMS either.
- **The rest of the stack stops at its first line**: `ql_ril_service` opens
  port 10 ("telephony"), subscribes 17 indications, sends `AT+ECELL=1` and
  exits without ubus; `ql_netd` wants port 11, which V5's resident
  `v5modemd --keep` holds; `mobilenetwork` fails `shmget` without `cfgmgr`
  and waits for the two others, sending nothing.
- **The stock AT vocabulary, read from the binaries.** `mobilenetwork`:
  `ESRVSTATE=0,0,0,1,0,0`; `ECNCFG=1,0,0,0,0,0` or `1,1,0,0,0,0`;
  `eimscfg=1,0,0,0,1,1` or all zeros; `ECFGSET="user_agent",...`; `CFUN`
  0, 1, 4; `ESBP=5` on LTE_CA, NR_CA, SMART_RELEASE and `ESBP=6` on
  TX_PCMAX_OFFSET; `QIDC` 22, 27, 4, 5; SIM reads. `ql_ril_service`:
  `CEMODE` 0 or 2, `EDMFAPP=6,...`, `EPRATL`, `ESIMMAP`, `ESMLCK`, the SMS
  parameters. `ql_netd`: `EFUN`, `EGREA`, `EGTYPE`. `ql_set_modem` acts on
  two other product names only.
- **Replayed by hand, none moves `+CSMS` or `+CIREG`**: `eimscfg` all zeros
  with `ECNCFG=1,1,0,0,0,0` and a radio cycle; `CEMODE` 0 (1 and 3 lose 5G
  registration; 2 is this modem's value and a stock literal); `C5GUSMS`
  (answers OK, reads back `0, 1` for every value); the clock (`AT+CCLK=`
  takes the real time and survives a radio cycle). The active SBP is 388
  (`AT+ESBP?`), the voice domain 3. In the stock firmware `atcid` answers
  `AT+CCLK` itself, so the modem's clock is not what that answer shows.
- **Control for section 6**: the md5 of `nvcfg`, `nvdata` and the two
  `protect` partitions moves within one V5 boot and across a plain V5
  reboot.

Where this leaves it: everything the stock AP is known to say to the modem
has now been said to it - by the stock binaries where they run, by replay
where they do not - and the modem's answer is the same, registered on 5G SA
with no IMS and `+CSMS: 0,1,1,1`. What is left of the vendor side is what
runs at modem start (`ccci_mdinit`, `nvram_daemon`, `ccci_fsd`, which V5
replaced), the daemons that need `ubusd` and `cfgmgr` to get past their
first line, and the network itself.

## 8. 2026-11-30 addendum: the static substitution audit supersedes the leads

The night after this handoff, a seven-slice static audit of every
replacement against its vendor component ran on the host, no device access
([substitution-audit-2026-11-30](substitution-audit-2026-11-30.md), evidence
(local workstation capture)). It found what the
four sessions could not: **the modem reads its per-PLMN APN table, PLMN
names and IMS trust stores through the file service at SIM ready** (the `apncfg`, PLMN-name and
CA-certificate tree under `vendor/etc/md` of the vendor rootfs, read on the
`R:` drive), and V5's image carries
no `/vendor` tree while `v5mdfs` never implements directory listing - so the
`cacerts` listing on `T:` (`misc_data`) that ADR-0048 enabled is refused too. That is the
new lead 1. It also corrected two things this note records wrong: the stock
SMS receive path is native MIPC (IND `0x4603`, read `0x0607`, delete
`0x0609`) and **not** the section 1 plan of IND `0x4001` + `AT+CNMI` +
`+CMTI`/`+CMT`; and lead 3's `0x0601`/`0x0907` are decoded (SMS-store-ready
poll; IMS state is `0x0A04`). The ranked findings and the cheapest-first
session list live in the audit document; section 3's leads 1-3 above are
superseded by it.

## 9. The image for the next session: `alpha.41.dev.4`

What it carries: the audit's finding 1 - the operator data on `R:`, bound
read-only from p39 at boot ([ADR-0049](../archive/adr/0049-modem-operator-data.md)),
and the file service's five path queries answered as the vendor daemon
answers them. What it does not: findings 2 to 6, listed with their contracts
in the follow-up at the end of
[substitution-audit-2026-11-30](substitution-audit-2026-11-30.md).

How to read it, cheapest first:

1. `grep "operator data" /data/v5/logs/modem-up.log` - `served` is the tree
   on `/vendor/etc/md`; `absent` means p39 did not mount or holds no such
   directory, and the session is measuring the earlier image again.
2. `grep "op=0x101" /data/v5/logs/v5mdfs.log | grep -v "op=0x1016"` - the
   path queries. A FindFirst answer whose head ends `faffffffff` is -6, the
   vendor's "no more files"; `f7ffffff` is -9.
3. `grep "/vendor/etc/md" /data/v5/logs/v5mdfs.log` - the files the modem read
   on `R:`. `mdfs.open fail ... -> -9` lines under it mean a name is missing
   from the vendor's tree, not from V5's.
4. The modem's own state, read only: `v5modemd --port wwan --query at
   --at-cmd 'AT+CGDCONT?'`, the same for `AT+CIREG?` and `AT+CSMS?`. The PDP
   table gaining an `ims` profile is the sign that the APN table was what the
   modem lacked; `+CIREG` leaving `2,0,0` is the sign that it was enough.
5. A send only with the operator's designated test number
   (`v5modemd --port wwan sms send NUM TEXT`, or the SMS page). A message
   that arrives is read with `v5modemd --port wwan sms list`.

Measured on the box after the deploy (2026-11-30, 11:09-11:15 local, every
line a read): `operator data (R:) served`, 768 files on `/vendor/etc/md`, p39's
sha256 unchanged; `md1:4` at 15.3 s; 3,200 file-service requests and none of
the new ops failed; the modem walked the IKEv2 certificate directory
(FindFirst, 17 FindNext, -6, FindClose 0), and `MTK_NWOTA_SBPID_388.mcfnwota`
under `mtk_default` has its times now. The modem's own state is unchanged six
minutes in: `+C5GREG: 0,1`, `+CIREG: 2,0,0`, `+CSMS: 0, 1, 1, 1`, one PDP
profile, `+EIND: 128`. And the modem has **not been seen** opening the
operator's conf: no request reached the file service between 19 s and 195 s
of the boot, and the log's first 15 s are gone - the bring-up keeps one
megabyte of a log the NVRAM pass fills past 8 MiB in its first seconds.

So the first thing the session establishes is whether the modem reads the
APN table at all, in this order:

1. Keep the early window of the next boot: `V5_LOG_MAX=33554432` and
   `V5_LOG_KEEP=16777216` in `/data/v5/etc/modem.env`, which the bring-up
   sources - a line under `/data`, no partition.
2. The radio cycle of the next-session list (`AT+CFUN=0`, then `AT+CFUN=1`:
   the SIM-ready handler runs again) with `tail -f /data/v5/logs/v5mdfs.log`
   watching for `vendor/etc/md` and `mdfs.open`. A
   `mdfs.open /vendor/etc/md/apncfg/...` line is the table being read. Its
   absence says a cycle does not run the handler, and the question moves to
   the next boot with the knobs of step 1 in place.
3. Then the readback of steps 4 and 5 above, and the experiment itself.
