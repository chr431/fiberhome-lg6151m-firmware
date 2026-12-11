# Static substitution audit: what the vendor components do that V5's do not (SMS/IMS focus)

## Question

The Lead's working hypothesis after four measurement sessions
([sms-ims-331-handoff](sms-ims-331-handoff.md)): the source-built
replacements behave differently from the vendor components in ways the basic
functions did not expose, and one of those differences is why `AT+EMGS`
answers `+CME ERROR: 331` - the modem's IMS stack never registers. Which
behavioural differences exist, static-only, and which of them could touch SMS
send/receive?

## Method

Seven parallel static audits (2026-11-30, 00:50-02:10 local), each one
"vendor component vs V5 replacement" or one business slice, all from the
host: Ghidra 12.1.4 headless pseudocode of 64 vendor binaries plus their
"string -> referencing function" indexes, the vendor kernel image and boot
DTB, the vendor rootfs configuration, and the V5 sources/kernel tree. **No
device access.** Raw extracts, per-slice reports and the tooling are in
(local workstation capture) (untracked;
`README.md` indexes it; `parts/00-lead/notes.md` is the lead's own pass).
Per-slice reports: `parts/01-bootstrap/` (286 lines), `02-fileservice/` (284),
`03-rpc-nvram/` (143), `04-at-mipc/` (625), `05-fh-sms/` (491),
`06-other-daemons/` (558), `07-kernel-dt/` (162). Everything below cites those.

Two tool notes that matter for trusting the negatives: the host `grep` is
ugrep and its recursive multi-pattern form returns nothing silently
(`tools/grep_files.py` is the substitute, after one NUL-handling defect found
and fixed in flight); every load-bearing negative below states which tool
produced it.

## Findings, ranked by relevance to SMS/IMS

### 1. HIGH: the modem's per-PLMN APN table, PLMN names and IMS trust stores are file-service inputs V5 cannot serve

Three independent measurements compose into one picture:

- The modem reads a per-PLMN APN table, the operator-name table and CA
  certificate directories through the file service, on drive `R:`, **at SIM
  ready** (`mod_d2_process_built_in_apn` / `sim_ready_handler` in the modem
  image, `parts/00-lead/md1-r-drive-and-built-in-apn.txt`,
  `md1img` offsets 0x1c43f08-0x1c44678; paths on the `R:` drive:
  `apncfg`, `plmn/TS25/raw_ts25.txt`, `plmn/TS25/custom/custm.txt`,
  `cacerts/tls`, `cacerts/ikev2` - the modem's own separator is a backslash.
  Not at modem start - which is why
  no early-boot capture shows it.
- The vendor rootfs carries exactly that tree:
  `vendor/etc/md/{apncfg,cacerts,plmn}` (768 files, 132 KB;
  `parts/00-lead/vendor-etc-md-manifest.txt`). The conf for this box's
  operator is one line: an IMS-typed, `IPV4V6` APN entry with the full RAT
  bitmask (field order confirmed against the modem's parser strings; the APN
  name itself stays out of git).
- V5's file service maps `R:` to `/vendor/etc/md`
  (`src/v5mdfs/fs_msg.c:152`, pinned `tests/unit/c/test_v5mdfs.c:521`) but
  the V5 image has **no `/vendor` tree at all**
  (`parts/v5-image-alpha.41.dev.3-paths.txt`: 717 entries, none under
  `/vendor`; `tools/wsl_image_list.sh`). Every `R:` open is ENOENT -> -9
  (`fs_serve.c:331-333`). The vendor `ccci_fsd` running as the instrument on
  V5 already logged the miss at boot
  (`parts/00-lead/v5-vendor-fsd-r-drive-failures.txt`: three November boots,
  `fail open /vendor/etc/md/cacerts/{tls,ikev2}: 2`), recorded then as "one
  harmless miss" in [p5-modem](p5-modem.md), the vendor-chain-bootstrap section.
- On top of that, **`v5mdfs` does not implement directory listing**:
  FindFirst/FindNext/FindClose answer -9/-2 always (`fs_serve.c:2109-2135`,
  `2188-2190`), where the vendor lists the directory entry by entry
  (`ccci_fsd@0x408300`). The modem asks FindFirst for the
  `cacerts/tls` and `cacerts/ikev2` directories on `T:` (`misc_data`) about 1 s after its database
  opens on **every** recorded boot (`parts/02-fileservice/cacerts-listing-evidence.txt`)
  - so even the IMS trust store ADR-0048 mounted on `mcf2` is invisible:
  the modem cannot enumerate it. The -9/-2 shape was copied from boots where
  mcf2 was not mounted (`fs_serve.c:2098-2108`); ADR-0048 changed what is
  mounted and nothing else followed. What the request asks for is decoded
  in the follow-up at the end of this document.
- Related, smaller: GetAttributes/GetFileDetail always -9 (same origin), and
  the `mcf1`/`mcf2` mounts differ (vendor: `e2fsck -y` then rw; V5:
  `ro,noload`), so the "mcf2 has no such file" line of
  [modem-ims-netagent](modem-ims-netagent.md) section 2 rests on a `noload` view whose journal state was never measured
  (`02-fileservice` section 5).

Why this is the best explanation available: without its APN table the
modem's data-assist has no `ims`-typed profile for the SIM's operator, so it
never starts the IMS PDN itself - consistent with every observation (no IMS
transaction, no port reservation, no SIP; experiment 2 of session 2 showed an
AT-activated IMS context comes up with P-CSCF addresses and `+CIREG` stays
`2,0,0`, i.e. the modem's IMS stack does not adopt a bearer it did not
start). It does not explain `+CSMS: 0,1,1,1` by itself, and whether the
modem has a built-in default IMS APN that the missing file only overrides is
unknown.

### 2. HIGH (for receive; none for 331): the stock SMS receive path is native MIPC, not AT

Vendor: IND `0x4603` (store status, TLV `0x0100` flag + `0x0102` index) ->
read `0x0607` -> save -> delete `0x0609`; `AT+CNMI` is used by nothing, and
`+CMTI`/`+CMT` appear nowhere in the vendor rootfs
(`04-at-mipc` D2, `05-fh-sms` row 1; censuses in both). V5's receive plan
(handoff section 1: IND `0x4001` + `AT+CNMI` + `+CMTI`/`+CMT`) is the wrong
contract. `0x4001` carries the `+CMTI` text and nothing acts on it on the
vendor side either. The stock sender for the web GUI is
`mn_send_pdu` -> MIPC `0x0605` (PDU), and `AT+EMGS` is the text path of
`mn_send_sms`, which **no stock component calls** (`05-fh-sms` row 2).

### 3. MEDIUM: the netagent's IMS hook, and two wire readings that contradict the record

- The vendor netagent subscribes IND **`0x4A03`** (IMS PDN) and, on
  `pdn_state==1 && apn_type==2`, enqueues an interface configure
  (`libnetagent.so@0x00110b90`). V5's `netagent` lacks it (`06-other-daemons`
  row 6): even a correctly wired V5 netagent would never learn that the IMS
  PDN came up.
- The vendor netagent reads EIF TLV `0x0103` as **MTU** and `0x0102` as the
  **IFDOWN cause** (`@0x001140e0`); V5 has them swapped
  (`netagent.c:81-92`). No effect on the frames seen (both 0), wrong on a
  real MTU or cause.
- The vendor computes the ccmni index as `transIntfId % 100` and **never
  reads `0x0108`** in the EIF path - contradicting the measured correction
  recorded in [modem-ims-netagent](modem-ims-netagent.md) section 3. One of
  the two is wrong; re-measure before trusting either (`06-other-daemons`
  row 5).
- Doc correction: the IMS-state request is `0x0A04` (TLV `0x0100`=0, answer
  TLV `0x0101`), not `0x0907`; `0x0907` is CALL_ANSWER and its constant
  `0x1c` answer was a call-less answer (`06-other-daemons` row 3; the
  "0x0907 answers 0x1c" paragraph in [modem-ims-netagent](modem-ims-netagent.md)
  needs that reading). `0x0601` (TLV `0x0102`==1) is **SMS store ready** -
  that decodes handoff lead 3 (`06-other-daemons` row 2).

### 4. MEDIUM: the clock the modem starts with

Every recorded V5 boot hands the modem `CLIB_TIME` = seconds since boot
(`search-clib-time.txt`, 67 hits; every value 5-16). The vendor kernel reads
the MT6685 RTC at boot; V5's g21 has `RTC_HCTOSYS=y` and **no driver that
provides rtc0** (`07-kernel-dt` section 6), and `scd` - the only component
that pushes AP time/timezone to the modem (MIPC `0x0041` on system-clock
change) - has no V5 counterpart (`06-other-daemons` row 1). The manual
`AT+CCLK=` + radio cycle of session 4 did not test a modem **start** with a
real clock. No stock-kernel boot is on record, so the stock-side value is
unknown.

### 5. MEDIUM, untried modem-side lever: `AT+CSMS=1`

No vendor component ever sends `AT+CSMS=` or `AT+CGSMS=` (whole-rootfs
negative, three tools; `04-at-mipc` D1, `05-fh-sms` rows 5/16,
`06-other-daemons` AT additions). The modem itself carries the switch
(`l5ath_csms_set_req`, `md1img` 0x1cdda08) and its answer format is
`+CSMS: <service>, 1, 1, 1` with the tail constant - so the reading
`0, 1, 1, 1` is the *setting* "SMS over CS", and service 1 (SMS over IMS) is
selectable and has never been tried, by the vendor or by V5. V5 alone sends
`AT+CGSMS=2` persistently (`v5modemd.c:1268`). AP-side this is a non-
difference; as a modem-side lever it is the one untried switch pointing
exactly at the domain that never registers.

### 6. MEDIUM-LOW: the vendor's service-domain settings are conditional, not disproven

`AT+ESRVSTATE=0,0,0,1,0,0` + `AT+ECNCFG` fire at start and on every
data-registration indication **only in registration states 6, 7 or 10**
(SMS-only home/roaming, CSFB-not-preferred roaming;
`mobilenetwork@004162bc`, `05-fh-sms` row 3), and `AT+eimscfg=1,0,0,0,1,1`
fires in the reset-modem branch and on key change (row 4). The hand replays
of session 4 ran in state 2, so their "changes nothing" verdicts covered the
wrong condition. With this SIM on 5G SA the states are not 6/7/10, so these
are probably not the cause here - but the condition was never tested.

### 7. LOW: everything else measured

Latent or non-SMS differences, all recorded in the slice reports: V5's
`v5mdboot` would spawn the **vendor** `ccci_fsd` after the first monitor
event and passes flight-mode stop values (`01-bootstrap` D4/D5); no
supervision/nice/fsck around the chain (D6/D7); codec edge cases - vendor
matches responses by txid only, 16-byte zero-length TLV records, never
retries a sync (`04-at-mipc` D3); the announcement hello is retried forever
by the vendor, once by V5 (D10); long sends are segmented by the vendor's
PDU builder, not by V5's EMGS (`05-fh-sms` row 9); `thermal_core`'s modem
thermal control (REQ `0x0061`) has no counterpart (`06-other-daemons` row 9);
`/proc/ql_rawdata` (the EGMR digits' source) has no driver in the V5 kernel
(`04-at-mipc` D5). The RPC responder and the NVRAM marker pair came out
clean - the three-op surface, the 45-exchange DRDI window and the one-byte
marker contract are equal (`03-rpc-nvram`) - which sharpens where the cause
can be: not there. The kernel plane itself is **equal**: port tables,
channels, queues, flags and minors match entry for entry, and the 17
differing config options are thermal/SSPM diagnostics (`07-kernel-dt`
sections 2-3).

## Conclusion

The audit found one difference with the right shape to explain "the modem
never registers IMS": **the modem's operator APN table, PLMN names and IMS
trust stores are file-service inputs that the V5 image cannot serve** - one
tree absent (`R:`), one directory listing unimplemented (`T:` cacerts), and
a mount choice (`ro,noload`) whose view was never verified. It also
corrected the receive contract (native MIPC, not AT), found the netagent's
IMS-PDN hook, and left two wire readings (TLV MTU/cause, ccmni index) in
contradiction pending re-measurement. Whether the missing APN table is the
whole cause is not established: the modem may hold a built-in default for
this operator, and no stock-firmware reference reading exists yet.

## What the next session should do, cheapest first (no SMS without the operator's designated test number)

Read-only, no approval needed beyond a normal session:

1. `grep -E "op=0x101[0234]|op=0x1010|op=0x1025|vendor/etc" /data/v5/logs/v5mdfs.log`
   - confirms findings 1 (D1-D3) on the running image without a restart
   (`02-fileservice` section 6).
2. `dumpe2fs -h /dev/block/mcf1_a /dev/block/mcf2_a` - "clean" and no
   needs-recovery means `noload` equals the vendor's view; otherwise copy
   each 8 MiB partition to RAM, loop-mount the copy read-only so its journal
   replays there, and diff the listings (same section).
3. `refprobe` (RAM-only helper from (local workstation capture)):
   subscribe IND `0x4603` on a free port - reuse the frame V5's own channel
   builds (`mipc_chan_register_ind`, `src/libmipc/mipc_chan.c:453`, payload
   from `mipc_sub_payload`) - and read the modem's answer to `0x0A04`
   (TLV `0x0100`=0) - the IMS registration state the handoff never read
   (finding 3; handoff lead 3 decodes as finding 3's `0x0601`).

Device-write tier (each needs its own Lead approval; **a hard reboot or
power cycle needs a separate explicit notice**):

4. RAM-only serving of the `R:` tree needs a mount point the shipping image
   does not have (`/vendor` on a read-only squashfs cannot be created), so
   the honest test is image-level: an image that stages the empty
   `/vendor/etc/md` directory and mounts/copies the tree from p39 at run
   time (`02-fileservice` section 6 point 4; ADR-0003 and the
   vendor-components registry own the p39 rule). The file service resolves
   every request with a plain `open()` at call time, so nothing else blocks
   it. Alternatively, inside ADR-0010's attended window: the vendor
   `ccci_fsd` from p39 in a mount namespace rooted at p39.
5. The modem restart that would follow (a radio cycle re-runs the SIM-ready
   handler; the databases are read at modem start only) - read back
   `+CGDCONT?`, `+CIREG?`, `+CSMS?` and watch `0x4001`/`0x4A03`.
6. `AT+CSMS=1` with readback (modem RAM; finding 5). A send attempt is only
   for when the operator's designated test number is at hand.
7. The stock-firmware reference reading (`AT+CSMS?`, `+CIREG`, `CLIB_TIME`
   in dmesg) whenever slot B is next brought up - it decides findings 1, 4
   and 5 at once.

## Follow-up, 2026-11-30: three read-only checks, and the image they made

Before the first image that carries finding 1, the read-only tier above was
run on the box as it stood (`alpha.41.dev.2`). The raw record is
(local workstation capture).

- **The two databases carry ext4's needs-recovery flag, and it changes no
  file.** `mcf1` (p7) and `mcf2` (p8) both answer a valid superblock with the
  incompat bit `0x4` set (`pre/sb-p7.b64`, `pre/sb-p8.b64`): the vendor's last
  writer left a journal that the vendor's `e2fsck -y` replays at every boot
  and `ro,noload` never does. Both partitions were copied to the host and
  `e2fsck -fy` run on the copies: p7 has one file before and after, p8 328,
  with the names, sizes and modes identical and one directory a block larger
  (`mcf-views-offline.txt`, `p7-view-*.txt`, `p8-view-*.txt`). The `noload`
  view is the vendor's view on this box: the names that answer -9 are not on
  the partition, and [ADR-0048](../adr/0048-modem-configuration-databases.md)'s
  mount stays as it is.
- **The modem's FindFirst request is decoded** (`pre-state-readonly-1.txt`,
  the `v5mdfs.log` of the running box): the `misc_data/cacerts/tls`
  directory on `T:` with the pattern `*.*`, in four packets - the pattern in
  UTF-16, the attribute byte every listed entry
  must have (1), the byte it must not have (0), and the room for the name
  (0x80) - and the same for `R:` and the two `ikev2` directories. In the
  vendor daemon the read-only bit is set for a path whose permission bits are
  read bits and nothing else (`ccci_fsd@0x4081a0`, disassembly), and every
  certificate on `mcf2` and in the vendor rootfs is `-rw-r--r--`. So the
  stock firmware lists nothing there either: it answers -6, "no more files",
  where V5 answered -9, "no such file" - a different statement to the modem
  and the same empty result. Finding 1 overstated the listing: the one V5
  could not serve is empty on the vendor firmware too.
- **The attribute of a path was the answer that was wrong.** 0x1010 is asked
  27 times a boot - nine RAWOTA and SAR table names under each of `mdota/`,
  `mdota2/custom/` and `mdota2/mtk_default/` - and 0x1025 once, for
  `mtk_default` on `T:`; V5 answered -9 to all 28. For the nine under `mdota/`
  that is also the vendor's answer (`mcf1` holds `reserved.txt` and nothing
  else); for the names that are on `mcf2` the vendor's answer is 0 or 0x10,
  and a file's times are not -9.

`5.0.0-alpha.41.dev.4` carries both halves of finding 1: the five path
queries as the vendor serves them (`src/v5mdfs/fs_serve.c`, walked by
`tests/unit/c/test_v5mdfs.c`), and the operator data bound read-only from p39
([ADR-0049](../archive/adr/0049-modem-operator-data.md)). It carries nothing of
findings 2 to 6. For finding 2 the stock contract is now read off the binary,
for whoever writes the push receiver: indication `0x4603` carries the store
flag in `0x0100` and the message index in `0x0101` (`ql_ril_service@004359d0`);
the read is `0x0607` with `0x0100`=0, `0x0101`=5, `0x0102`=index, answered by
`0x0100` (format), `0x0103` (count) and `0x0104` / `0x8104` (264 B struct;
static `@00420e7c` noted `index` at +0, TP length at +2, class at +4, status
at +6, PDU from +8, whereas live `alpha.41.dev.4` capture `exp6-0607-cmgl-raw.log`
measures `+0` u16 LE index, `+2` u8 `tp_len`, `+3` u8 status `0x01`, `+4..+7`
`fe 00 00 00`, PDU from `+8` matching `AT+CMGL=4` byte-for-byte); the delete is
`0x0609` with `0x0100` the flag and `0x0101` the index (`@0041d9b0`). Until one
exists a message that arrives is read with `v5modemd`'s `sms list`, which polls
the store the modem writes it to. How the session reads the image is section 9
of [sms-ims-331-handoff](sms-ims-331-handoff.md).

First boot of that image (2026-11-30 11:08 local, read back for six
minutes): the tree is served and the listing works - the modem walks the
IKEv2 certificate directory entry by entry - and IMS is still not
registered: `+CIREG: 2,0,0`, `+CSMS: 0, 1, 1, 1`, one PDP profile. The modem
has not been seen opening the operator's conf; the boot's first 15 s of
file-service log are trimmed away, and nothing reached the service between
19 s and 195 s. Whether the modem reads the table at all was the open
question at morning pause.

Follow-up the same evening on `alpha.41.dev.4`
([modem-ims-netagent](modem-ims-netagent.md), (local workstation capture)):
an `AT+CFUN=0/1` cycle triggered no `R:` open, and `MIPC 0x0041` (48 B UTC,
1 ms ack, surviving `CFUN=0/1`) fixed `AT+CCLK?` without registering IMS.
Instead, `0x0A02` showed the modem booted with IMS disabled (`[0,0,0,0,0,0]`),
sending **MIPC `0x0A00`** (`[01,00,00,00,01,01]`) immediately enabled it
(`0x4302` `402`, `0x4A03` `pdn_state=1` with IPv6 P-CSCF TLVs `0x7ffe`/`0x7fff`,
`0x4A01` registered, `+CIREG: 2,1,5`, `+CGDCONT` `"ims"`), and `AT+CSMS=1`
switched the SMS domain (`+CSMS: 1, 1, 1, 1`), both persisting 5+ min. Live
send remains deferred pending an operator test number.
