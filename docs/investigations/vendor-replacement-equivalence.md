# Equivalence audit of the replaced vendor components

## Question

The registry ([vendor-components.md](../reference/vendor-components.md))
marks four component groups `replaced`. Before the CCSI pair (`ccci_fsd`,
`ccci_rpcd_com`) is taken on, are those replacements actually equivalent to
the vendor binaries they retired - statically, against the binaries - and
where they are not, is the difference deliberate, inert, or a defect?

## Method

Static-first: every vendor binary in `_local/vendor/modem/` was re-hashed
against the registry (all ten match), and the behaviour of each `replaced`
component was re-derived from the aarch64 disassembly in
(local workstation capture) - not from the earlier
summaries - and compared line by line with the V5 source that replaced it.
The kernel side of every ordering question was settled against the CCCI
source under `_local/work/kernel-ccci/`. The five p5bundle scripts were
pulled from the device and hash-verified. One read-only SSH pass recorded
the device state the audit ran against (`md1:5`, vendor pair running).

Raw notes with instruction addresses:
(local workstation capture).

## Evidence

### E1. ccci_mdinit → v5mdboot: the core matches, the order differs, one defect candidate

The shared core is confirmed from the binary: `/dev/ccci_monitor` opened
`O_RDWR` and held for the process lifetime (release stops the modem),
`SET_BOOT_DATA` with the same measured 16 words (0, 0, 0xffffffff, 0),
`SEND_RUNTIME_DATA`, `GET_MD_TYPE` before start, `DO_START_MD` behind the
comm name, marker `/tmp/nvram_init` read as a decimal '1', and readiness
polled to the state the rest of the system means by `md1:4`.

Two facts in the vendor binary are **not** what the earlier survey recorded,
and the survey has been corrected in
[ccci-mdinit-behaviour.md](ccci-mdinit-behaviour.md):

1. **The NVRAM marker gate sits before `DO_START_MD`, not after.** The
   vendor waits up to 50 x 0.5 s for the marker and only then sets boot
   data, sends runtime data, registers the CCB users and starts the modem;
   when the 25 s expire it logs `Get nvram ready faild !!!` and **starts
   anyway**. `v5mdboot` starts first and gates only the image-declare step
   on the marker - in the deployed chain the script pre-writes the marker,
   so the net behaviour is the same, but the standalone contracts differ.
2. **The image declare and the MD-type reload run before the start, not
   after.** `main()` scans seventeen image paths on disk, issues
`SET_MD_IMG_EXIST`, then `RELOAD_MD_TYPE`, and only then enters the start
   sequence. Kernel-side this ordering is inert: `md_img_exist` and
   `md_img_type_is_set` are consumed only by `GET_MD_IMG_EXIST`
   (`ccci_fsm_ioctl.c:278,293`), which neither daemon issues. `v5mdboot`'s
   after-the-marker declare with `img_exist[0]=1` is therefore equivalent
   in effect.

One **defect candidate** in the replacement: on a marker timeout,
`v5mdboot` closes the monitor node (`v5mdboot.c` marker-failure path),
which runs `force_md_stop()` in the kernel release path - the exact
"never release on timeout" trap the investigation had already paid for.
The vendor never closes (it proceeds). The path is dormant while the boot
script pre-writes the marker, but it should hold, not release.

Not reproduced as of the audit - UPDATE 2026-11-13: the **CCB user
registration is now reproduced and was the md1:5 root cause** (f015253,
`src/lg6151m-mdboot/ccb.c`; alpha.16.dev.10 reaches md1:4 at 9 s with the data
call passing). **The monitor event loop is reproduced too** (8f76a71,
`src/lg6151m-mdboot/monitor.{h,c}`): the full vendor dispatch - force/flight
stop and start, reset (stop + cci_fsd + re-run the start sequence),
exception flag, battery 0x4315, store-md-type 0x4321 with the vendor's
zero-arg quirk plus the /data/ccci_cfg/md_type persistence, the SIM-lock
pattern from /dev/devmap (rev16 + two byte swaps + xor), the per-event
wake-lock touch and the per-event cci_fsd guard - decoded instruction by
instruction from annot-ccci_mdinit.txt 00402bdc..00402f40 and checked
against the kernel handlers. Not reproduced: the vendor's internal state
predicates (401f28/401e3c/401f64) around stop/restart (the ioctls'
effects are identical; the waits are not), and the wake-lock file
content itself (the lock name is written as the vendor's, but V5 never
suspends). No monitor message has fired on any observed boot, so the
loop's device exercise is the remaining gap
([ccci-rpcd-fsd](ccci-rpcd-fsd.md) round 24).


### E2. nvram_daemon → v5modem-nvram: the contract matches, the policy deliberately differs

The vendor daemon's whole main function is: acquire a wake lock (never
released), check three libnvram integrity gates (LID count, bin-region
restore, FILE_VER), then `open("/tmp/nvram_init", O_RDWR|O_CREAT, 0644)`
and **write exactly one byte, ASCII '1' (0x31)**, sleep 2, sync, exit 0.
The consumer parses that byte as a decimal and requires exactly 1.

`v5modem-nvram` writes the same byte through the same path name and
`v5mdboot` accepts exactly that value: the marker contract is equivalent.
The gates are different by design - the vendor trusts libnvram's own
readiness, V5 refuses unless the NVRAM views, the CCCI device, the image
evidence, the RPC client and a sane `md1` state are all observed
(fail-closed; the boot script passes the evidence explicitly). The
`O_TRUNC`/0600 vs no-trunc/0644 details are immaterial for a one-byte
file. The wake lock and the post-write `sleep(2)+sync()` are not
reproduced; both are inert on a system that does not suspend.

### E3. mipc_wan_cli + libmipc_msg → v5modemd + src/libmipc: byte-for-byte on the dial, three known deviations

From the exported symbols of `libmipc_msg.so` (`mipc_msg_init`,
`mipc_msg_init_with_txid`, `mipc_msg_serialize`): the wire header is
exactly the library struct's first sixteen bytes -
`{u32 magic 0x24541984, u32 seq, u8 type, u8 reserved, u16 msgid, u16
txid, u16 len}` - and `src/libmipc/mipc_frame.c` encodes the identical
layout with the identical magic, TLV 8-byte alignment and response =
request + 1. The async rule matches too: msgid bit 14 set → txid
`0xffff` (`mipc_msg_init`).

The register handshake that `v5modemd` sends is byte-identical to the
capture (`0x0305` txid 0 type 0xff; `0x0301` txid 1 type 0xff with TLVs
`0x0100=2`, `0x0101='mipc_wan_cli\0'` padded, `0x0102=1`; total 0x28).
The 296-byte `0x0201` act payload matches the captured request in tag
order, tag lengths, padding, the 100-byte APN field, the bearer mask
`0xfffffdff`, ip-type/roaming 3/3, auth 0, and the 64-byte `0x8106`/
`0x8107` template (which the disassembly now explains: it is the CLI's
own error-format string buffer, sent verbatim).

Three deviations, all accepted by hardware on 2026-11-11 and therefore
recorded rather than fixed blind - UPDATE 2026-11-13, two of the three
are now closed:

1. **txid policy.** The vendor auto-increments a per-process counter for
   synchronous messages (hello=0, register=1, commit=2, ...); V5 uses
   fixed ids (0, and 0/1 for the handshake). Correlation is by msgid; the
   modem accepted V5's ids.
2. **Header type byte.** The vendor builds the act with
   `mipc_msg_init(0x0201, sim_id)` - the type byte is the sim id; the
   handshake used 0xff. V5 uses `0x01` for data-call messages. Accepted.
   Still unpinned: a 2026-11-13 recapture attempt found the vendor CLI
   runs its full handshake under the V5 daemon pair but **hangs before
   dispatching any data verb** (no deact, no act frame; it worked on
   2026-11-11 under the full vendor chain) - the verb path depends on
   something the vendor stack provided, itself a behavioural note. The
   byte stays "hardware-accepted, not byte-pinned".
3. **TLV `0x0102` value - CLOSED.** The apparent conflict was a mix-up of
   two messages: the disassembly's constant 1 belongs to the **register**
   message's `0x0102` (re-verified live on 2026-11-13: the vendor CLI's
   register frame carries `0x0102 = 01 00 00 00`), while the **act**
   frame's `0x0102` is `10 00 00 00` in the 2026-11-11 capture
   (datacall-refusal.md) - exactly what V5 always sends. No change
   needed.

Also deliberate: V5 sends the `0x0303` commit after the deactivate only,
while the vendor sends one after every register; V5 refuses AT commands
that read subscriber identity (policy, the vendor printed them); the
broken `at_cmd` verb (0x0065) is not reproduced. The 45 non-dial verbs of
the 49-command table remain out of scope for the boot path, which is why
the registry row is `replaced` for the dial and nothing else.

### E4. The five bundle scripts → v5modem-up.sh

All five pulled from the device and hash-matched. `install.sh`'s role is
gone (binaries ship in the image; hash discipline moved to the registry).
`mount_vendor.sh`'s four views are the same four `v5modem-up.sh` mounts -
read-only with pre-hashing in the attended bundle, read-write in V5
because the modem writes its NVRAM through the file service (deliberate,
documented in the script). The link set differs: V5 creates twelve links
plus the `md1img`/`md1dsp` aliases and adds `qraw` (p42, which the kernel
opens by name - its absence measurably handed the modem RF set index 0)
while dropping the vendor-legacy links (`misc`, `expdb`, `seccfg`, the
`_b` slots, boot/rootfs/user_data); boots reached `md1:4` without them.
`start_vendor_modem.sh` started nvram_daemon → fsd → mdinit; `v5modem-up.sh`
starts rpcd → fsd → marker → `v5mdboot` - it additionally starts
`ccci_rpcd_com`, whose presence is load-bearing, and adds the radio-on and
dial stages the bounded bundle never had. No stop script: the daemons are
boot-lifetime and `v5mdboot`'s signal path releases the monitor.

## Conclusion

- The four `replaced` groups are **functionally equivalent on the boot
  path**, and the one place where byte fidelity is unresolved (TLV
  `0x0102` and the type byte of the dial) was proven non-blocking by the
  hardware acceptance of 2026-11-11.
- The audit changed two documents' claims: the vendor mdinit order in
  [ccci-mdinit-behaviour.md](ccci-mdinit-behaviour.md) (marker before
  start, declare and reload first, proceed-on-timeout, and the supervisor
  event loop), and it adds one defect candidate in `v5mdboot` (marker
  failure closes the monitor and stops the modem).
- Everything the registry's "What retired means" still owes - served on
  hardware, removal changes nothing - is **blocked by the current
  `md1:5` regression**, which also gates the CCSI pair takeover; that is
  where this work continues
  ([ccci-rpcd-fsd.md](ccci-rpcd-fsd.md), rounds 20-21).

## Open items

1. Fix `v5mdboot`'s marker-failure path to hold the monitor (small change,
   host-tested; do not release on any timeout).
2. ~~Re-capture the vendor `0x0201` frame~~ CLOSED 2026-11-13: the act's
   `0x0102` is `0x10` in the original capture (V5 matches); the register
   constant 1 re-verified live. Only the act header's type byte remains
   unpinned (vendor CLI hangs before its data verbs under the V5 daemon
   pair; hardware accepted V5's `0x01`).
3. ~~CCB user registration~~ CLOSED 2026-11-13: implemented (f015253);
   it was the md1:5 root cause. `cci_ccb_check_users` is a vendor stub
   and needs no counterpart.
4. `RELOAD_MD_TYPE` value provenance: vendor reloads with a file-based
   type (`/data/ccci_cfg/md_type`, `/sys/kernel/ccci/lk_md`), V5 with the
   `GET_MD_TYPE` ioctl's value; both pass the kernel's `check_md_type`,
   cold boots worked - record only.

## Round 26 re-audit (2026-11-13): the verdicts restated under the substitution protocol

The verdicts in E1 to E3 were reached before
[the substitution protocol](../archive/reference/substitution-protocol.md) existed, and
they mix two different claims: "the static contract matches" and "it works". The
protocol separates those and adds a third part, so every component on the modem
chain was re-audited against it. The rerun changed two verdicts and found four
gaps; nothing below contradicts E1 to E3, it grades them.

### The control set, pinned

The all-vendor baseline is only an experiment if its bytes are named. All four
binaries on the device are byte-identical to the repository's vendor snapshot
(`_local/vendor/modem/`, hashes recorded in `firmware.lock` policy terms - the
binaries themselves are untracked):

| Component | SHA-256 (first 16) | Size |
|---|---|---|
| `ccci_mdinit` | `5003d2600663a9c2` | 68,080 |
| `ccci_rpcd_com` | `0ef3724245f0dc2f` | 67,416 |
| `ccci_fsd` | `c1b6e095e56bc329` | 147,224 |
| `nvram_daemon` | `a47a9b43ff0b3218` | 67,744 |

An earlier note in this repository claimed the device's `ccci_rpcd_com` was a
different build from the snapshot's because the sizes were read as 68,080 and
67,416. That was a misread of two different listings: the hash is the same, the
file is 67,416 B in both places. The control is now pinned by hash, not by size.

### The bootstrap's ioctl sequence, measured against the binary

> **Correction, same day.** The table below lists the constants in *address*
> order, which is **not** execution order. The C0' cell (the vendor bootstrap
> under the observation shim, `md1:4` at 58 s) recorded the real order and it
> differs at three points; see "The measured sequence" below, which supersedes
> this table wherever they disagree.

`ccci_mdinit` builds fifteen CCCI ioctl numbers, in this order (`arm64dis.py`
`ccci_ioctls`, addresses are the instruction that materialises the constant):

| # | insn | ioctl | kernel handler | `v5mdboot` |
|---|---|---|---|---|
| 1 | 0x4024ac | `SET_BOOT_DATA` 0x432f | copies 16 words | same |
| 2 | 0x4025f8 | `SEND_RUNTIME_DATA` 0x4307 | pushes the runtime block | same |
| 3 | 0x40266c | `GET_MD_TYPE` 0x431f | polls up to 600 x 500 ms, read only | same (before start) |
| 4 | 0x40278c | `DO_START_MD` 0x430d | starts the FSM | same, behind the comm name |
| 5 | 0x40284c | `GET_MD_STATE` 0x4301 | read only | same |
| 6 | 0x4028b0 | `GET_MD_BOOT_MODE` 0x433b | read only | dropped (logging) |
| 7 | 0x402b18 | `SET_MD_IMG_EXIST` 0x431d | sets `md_img_exist` + the flag | same |
| 8 | 0x402b58 | `RELOAD_MD_TYPE` 0x4319 | **side effect**: `set_modem_support_cap` + `load_type` | same (v5mdboot.c:556) |
| 9 | 0x402b7c | `GET_MD_INFO` 0x4308 | read only | dropped (logging) |
| 10 | 0x402bb4 | `GET_MD_TYPE_SAVING` 0x4321 | `put_user(load_type_saving)` | dropped |
| 11 | 0x402d88 | `DO_STOP_MD` 0x430c | stops the FSM | monitor reset path |
| 12 | 0x402df4 | `SEND_BATTERY_INFO` 0x4315 | monitor message | monitor |
| 13 | 0x402e30 | `SIM_LOCK_RANDOM_PATTERN` 0x432e | monitor message | monitor |
| 14-15 | 0x402ecc, 0x402f14 | `DO_STOP_MD` 0x430c | stop/restart | monitor |

Two corrections to E1 fall out of this. The header comment in
`src/lg6151m-mdboot/lg6151m-mdboot.c` still says `RELOAD_MD_TYPE` and the monitor are
"dropped" and "not reproduced"; the code issues both (v5mdboot.c:556, and
`MON_STORE_MD_TYPE` in the monitor). And the vendor never issues
`STORE_MD_TYPE` 0x4320 at all - the constant does not appear in the binary -
so the "store-md-type 0x4321" wording in E1 names the wrong op: 0x4321 is
`GET_MD_TYPE_SAVING`, a read.

### Verdicts

| Component | Part 1 static | Part 2 reference trace | Part 3 in situ | Verdict |
|---|---|---|---|---|
| `v5mdboot` | E1 + the table above | CCB registration and monitor dispatch decoded | **fails today**: md1:5 with the vendor daemons, three boots | **demoted, not proved** |
| `v5modem-nvram` | E2 | marker bytes reproduced | marker written before every boot since | proved for its contract (marker only) |
| `v5modemd` | E3, three known deviations | dial trace byte-for-byte | bearer up on every vendor-bootstrap boot, no soak | proved with caveats, no duration evidence |
| `v5rpcd` | DRDI slots 49/49, `0x4010` byte-exact | identical window checksum | **fails**: the modem replays the burst 10 to 22 times | not proved |
| `v5mdfs` | the measured op table | 3,728 served vs the vendor's window | **fails**: 48 to 101 failed requests per boot | not proved |

### Findings

1. **F1, high - `v5mdboot` was promoted on one green boot.** It has parts 1 and
   2 in good shape and no part 3: the 2026-11-12 "md1:4 at 35/95/195 s" was a
   single configuration, and on 2026-11-13 the same binary fails every boot
   while the vendor's succeeds. Under the protocol it is demoted to the
   baseline's unknown set until T1 passes with a duration.
2. **F2, medium - the bootstrap's own documentation is stale.** The header
   comment's "here" column contradicts the code in three rows. A reader
   auditing from the comment would conclude the CCB/monitor work is missing.
3. **F3, medium - the time path over `/dev/ccci_ipc_5` is not reproduced.** The
   vendor opens the IPC port, reads the time zone from uci (`/etc/config/system`)
   and `/data/ccci_cfg/timezone`, sets a default, and pushes the time to the
   modem from `monitor_time_update_thread`. `v5mdboot` does none of it. Whether
   the modem's HS2 depends on that push is **unmeasured**; it is the cheapest
   remaining candidate for the T1 failure and it needs one bench boot.
4. **F4, medium - the vendor's `ccci_fsd` guard is a coupling, not a detail.**
   `ccci_mdinit` calls a helper with the string `ccci_fsd` before it starts the
   modem (0x402604..0x402668), the same guard the monitor repeats per event. The
   file service's lifetime relative to the start sequence is therefore part of
   the bootstrap's contract, and the protocol has to record it as an
   interaction between two cells rather than as one component's property.
5. **F5, low - `mtk.md%d.status` is built by both `ccci_mdinit` and
   `ccci_fsd`** (state name + key, then `ulog`). No consumer was found in any
   other vendor binary, so it is treated as a log ident; recorded as an unknown
   rather than a defect.
6. **F6, blocking for promotion - op-coverage symmetry is unmeasured for both
   daemons.** `v5rpcd` and `v5mdfs` answer every op they receive (default zero or
   error reply). What the vendor daemons do with an op they do not know - answer
   or stay silent - has never been measured on a trace, and if the vendor stays
   silent then our extra reply shifts every subsequent reply by one. This must be
   settled from the captured traces before either daemon can be promoted, and it
   is cheap: the traces are already in `_local/evidence/`.

### The measured sequence (C0', the vendor bootstrap under the shim)

(local workstation capture) is the whole
boot, decoded: 77 calls, every one accounted for, and the boot reached `md1:4`
with the shim attached - so the shim is inert for the bootstrap as it was for the
daemons, and this is a valid control.

| t (s) | call | argument |
|---|---|---|
| 7.405 | `open /dev/ccci_monitor` | O_RDWR, held |
| 7.405 | `SET_MD_IMG_EXIST` 0x4004431d | `img_exist[0]=1` |
| 7.406 | `RELOAD_MD_TYPE` 0x4319 | md type from LK |
| 7.408 | `GET_MD_TYPE` 0x8004431f | returns immediately |
| 7.415 | `SET_BOOT_DATA` 0x4040432f | the 16 words |
| 7.420 | `open /dev/ccci_ccb_ctrl` | then `GET_CCB_CONFIG_LENGTH` 0x8004433f |
| 7.421 | 22 x `GET_CCB_CONFIG` 0xc0184340 | full 20-entry table |
| 7.422 | `CCB_CTRL_INFO` 0xc0104347 | |
| 7.429, 7.437 | the same open/read pair, twice more | one pass per CCB user |
| 7.444 | `DO_START_MD` 0x430d | arg 0 |
| 7.446 | `GET_MD_STATE` 0x80044301 | |
| 7.447 | `GET_MD_INFO` 0x80044308 | |

What the working boot does **not** do, in sixty milliseconds around the start:

- **No `/dev/ccci_ipc_5` open, no time zone read, no time push.** F3 below is
  refuted by measurement: the IPC time path is not on the boot path, whatever
  the strings suggest.
- **No `SEND_RUNTIME_DATA`** (0x4307). The constant exists in the binary but the
  working boot never issues it.
- No `/dev/ccci_nvram`, no `/dev/devmap`, no `/sys/power/wake_lock` in this
  window (the devmap/SIM-lock pair belongs to the monitor's message path).

### Findings from the measured sequence

- **F7, medium - `v5mdboot` issues an ioctl the vendor does not.** The vendor's
  working boot never calls `SEND_RUNTIME_DATA`; our start path does, before the
  CCB registration. Nothing in the kernel handler makes it harmless-before-start
  (it composes a message toward a modem that is not running yet), and the
  substitution rule is that an unexplained extra call is a defect until it is
  explained.
- **F8, high - the image declare and the MD-type reload run before the start in
  the vendor and after it in `v5mdboot`.** `RELOAD_MD_TYPE` has a side effect
  (`set_modem_support_cap` + `load_type`, `ccci_fsm_ioctl.c:261`), so the
  ordering is not obviously inert: the previous audit's "equivalent in effect"
  argument covers `SET_MD_IMG_EXIST` (`ccci_fsm_ioctl.c:278`) but not the type
  reload. This is the first defect candidate that is both cheap to fix and
  visible in the working trace.
- **F3, closed as refuted.** Recorded here so nobody re-opens it from the
  strings: the time push exists in the binary, but it is not part of the boot.

## Round 27 (2026-11-13, night): T1 passes - the bootstrap is proved, and the pair is the only blocker left

The two defects the measured sequence exposed (F7, F8) were fixed in
`src/v5mdboot` 0.2.0 and the T1 cell was run: **our bootstrap, vendor daemons,
everything else unchanged.**

    mdboot.version=0.2.0
    mdboot.marker=/tmp/nvram_init mode=1
    mdboot.img_exist=ok
    mdboot.md_type=0xc
    mdboot.reload_md_type=0xc
    mdboot.boot_data_set=1
    mdboot.ccb.configs=20 user0=18@0 user1=1@18 user2=1@19
    mdboot.start=ok
    ...
    00:00:11 modem owner pid=1223
    00:00:15 csq=+CSQ: 22, 99
    00:00:15 dial rc=0
    00:00:15 bearer ccmni1 10.1.72.168/28 gw=10.1.72.169 mtu=1500

`md1:4`, no `ccci_mdinit` in the process list, our binary is the monitor owner,
the radio registers and the bearer lands. This is the first boot since
2026-11-12 in which V5's own bootstrap reaches `md1:4`, and the first time it
does so with the vendor's *measured* order rather than an inferred one.

The two fixes:

1. **F8, the order.** The marker is waited for first, then the image declared,
   the MD type read and reloaded, the boot data set, the CCB users registered
   and only then `DO_START_MD`. `RELOAD_MD_TYPE` therefore runs before the FSM
   boots instead of after (`ccci_fsm_ioctl.c:261`), which is what the trace
   shows the vendor doing.
2. **F7, the extra ioctl.** `SEND_RUNTIME_DATA` is no longer issued by default;
   it is behind `--runtime-data`. The vendor binary has the call site but a
   normal boot never executes it.

### Verdicts after T1

| Component | Part 1 | Part 2 | Part 3 | Verdict |
|---|---|---|---|---|
| `v5mdboot` 0.2.0 | the measured sequence, table above | C0' trace reproduced call for call | T1 `md1:4`, owner, bearer | **proved** (pending the whole-baseline regression of section 5 of the protocol) |
| `v5modem-nvram` | E2 + the binary's surface below | marker bytes | `mode=1` on every boot, including T1 | proved for its contract |
| `v5modemd` | E3 | dial trace | `dial rc=0` + bearer in T1 | proved, soak still open |
| `v5rpcd` / `v5mdfs` | closed | identical | `v5rpcd` holds (round 34); `v5mdfs` reaches the RPC stage and parks at `md1:5` | `v5rpcd` proved in a cell, `v5mdfs` not proved - the only blocker left |

### `nvram_daemon`, measured surface

`strings` over the vendor binary is the whole of its visible contract:
`/tmp/nvram_init`, `/sys/power/wake_lock`, `/sys/power/wake_unlock`, `libnvram.so`
and two counter lines ("Total nvram Lid number is %d" / "... is error !!!"). So it
enumerates the NVRAM logical ids through `libnvram`, holds a wake lock while it
does, and that enumeration is what the marker reports. `v5modem-nvram` replaces
the *decision* (are the views present and consistent) and the marker byte; the
wake lock is dropped deliberately - V5 never suspends, so the lock could not
change a boot. That is the whole replacement, and E2's "contract matches, policy
differs" reading stands.

### Duration: the regression cell passed twice

T1 was re-run after the fix with nothing changed but the reboot, and reached
`md1:4` again (`mdboot.state=4 (modem, ioctl)`, `mdboot.ready=1`, bearer
`10.5.197.193/28`). Two consecutive cells, same binary, same configuration:
that is the duration evidence the protocol asks for on a boot-path component.
Evidence: `t1-boot1-*` and `t1-boot2-*` in the same directory as the trace.

## Round 38 (2026-11-14, night): the file service's last measured gap, and why the vertex moved

The verdict row above still stands, but *where* the file service fails has
moved twice in one evening and the moves are the record:

| cell | what the modem stopped on | what it proved |
|---|---|---|
| F1 (round 37) | `0x1021` Restore answered `-18`, assert on the next line | the RPC side is not implicated; the file side is |
| round 38, T10-T12 | the same request, now answered `0` after a real bin-region restore | the restore was a **symptom**; the assert survived a byte-faithful answer |

What is left is one **failed composite read** (`0x1022`, `Z:<sep>NVRA56C1012.log`),
where the vendor prints `hd:-9][ret:-9`, then `dev_fs.c:708`, then a two-byte
read, and carries on - while this daemon's answer is followed by
`NV_ASSERT:[ID:0xF000][result:0x228B]` and no `@708` line at all.

**Round 39 closed the reply itself.** The vendor daemon's own captured bytes
(the same 2026-11-13 trace the fixtures came from) show the failed read's
eight-byte head as `[0][-9]` - the map of the steps that *ran*, which is none -
where the daemon echoed the request's step map, and a successful read of the
same file answers `[map][0]`. The daemon now answers the captured bytes, the
replay compares that head (it used to render it as `-`), and the two captured
boots still replay 33 matched, 4 explained, 0 unexplained. On the board the
boot goes further - restore, `DEV_INFO`, `MTBT_000` read/move/write, `BITMAP`,
`NV0S_000`, `NV01_000`, 2,336 requests served - and the FSM still parks at
`md1:5` with the same assert, 121 s in instead of 0.9 s after the reply. The
remaining difference is inside the modem's own `dev_fs.c` branch (two trace
lines it prints and we do not), not in the bytes we send.

**Part 3 is therefore still failed for `v5mdfs`, and the protocol's rule applies:
the second replacement may not ride on an unproved first one.** The boot script
keeps the vendor pair; `V5_MDFS_IMPL=v5` is a bench knob, not a promotion. The
next instrument is named in the [investigation](ccci-rpcd-fsd.md) (round
thirty-nine): the vendor daemon prints **every op it serves into the kernel log**
(`dmesg | grep ccci_fsd`), so its side of a healthy boot is available without any
shim - and what is still missing is the modem's side of the branch it takes after
the `-9`, which no daemon-side instrument can reach.

## Round 39 (2026-11-15): the responder is promoted, and the file service's part three stays open

The protocol's rule - one new component at a time, and no replacement riding on
an unproved one - splits the pair tonight. The verdicts, restated against the
three parts:

| Component | Part 1 static | Part 2 reference trace | Part 3 in situ | Verdict |
|---|---|---|---|---|
| `v5mdboot` 0.3.0 | the measured call order | C0' reproduced call for call | `md1:4`, owner held, bearer | **proved**, in the boot path |
| `v5rpcd` | DRDI slots 49/49, `0x4010` byte-exact | 45 exchanges replayed, none unexplained | cold hold, `md1:4` throughout, `crc=91250b18` | **proved and promoted** |
| `v5mdfs` | the measured op table, 12,672 requests served | two captured boots, 0 unexplained | cold boots never reach `md1:4`; both directions of the one request a cell stops on are byte-identical, the modem's whole request stream agrees to the branch (no op, count, element length or handle differs in frames 0-37 of two cold boots), the modem's own trace agrees for 1,078 lines, and the branch it takes next is inside the modem (rounds 46 and 48) | **not proved; part three open** |
| `v5modem-nvram`, `v5modemd` | unchanged | unchanged | unchanged | as round 27 |

### Why the responder promoted on its own

Its promotion is the whole-baseline regression in exactly the configuration being
promoted, and it was taken cold from the restored start state
(`V5_RPCD_IMPL=v5`, `V5_MDFS_IMPL=vendor`, `V5_RPCD=/data/v5/bin/v5rpcd`):

| Baseline member | Result |
|---|---|
| the boot script's own record | `roles: rpcd=v5 mdfs=vendor fallback=0` |
| the role's identity | `/proc/*/exe` -> `/data/v5/bin/v5rpcd`; no `ccci_rpcd_com` |
| the other role | `/data/v5/modem/ccci_fsd`, unchanged |
| `md1:4` | reached |
| the DRDI window | `crc=91250b18`, the vendor's own value |
| the bearer | `wwan0 10.9.50.76/29`, default via `10.9.50.73` |
| reachability | `ping -c 3 8.8.8.8` 0 % loss |
| the hold | twenty samples sixty seconds apart, `md1:4` throughout, both roles alive, markers flat |

The binary is named because the image's is older: `/usr/sbin/v5rpcd` in the
`alpha.19.dev.4` image (`8186b453…`) predates `86b3264`, the commit that filled
the port header's length word. The promotion runs `/data/v5/bin/v5rpcd`
(`66bf9906…`), and the next image is rebuilt from the promoted commit. Naming it
is the difference between a promotion a reviewer can check and one that says "the
image" while the image is older.

### Why the file service did not

Round forty-six measured the last thing the wire could explain and it was not the
answer: two vendor control boots from one restored state agree for **206 reply
ops** with 0 shape differences, the cell's replies match the vendor's for the
first **30** ops (0 differing), and the first difference is an acknowledged write
that the modem frames **differently per recipient** - a structured part to our
daemon, a raw continuation to the vendor - so the modem's branch is upstream of
that ack. The vendor's handle rule, shipped as the daemon default the same round,
changed nothing. The one thing still uncompared then was the modem's **request**
stream; round forty-eight measured it (below) and it does not move the verdict.
The daemon is left alone, the vendor binary stays the default for its role, and
no further daemon change is justified by the evidence.

### What the repository now says

- `src/lg6151m-modem/lg6151m-modem-up.sh`: per-role defaults, `RPCD_DEFAULT=v5`,
  `MDFS_DEFAULT=vendor`, `V5_DAEMONS` still overriding both;
- [vendor-components](../reference/vendor-components.md): `ccci_rpcd_com` moves
  to `replaced`, `ccci_fsd` stays the one `instrument`;
- [runbook](../archive/runbooks/substitution-promotion.md): active, with the single-role
  form and this promotion as its worked example.

Evidence: (local workstation capture) (`pre-state.txt`,
`post-boot.txt`, `promotion.trace`, `hold-cold.tsv`, `notes.md`) and
(local workstation capture) (the four boots and their records).

## Round 40 (2026-11-15): the file service's wire is proved, and its part three still is not

Round forty-eight of [the investigation](ccci-rpcd-fsd.md) took the comparison
that was still missing - the modem's request stream - and it also re-ran the file
service's cell beside the **vendor** responder, because the night's first both-V5
boot ended earlier than any documented cell and an unattributed difference is not
evidence.

The verdict row above does not move. What moves is how much of it is measured:

| question | measurement | result |
|---|---|---|
| is the decisive request the same? | the 112-byte `0x1022` for `Z:<sep>NVRA56C1012.log`, request probe widened to 128 bytes on the vendor's boot | identical, flag and length and stamp included |
| is the reply the same? | the vendor's captured write against the daemon's own dump | identical, 56 bytes on the wire, header word included |
| is the request stream the same? | the vendor's trace against the daemon's own log, 2,596 frames against 1,472, compared field by field (`fsd_bootdiff requests --log-b`) | no op, count, element length or handle differs in frames 0-37; frame 38 is the branch's first act (the vendor moves and deletes, `0x100c`, where ours opens, `0x1001`); the byte differences before it are three payload lengths of the modem's own trace text |
| what does the modem's own trace say? | normalised line diff | identical for 1,078 lines, then `FS_OP_CMPTREAD[fs_ret:-9]@708` on the vendor's boot against `NV_ASSERT:[ID:0xF000][result:0x228B]` on the cell's |
| is it latency? | the failed op's `[spend:]` | 2,229 us against 288 us, and pacing a refusal to the vendor's own figure changed nothing in round forty |
| is `MTBT_000` a cause? | 204 bytes decoded | no: 160 zero bytes, the boot tick (`0x348` against `0x351`, the values the modem prints as `[bt:840]` and `[bt:849]`), `0x0000f00a`, 1, a 32-byte digest |

So the daemon's side is proved as far as bytes, order and latency can prove it,
and the one line where the boots part is inside the modem's `dev_fs.c` branch.
That is firmware, and it is why part three stays open: a byte comparison is not a
hold, and the protocol asks for a boot that keeps running. `ccci_fsd` remains the
vendor's, the responder remains ours, and the closing boot of the night runs
exactly that pair (`roles: rpcd=v5 mdfs=vendor`) with the bearer up and a
twenty-sample hold.

Corrections this round owes the record: round forty-six's claim that `IM03_001`,
`IM79_888` and `VG02_003` "keep their content" is false (they are boot-variant
records of `MTBT_000`'s class), and its "the request stream is the one comparison
still missing" is now history.

Evidence: (local workstation capture) and the four
boot directories beside it.
