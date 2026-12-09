# SMS has no domain under V5: the netagent's contract, the modem's missing databases, and what is still open

## Question

On 2026-11-29 SMS send was brought up through `v5modemd` over the MIPC AT
channel (`0x0003`). On 5G NR SA (PLMN `46015`) `AT+EMGS` fails with
`+CME ERROR: 331`, and it fails the same way on LTE. The modem reports no
SMS-capable domain - `+CSMS: 0,1,1,1` on both RATs - because its IMS stack
never registers (`+CIREG: 2,0,0`, `+QCFG:"ims",0,0`). What does the AP have
to provide for that, and which of it does V5 lack? The first answer, "the
MIPC netagent", was measured the same evening and is not the whole of it.

## Evidence

Raw logs and the probe scripts are in (local workstation capture)
(`logs/` and `scripts/` from the first session, `logs2/` and `scripts2/` from
the second); the state at the second pause is
[sms-ims-331-handoff](sms-ims-331-handoff.md).

### 1. What the modem says, with everything below in place

Measured on `5.0.0-alpha.41.dev.3` (the databases of section 2 mounted at
boot), the corrected netagent running under trace, the firewall opened for
NDP on `ccmni*` and for the hairpin, and IPv6 forwarding on - all RAM-only
except the mounts:

| Reading | LTE (`+COPS: 0,2,"46015",7`) | 5G SA (`+COPS: 0,2,"46015",11`) |
|---|---|---|
| `AT+CIREG?` | `2,0,0` | `2,0,0` |
| `AT+QCFG="ims"` | `"ims",0,0` | `"ims",0,0` |
| `AT+CSMS?` | `0, 1, 1, 1` | `0, 1, 1, 1` |
| `AT+C5GUSMS?` | `0, 1` | `0, 1` |
| `AT+EIND?` | `128` | `128` |

- The format string behind `+QCFG:"ims",0,%c` has a literal first field: the
  readback is a registration state, and there is no NV "IMS switch" in it.
- `AT+C5GUSMS=1` answers `OK` and reads back `0, 1` unchanged; the range is
  `(0-2),(0-1)`.
- The vendor's `mobilenetwork` sequence (`AT+ESRVSTATE=0,0,0,1,0,0`,
  `AT+ECNCFG=1,0,0,0,0,0`, `AT+EIMSCFG=1,0,0,0,1,1`,
  `AT+ECFGSET="user_agent",...`) answers `OK` four times and changes nothing;
  `AT+ESRVSTATE?` and `AT+ECNCFG?` are not readable (`+CME ERROR: 100`).
- An airplane-mode cycle (`AT+CFUN=4`, `AT+CFUN=1`) raises no interface event
  at all. An ME functional reset (`AT+CFUN=0`, `AT+CFUN=1`) raises
  `+ESIMS: 0,0`, `+ESIMS: 1,29`, an IFDOWN and - about 30 s later - an IFUP
  for the internet bearer, on a new transaction and whatever `ccmni` index
  TLV `0x0108` names (3, 1 and 3 across the evening). No IMS transaction, no
  port reservation request and no SIP on any `ccmni` was ever seen.
- MIPC `0x0907` (`MIPC_IMS_GET_STATE_REQ`, the request `libqlvoice.so` makes)
  answers `0x1c`; the library only prints the number. `0x0601` (empty)
  answers result 0 with TLVs `0x0111=4`, `0x0102=1`, `0x0104=0`, `0x0105=4`,
  against `+CPMS: "MT",0,100`; not decoded.

### 2. The databases the file service was not serving

The vendor fstab mounts `/dev/block/mcf1` at `/mnt/vendor/mdota` and
`/dev/block/mcf2` at `/mnt/vendor/mdota2`; V5's bring-up mounted four NVRAM
views and left both. At every modem start MD1 opens six database names
under each of `mdota/`, `mdota2/mtk_default/` and `mdota2/custom/` - eighteen
opens, `MTK_OTA.mcfota`, `MTK_OPOTA_SBPID_388.mcfopota`,
`MTK_OPOTA_GENERAL.mcfopota`, `MTK_OPOTA_SBPID_0.mcfopota`,
`MTK_NWOTA_SBPID_388.mcfnwota` and `MTK_NWOTA_GENERAL.mcfnwota` - and on
`alpha.41.dev.2` every one answered `-9`. On `alpha.41.dev.3`, with
[ADR-0048](../adr/0048-modem-configuration-databases.md) applied, the names
the partition holds were served: OPOTA 388 `want=1028 got=1028`, the custom
OPOTA GENERAL `568`, NWOTA 388 `8`, `96`, `4000`, `4104` bytes; the rest
still answer `-9`, because `mcf2` has no such file. The PDP context table
then came from the databases (one `IP` profile at one start, one `IPV4V6`
profile at another; the APN names stay out of git). IMS did not register
either way.

The databases are read at modem start only: mounting them on a running box
and resetting the ME reads none of them.

### 3. The vendor netagent's contract (`libnetagent.so`, which carries its symbols)

| Fact | Source | Value |
|---|---|---|
| subscriptions | `registerMdEvent` | IND `0x4302` (SIM types `0x10` and `0x20`), `0x4006`, `0x4401`; CMD `0x8303` |
| IFUP TLVs | `onEifIndCallback` | `0x0100` transaction id (u32), `0x0101` event (u8), `0x0102` MTU (u32), `0x0103` cause (u32), `0x0104` v4 count (u8), `0x0105` v4 block (12 B: address at +4, gateway at +8), `0x0106` v6 count (u8), `0x0107` v6 block (24 B: address at +4) |
| IFDOWN TLVs | same | `0x0102` is the cause |
| events | same | 0 IFUP, 1 IFDOWN, 4 MTU; 5 logs "ifchange ... not support" and is dropped |
| confirmation | `confirmInterfaceUpToMd`, `confirmInterfaceDownToMd`, `confirmNoRaToMd`, `confirmIpUpdateToMd` | msgid `0x0313`, header type = the SIM type, a counted txid; TLV `0x0100` transaction id, `0x0101` cmd: 0 IFUP, 1 IFDOWN, 2 IP address update, 4/5 "no RA"; `0x8102` a 32-byte block (`u32` length, the address, `0xffffffff` at +28 for a SLAAC address) |
| port reservation | `confirmTcpUdpRsvnToMd` | `0x8304` with the request's txid and type; `0x0100` transaction id, `0x0101` action, `0x0102` result |
| address type | `getIpAddrTypeFromMdMsg` | 0 none, 1 v4, 2 v6, 3 v4v6, from the two counts |
| TLV identity | `libmipc_msg.so`, `mipc_msg_add_tlv` | `tag & 0x7fff`; bit 15 is a type flag |

Two things the first netagent here had wrong and the box corrected: TLVs
were compared on all 16 bits, so `0x0105`/`0x0107` never matched the
`0x8105`/`0x8107` the vendor code asks for and no address was ever
configured; and the `ccmni` index was taken as `transaction id % 100`, which
`1601` on ccmni3 and `1702` on ccmni2 disproved - it is TLV `0x0108`.

The `0x0314` answer is the constant `21`: the same for a live or a bogus
transaction id, any cmd, txid `0` or `0xffff`, type `0x10` or `0x20`, and an
empty payload. It is not a verdict on the confirmation, and the vendor
library never reads it.

### 4. Unsolicited AT lines

`atcid`'s "listen URC" is `mipc_msg_register_ind(sim, 0x4001, cb)` and the
handler takes TLV `0x8100` (`0x0100` by key) as the line. Measured: a port
that subscribes `0x4001` receives `+ESIMS: 0,0`, `+ESIMS: 1,29`,
`+EIF: <id>, ifup|ifchange|ifdown, ...` while they happen. So new-SMS
indications (`+CMTI`, `+CMT`) have a channel on any V5 port that subscribes;
`AT+CNMI?` reads `0,0,0,0,0` today and nothing in V5 sets it.

### 5. What cannot be done on a live box

Releasing `/dev/ccci_monitor` stops MD1 (`v5mdboot.c`), and re-running the
image's bring-up afterwards left MD1 at `md1:2`, then at `md1:1`, with the
previous boot's `v5rpcd`/`v5mdfs` still holding their nodes and then after
they were ended too. One soft reboot restored `md1:4` each time. A change
that has to be read at modem start is an image-level change; a RAM-only
mount plus a reset is not a way to test it.

### 6. Static: what the vendor userspace does for IMS, and one fact from V4

- `mobilenetwork` sends the sequence above and `AT+eimscfg=1,0,0,0,1,1` or
  all zeros by its `volte_switch`, reads SIM files (`AT+CSIM`,
  `AT+CRSM=176,...`) and calls `ql_ia_apn_set`.
- `mtk_ia <apn> [rat [radio [pdp [roam]]]]` (defaults `internet 21 2 3 3`)
  queries registration (`0x0405`), sends `MIPC_APN_SET_IA_REQ` `0x0101`
  (`0x0101` 100 B APN, `0x0102`/`0x0103` PDP types, `0x0104` auth type,
  `0x8105`/`0x8106` 64 B credentials, `0x0107` `0xffffffff`, `0x0108` 1),
  then `0x0403` radio off and on and waits for IND `0x4405`. V5 sends none
  of it; the modem's attach APN is already the network's (`0x0103`, count 1).
- No vendor binary mentions `EIMSPDN`, `EIMSESS` or `C5GUSMS`: the
  `+EIMSPDN` handshake of `md1img_a` is not something the vendor userspace
  answers.
- V4's record (`lg6151m-public/docs/ARCHITECTURE.md`, `CLM-RIL-ZERO`): under
  the vendor firmware, with `ql_ril_service`, `netd`, `submonitor` and
  `netagent` all retired, `AT+EMGS` delivered a real SMS. The netagent is
  not what makes sending work there.

## Conclusion

`+CME ERROR: 331` is the modem saying it has no domain to send an SMS over:
its IMS stack never registers, on LTE or on 5G SA, and it does not take
5G-SA SMS over NAS either (`+CSMS: 0,1,1,1`). Two AP-side gaps are found and
closed as candidates:

- the modem's configuration databases were never mounted; they are now
  ([ADR-0048](../adr/0048-modem-configuration-databases.md)) and the modem
  reads them - necessary for any further work on IMS, not sufficient for
  registration;
- the netagent was wrong on the wire in two places and is now the vendor's
  contract ([ADR-0047](../adr/0047-modem-ims-netagent.md)) - correct as a
  component, and not what was missing.

What was still missing is **now identified and proved live** (see the
2026-11-30 evening resolution below); the paragraphs immediately following
preserve the 2026-11-29 state and the static-audit addendum for traceability.
At the 2026-11-29 close, every AT-level switch the vendor
binaries name had been said to this modem - the vendor's own sequence
by replay, and on 2026-11-29 the stock daemons themselves run on slot A
under a trace ([sms-ims-331-handoff](sms-ims-331-handoff.md), sections 6
and 7): `mtk_ia` is the attach-APN tool, `atcid` writes one modem field at
every start, and the rest of the stock vocabulary, replayed line by line,
does not move `+CSMS` or `+CIREG`. What remained to explain on 2026-11-29 was
what runs at modem start (`ccci_mdinit`, `nvram_daemon`, `ccci_fsd`, all three
replaced by V5), the daemons that need `ubusd` and `cfgmgr` to get past
their first line, and the network; the Lead states the SIM is known good.

2026-11-30 addendum, from the static substitution audit
([substitution-audit-2026-11-30](substitution-audit-2026-11-30.md)): two
readings above are superseded - the IMS-state request is **`0x0A04`** (TLV
`0x0100`=0, answer TLV `0x0101`), not `0x0907`, whose constant `0x1c` answer
was a call-less CALL_ANSWER answer; and `0x0601`'s TLV `0x0102`==1 is **SMS
store ready**, not a storage count (handoff lead 3 is decoded). Section 3's
IFUP TLV table and ccmni rule are contradicted by the vendor library's static
read (TLV `0x0103` is the MTU and `0x0102` the IFDOWN cause; the ccmni index
is `transIntfId % 100` with no `0x0108` read in the EIF path) - re-measure
before trusting either. The vendor netagent also subscribes IND `0x4A03`
(IMS PDN) and configures the interface on `pdn_state==1 && apn_type==2`,
which V5's netagent lacks. The audit's ranked findings and the next-session
list are in the audit document.

### 2026-11-30 evening resolution: live IMS, UTC clock, and MIPC SMS read (`5.0.0-alpha.41.dev.4`)

Run on `5.0.0-alpha.41.dev.4` (PLMN `46015`, 5G SA `+C5GREG: 0,1`, raw logs
and probe scripts under (local workstation capture)):

1. **IMS enable and registration root cause (`exp4-ims-cfg-csms.log`,
   `exp5-post-ims-sms-read.log`).** The modem booted with `0x0A02`
   (`ims_get_config`) TLV `0x0100` (6 B) all zeros (`[00,00,00,00,00,00]`),
   `0x0A04` (`ims_get_state`) unregistered (`0x0101=0`), `+CIREG: 2,0,0`,
   `+QCFG:"ims",0,0`, `+CSMS: 0, 1, 1, 1`, and no `ims` PDN. Earlier AT-only
   `AT+EIMSCFG` replays missed the native MIPC configuration path: sending
   **MIPC `0x0A00`** (`ims_set_config`, `type=0x10`, TLV `0x0100`=u32 `0`, TLV
   `0x0102`=6 B `[01,00,00,00,01,01]`, without `netagent` running) answered
   `0x0A01` (`0x0000=0`) and read back `[01,00,00,00,01,01]` in `0x0A02`.
   Within ~5.4-5.9 s on `/dev/ttyCMIPC14` IND trace:
   - `0x4302` EIF `ev=0` (`IFUP`, `trans_if_id=402`, link-local IPv6, `0x0108=3`,
     `0x0103=0`) followed +0.035 s later by `0x4302` `ev=5` (`ifchange`, global
     IPv6 `/64` prefix, `0x0108=2` on the same transaction `402`), confirming
     `transIntfId % 100` (`ccmni2`) while `0x0108` changes mid-transaction.
   - `0x4A03` (`IMS_PDN` IND) fired during IMS PDN activation with
     `0x0102` (`pdn_state`) = `1`, `0x0103` (`apn_type`) = `2`, `0x0104`
     (`if_id`) = `402`, plus two 16 B IPv6 P-CSCF address TLVs (`0x7ffe`,
     `0x7fff`).
   - `0x4A01` (`IMS_STATE` IND) converged to `0x0101=1` (registered), `0x0102=5`,
     `0x0106=0xff`, with `0x0105` URIs populated; readbacks moved to
     `+CIREG: 2,1,5`, `+QCFG:"ims",0,1`, and `+CGDCONT: 1,"IPV4V6","ims",...`.
   - `AT+CSMS=1` then answered `+CSMS: 1, 1, 1` and read back
     `+CSMS: 1, 1, 1, 1` (with `+CGSMS: 2`). All states persisted 5+ min
     later (`exp5`). Live MO SMS send (`AT+EMGS` / `0x0605`) was **not**
     attempted (waiting for an operator-designated test number), so row 53 stays
     as it is until send/receive are exercised end to end.
2. **Negatives ruled out first (`at-ims-state-1345.txt`, `exp1`, `exp2`, `exp3`).**
   - `AT+CFUN=0`/`1` (`exp1`) triggered zero `R:` (`/vendor/etc/md`) opens in
     `v5mdfs.log`; active SBP reads (`exp4`) show
     `SBP_L5_SEND_EIMSCFG_AUTO=1`, `SBP_ALLOW_NULL_APN_FOR_ADDITIONAL_PDN=1`,
     and `SBP_DISABLE_MO_SMS_OVER_PS=0`.
   - Modem UTC clock push **MIPC `0x0041`** (`exp2`/`exp3`): a partial 13 B
     payload timed out (`exp2`), whereas the full 48 B payload (`type=0x10`, six
     `u32` LE UTC TLVs `0x0100..0x0105`: year, month `1..12`, mday, hour, min,
     sec) answered `0x0042` (`0x0000=0`) in 1 ms, moved `AT+CCLK?` from
     `"70/01/01,00:14:06+00"` to `"26/11/30,06:30:36+00"`, and survived
     `AT+CFUN=0`/`1` (`"26/11/30,06:34:18+00"`). Setting the clock alone did not
     register IMS.
3. **Native MIPC SMS read cross-check (`exp5`, `exp6-0607-cmgl-raw.log`).**
   - `0x0601` (`type=0x10`) returned `0x0000=0, 0x0111=4, 0x0102=1, 0x0104=1,
     0x0105=4`. `0x0607` (`0x0100=0` PDU mode, `0x0101=5` index read, `0x0102`
     u16 slot) returned empty on slots `0` and `3` (`0x0103=0`; slot `3`
     `0x0000=0x1e`) and 296 B frames on slots `1` and `2`, matching
     `AT+CMGF=0; AT+CMGL=4` (`+CMGL: 1, 1,, 24` and `+CMGL: 2, 1,, 24`)
     byte-for-byte.
   - Live `0x0608` TLV `0x0104` (264 B) layout: `+0` u16 LE slot index, `+2` u8
     `tp_len` (`24`), `+3` u8 message status (`0x01`), `+4..+7` `fe 00 00 00`,
     `+8..` raw SMS PDU starting with `sca_len`.
4. **The uncommitted Step 1 `netagent` WIP, read against the vendor library.**
   The first reading of this item called `na_handle_ims_pdn` a contradiction:
   it treats `0x4A03` with `pdn_state == 1 && apn_type == 2` as a teardown
   (`na_clear_iface` + a confirmed interface down), while `exp4` had the
   indication fire on the IMS PDN's *activation*. The decompile settles it,
   and the WIP was right: `onImsPdnIndCallback` (`libnetagent.so@0x00110b90`)
   enqueues command `0x66` for exactly that condition, and `handleEvent`
   (`@0x0011d150`) dispatches `0x66` as `configureNetworkInterface` with its
   **down** argument (`@0x0011aca0`: `setNwIntfDown`, `resetNwIntfMtu`,
   `confirmInterfaceDownToMd`), the branch that logs "It doesn't need to
   setup ccmni for ims". So `pdn_state` 1 is the IMS PDN active, and the
   vendor's answer is to take the AP-side ccmni down again - MD1 runs its
   IMS stack itself, as `exp4` showed by registering with the ccmni down.
   The handler stays, behind two guards the vendor did not need: no
   interface write while the dial chain's marker is absent, and never a
   clear of the bearer `wan.map` names. `0x4A01`/`0x4A03` stay on SIM type
   `0x10` only, as the vendor subscribes them (`registerMdEvent`), and the
   P-CSCF addresses (`0x7ffe`/`0x7fff`) are logged by the trace and not
   used.

### 2026-11-30, late evening: the product code, on the box as it stood

The same evening the measurements above became code, and went on the box
as it stood first (`alpha.41.dev.4`, the candidate at `/data/v5/dev/v5modemd`,
device lock held): (local workstation capture).

- **What the code is** ([ADR-0047](../adr/0047-modem-ims-netagent.md), items
  3 to 6). `mdsvc.c` holds the MIPC codecs of IMS, the clock and the SMS
  store, and the IMS decision as a function with no I/O; `netagent_run.c`
  serves it with one request of its own in flight at a time, so a poll that
  waits for an answer never drops an indication that arrives beside it;
  `sms_pdu.c` is the default alphabet both ways, SMS-SUBMIT in concatenated
  parts, and SMS-DELIVER into the fields `sms_reassemble()` already groups;
  `v5modemd`'s three SMS verbs try the native request first and the form
  proved on this box first behind it. `at_query_ex` searches its result code
  by length (`v5_mem_find`): an answer that carries a NUL ended `strstr()`'s
  view of it early.
- **Host, first**: `test_sms_pdu` (72 checks) and `test_mdsvc` (81) on the
  captured frames, clean under the address and undefined-behaviour
  sanitizers; `test_netagent` carries the two `exp4` frames. Writing them
  found five defects in the first draft of the codec - the address fill
  nibble, a missing terminator in the unpacker, the header written twice
  into a concatenated part, a 7-bit part's user data stepped past its
  header before its septets were counted, and the UDH's total and sequence
  read one octet early - and the box found a sixth: the zone field of the
  service centre time stamp is semi-octet inverted like the rest of it
  (`0x23` is +32 quarters, not +23).
- **Rung 2, two rounds** (`rung2-netagent-start-1.txt`, `-2.txt`,
  `rung2-sms-list-1.txt`, `rung2-poststate.txt`). The candidate netagent,
  started by hand on port 3: every subscription accepted, IND `0x4603`
  among them; `modem clock <- 2026-11-30 13:24:32 UTC (the netagent started)`
  answered `0x0042` result 0; `0x0A04` read `IMS registered`; `AT+CSMS?`
  read `+CSMS: 1, 1, 1, 1`; the state re-read every 15 s; `stopped` on
  SIGTERM. `sms list` through `0x0607` returned the store's two messages
  with the sender, time and text the text-mode reader returned, in 0.04 s,
  and with the sender in E.164 (`+...`), which the text mode dropped - the
  reply button's destination. The send verb's refusals (bad number, empty
  text, nine parts' worth) exit 2 without a request. The bearer was
  `ccmni1 wwan0` before and after (`10.8.181.40/28`), and 3 of 3 pings left
  the uplink after the round.
- **Two defects the box found in the runtime**: the clock-step timer was
  created with `TFD_TIMER_CANCEL_ON_SET`, a flag of `timerfd_settime` -
  `timerfd_create` refuses it (`no clock-step timer: Invalid argument`).
  It is now created with `NONBLOCK | CLOEXEC` and armed as an absolute
  timer with both flags; a host probe and the box then agreed: a set of the
  clock makes the read answer `ECANCELED`. Second round: the AP's clock
  stepped one second by hand, and the log read `modem clock <-
  2026-11-30 13:28:20 UTC (the system clock was set)`, `AT+CCLK?` one
  second behind the box's own `date`.
- **Not measured at rung 2**, because each needs a modem start or a second
  phone: the IMS decision's cold path (`0x0A02` all zeros, the write, the
  read-back, the registration six seconds on), a live send, and a message
  arriving. The cold path is the image's first boot; the other two are the
  operator's test.

### 2026-11-30, night: the first boot of `5.0.0-alpha.41.dev.5`, and one reattach

The image built from `85f948b` (clean) went on by the update chain at
21:42 local (audit at the down bar 62.2 s, 44 ok / 0 down / 3 unknown,
committed). Evidence (local workstation capture)
(`post-deploy-*.txt`) and (local workstation capture).

- **The boot** (`post-deploy-netagent-log.txt`). The supervisor starts
  the netagent at 33 s, before NTP has set the clock. Every subscription
  is accepted. The first `0x0A04` reads registered: the configuration
  written the evening before survived the modem's start, so no write was
  due. `AT+CSMS?` reads service 0 - **the SMS domain is back at 0 after
  every modem start**, while the IMS configuration is not - and
  `AT+CSMS=1` answers `+CSMS: 1, 1, 1`. At 44 s, the clock still at 1970
  until then, `v5timed` steps it and the netagent hands it over (`the
  system clock was set`, result 0). Two minutes in: `+CIREG: 2,1,5`,
  `+QCFG:"ims",0,1`, `+CSMS: 1, 1, 1, 1`, `+CGDCONT: 1,"IPV4V6","ims"`,
  the modem clock equal to the box's, a native `sms list`, the bearer on
  `ccmni2` and 3 of 3 pings out.
- **The reattach** (`post-deploy-reattach.txt`, `-2.txt`): `v5modemd
  reattach`, a `CFUN` cycle, under the lock - the path of an MD1-owned
  interface had never run with the netagent subscribed. `CFUN=0`: the
  state reads not registered, `0x0A02` reads **all zeros again** (the
  configuration does not survive a flight-mode cycle, only a start), the
  write and the read-back follow within 2 ms, `0x4A03 pdn_state=0` is
  correctly not acted on, and the two IFDOWNs (`101`, `202`) are
  confirmed. `CFUN=1`, twelve seconds on: `EIF if=301 (ccmni1) ev=0`, a
  link-local address - the netagent configures the ccmni and confirms
  IFUP; `ev=5` arrives with the global prefix and is dropped, as the
  vendor does; **`0x4A03 pdn_state=1 apn_type=2 if=301`** takes the ccmni
  down again and confirms IFDOWN; `IMS registered` 0.5 s later. The
  re-dial then lands on `402` -> `ccmni2` inside the dial chain's window
  (the marker absent: confirm only), the bearer returns on `10.3.161.90/30`,
  3 of 3 pings out. Afterwards `ccmni1` is down with no address and table
  1000 empty. `AT+CSMS?` still reads 1 - the domain survives a `CFUN`
  cycle; only a modem start resets it.
- **Still not measured**: a live send, and a message arriving.

### 2026-11-30, night: the operator's test, the fifteen seconds, and the PDU the modem takes

The operator tested `5.0.0-alpha.41.dev.5` from the GUI with a second
phone. Receiving works in both alphabets, about a second after the phone
sends (the message's own time stamp 21:58:11, `SMS received` logged at
21:58:12.4). Sending works, but each send took 15.5 to 16.3 s, and the
second one restarted the web daemon. Evidence
(local workstation capture): the box's own log of the
test (`user-test-region-1.txt`), a timing probe built from the repository's
libmipc and SMS codec (`sms_exp.c`, one log per experiment), and the
health incidents of the restart.

1. **What the two sends were.** `sms send ... via=mipc-sms-pdu (refused)`,
   `MIPC 0x0605 refused (result 2163201); asking AT+EMGS`, then `sms send
   ok ... rsp=+CMGS: 39 OK` 16.3 s later (15.5 s for the second). Neither
   went natively: both took the text fallback.
2. **The fifteen seconds were the daemon's own.** The probe found every AT
   answer in 1 to 11 ms, and every answer NUL-terminated with the CRs after
   the result code: `AT+CMGF=0` answers `OK\r\n\0`. `at_query_ex` searched
   for `\r\nOK`, `\nOK` or a two-byte `OK`; none of the three matches, so
   each such command polled to its 3 s deadline. The text path is five of
   them (`CMGF=1`, `CGSMS=2`, `CSMP`, `CSCS`, `CMGF=0`) around an `AT+EMGS`
   the modem answers in 400 to 520 ms: fifteen seconds of waiting for half
   a second of sending. Every AT set command in the daemon paid the same
   (`AT+CMGF`, `AT+CFUN`, `AT+ERAT`). The netagent's own copy had been
   given `OK\r` the evening before; the daemon's had not. One rule now
   (`v5_at_final`), with the measured forms as its host test.
3. **The native request is refused by this modem.** `0x0605` answers in
   1 to 17 ms (once 859 ms): TLV `0x0106` = 3, TLV `0x0000` =
   `0x00210201`, no message reference. The low half is 513 - the
   `+CMS ERROR: 513`, "not able to send", that PDU-mode `AT+CMGS` gives a
   PDU it will not take. The same answer with: port 12 and the telephony
   port 10; `AT+CSMS` at 1 and at 0; the service centre in front of the
   PDU; first octets `0x21`, `0x11` and `0x01`; DCS `0x00`, `0x08` and
   `0x0A`; message reference 0 and 1; the length field one over and one
   under; header type `0x10` (`0x00` and `0x20` answer 21, the code every
   confirmation gets). The request is parsed: format 6 answers 104 at
   once, and the TPDU without its service-centre octet answers 500. The
   stock service
   (`ql_ril_service@0041b6b4`) builds exactly this request, and nothing on
   record says the stock firmware's own sender ever got it through.
4. **The PDU the modem takes.** Through `AT+CMGS=<length>` the first octet
   decides. `0x01` - a submit with nothing else - is taken, GSM 7-bit and
   UCS2, in 400 to 500 ms. Refused at once with `+CMS ERROR: 513`: `0x21`
   with any validity period tried (`00`, `47`, `AA`), `0x11` with a status
   report requested, and `0x41` with a user-data header. With the service
   centre in front of the PDU every form answers `+CMS ERROR: 0`. Text mode
   is taken too (`AT+CMGS="<da>"`, 450 ms), and `AT+EMGS` refuses a body of
   200 characters (`+CME ERROR: 0`): there is no long message from the AP
   on this modem, so a text is one message.
5. **Two finds on the way.** The alphabet verdict returned a count and the
   verdict in one integer, so a one-character text in the alphabet read as
   UCS2 (`x` went out as UCS2, `message_ref` 51). And the capital letters
   are not in the GSM alphabet - the codec is right, a text with them is
   UCS2 of 70 characters - but the page's counter said 480 for any ASCII;
   it says what the daemon will do now.
6. **What else the session met.** One `AT+CSCA` write, a slip of a probe
   batch, put a made-up address up for about two minutes; the address read
   at the start was written back and read back equal
   (`exp-08b-csca-restore.txt`). One `v5modemd sms list` answered `used 3,
   messages []`; twelve in a row afterwards, and every one since, answered
   the three messages. The web daemon: `web.serve` read `age_ms=17202` at
   13:58:43 UTC and asked for its restart (incidents 1328 to 1331); the
   daemon did not stop inside its 3 s and was killed, while the SMS child
   finished and logged `sms send ok` at 13:58:47.795. A send of the same
   length from the command line keeps the marker on its 5 s cadence
   (`marker.log`), and a GUI send is a forked child (ADR-0034): the stall
   was not reproduced, and is open.

**Still open**: why the serve loop stopped turning once during a GUI
send; whether any modem build takes the native request; long messages,
which need the header this modem refuses. `AT+CSMS` at 0 refuses the
native request the same; whether the service is what lets a message *in*
was never isolated - the operator's receive test ran at 1, where the
netagent keeps it.

### 2026-12-01, after midnight: the operator's phone got eight of the fifteen

The operator reported, at 23:49 local on 2026-11-30: of the fifteen test
messages of the session the phone got eight, the first at 22:29 and the last
at 23:11, and none of the ones after that; and a message the operator sent
from the GUI at 23:40:32 - "sent" in 1.4 s - had not arrived five minutes
later. Evidence (local workstation capture) (the masked
timeline `log-sms-all-masked.txt` of the box's persistent log, the modem's
state as queries, the stray instance's window). Times below are local.

| # | time | what sent it | ref | alphabet | characters | answered in |
|---|---|---|---|---|---|---|
| 1 | 22:29 | probe, `AT+EMGS` | 41 | GSM 7 | 25 | 523 ms |
| 2 | 22:36 | probe, `AT+CMGS` text mode | 42 | - | - | 450 ms |
| 3 | 22:44 | probe, raw PDU, first octet `0x01` | 43 | GSM 7 | - | 498 ms |
| 4 | 22:47 | probe, raw PDU | 44 | UCS2 | - | 409 ms |
| 5 | 22:56:17 | `dev.5` daemon, `AT+EMGS` | 45 | GSM 7 | 24 | 15 s path |
| 6 | 23:07:12 | candidate | 46 | UCS2 | 25 | 1364 ms |
| 7 | 23:07:12 | candidate | 47 | UCS2 | 26 | 302 ms |
| 8 | 23:11:43 | candidate | 48 | GSM 7 | 32 | 423 ms |
| 9 | 23:11:44 | candidate | 49 | GSM 7 | 26 | 258 ms |
| 10 | 23:11:44 | candidate | 50 | GSM 7 | 24 | 222 ms |
| 11 | 23:11:45 | candidate | 51 | UCS2 | 1 | 350 ms |
| 12 | 23:15:25 | candidate | 52 | GSM 7 | 2 | 1426 ms |
| 13 | 23:15:25 | candidate | 53 | UCS2 | 12 | 470 ms |
| 14 | 23:29:45 | `dev.6`, its own daemon | 54 | GSM 7 | 26 | 1000 ms |
| 15 | 23:29:45 | `dev.6`, its own daemon | 55 | UCS2 | 23 | 820 ms |
| - | 23:40:32 | `dev.6`, the operator's GUI send | - | UCS2 | 18 | 1374 ms |

1. **What the box says of each.** The modem answered `+CMGS` with a
   reference for every one of the sixteen: `sent=1` in the daemon's log, a
   reference from 41 to 55. The answer came in 0.2 to 1.4 s each time, and
   a send the modem refuses it answers in 8 to 17 ms - so the time is a
   round trip with the network, and the network acknowledged each message
   before the modem said so. The daemon reports the modem's word and
   nothing more; there is no success reported that the modem did not
   give.
2. **The cut is sharp and nothing on the box moved at it.** By the
   operator's count eight arrived, the first number 1 and the last a
   lowercase 7-bit test text at 23:11 (which of 8 to 11 it is, and which
   of 2 to 7 were ticked, is the operator's to say; the count fits 1 to 8).
   The first loss is at 23:11:44, the second after a message the phone did
   get. Between 23:11:45 and 23:15:25 the box changed in one way only, the
   second candidate binary on `/data/v5/dev`; the modem was not touched,
   the IMS registration did not move (the netagent reads it every 15 s and
   logged no transition from 21:58 to the reboot, nor from the reboot to
   midnight), and after the reboot at 23:26 the same path gave the same
   answer to the same loss. The operator's own send went the same way.
3. **Inbound did not change.** The phone's message of 23:41:27 was stored at
   23:41:28.4, and a message from a number ending in 0099 at 23:44:51 was
   stored at 23:44:52.0 - both deleted from the page before this
   investigation read the store, so the second one's text is not on record.
4. **The box cannot learn delivery from this network.** No status report
   was ever stored for a send: the two text-mode sends that asked for one
   (`AT+CSMP=17,167,0,0` and `37,71,0,241`) were followed by no store
   indication in the hour the netagent listened, and the PDU mode refuses
   the request at once. "Sent" on this box means what it means on a phone:
   the network took the message.
5. **What it is not, and what is left.** Not a false success of the daemon
   (item 1), not the reboot (item 2), not a lost registration (item 2), not
   the inbound path (item 3). What remains is beyond the modem, where the
   box has no view. If the eight are 1 to 8, the evening was eleven
   messages in 75 minutes from this SIM (PLMN `46015`) to one number, eight
   of them near-identical test texts - the signature the carriers'
   anti-spam and a phone's own interception are built for - and everything
   to that number dropped from the eleventh on.
   The test that tells the phone from the carrier is a message from the
   box to the box's own number; the operator ran it from the page at
   00:19 local on 2026-12-01: "sent" at once, and nothing stored five
   minutes on. The phone's own spam folder holds none of the missing
   messages, and the number ending in `0099` was the operator's second
   phone, a test, not a notice. So it is not the phone. What is left is
   the carrier dropping this SIM's outgoing SMS, or the modem answering
   `+CMGS` without the submission reaching the service centre - the one
   step item 1 inferred from the answer's duration and did not measure.
   The operator retests on 2026-12-01; if a day later the phone gets
   nothing either, the modem's answer is the next thing to trace (the
   unsolicited indications on the sending port, and the CS domain as a
   second path).
6. **A slip of this investigation, and a hazard it found.** A bare
   `v5modemd`, typed by mistake into an ssh session at 23:54:49, ran the
   polling loop for 3.5 minutes as a second process: a second holder of an
   MIPC port and a second writer of the state. `bearer.registration` read
   `ok->unknown` at 15:55:48 UTC and `unknown->ok` one second after the
   stray was stopped (15:58:23); it logged nothing and could not dial (the
   redial is `--keep`'s). It was stopped by pid after its command line was
   read from `/proc`, under the device lock; the two supervised instances
   kept their pids. The hazard is real: a daemon that runs its loop when it
   is invoked with no argument should refuse to.

**Still open**: which of the two - the carrier or the modem's `+CMGS` -
drops the messages (item 5); whether the eleven-per-75-minutes reading
holds, which needs the carrier's record; and the bare-invocation hazard
(item 6).
