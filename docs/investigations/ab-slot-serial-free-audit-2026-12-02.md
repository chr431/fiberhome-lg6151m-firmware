# Dual-V5 A/B and the serial console: is daily development off COM6 yet? (the 2026-12-02 audit)

## Question

[ADR-0050](../adr/0050-dual-v5-ab-slots.md) and
[its design](../reference/ab-slot-and-serial-free-design.md) say that Stages
1 to 3 landed in `5.0.0-alpha.42.dev.5` and kernel `g26` and were verified
on both slots. Two questions, asked the evening they landed:

1. Is the redesign sound as built?
2. Does daily development now run without `COM6`?

The second question is judged on the scope the design sets (section 3 of
[the design](../reference/ab-slot-and-serial-free-design.md), a Lead decision
of the same day): serial-free means no `COM6`, and the mains socket on `COM9`
does not count, because a person at the box can pull the plug instead.

## Method

- **Read, on the tree at `3372572` (clean):** `rcS`, `inittab`, every
  `rc.d` script the two A/B rounds touched, `v5slot`, `v5trial`,
  `v5update`, `v5wdog`, `deploy.py`, the tests and the records - with
  `git grep` for who opens `/dev/watchdog`, who imports `serialio`, and
  what the tests cover for the `v5.update.v2` path.
- **Hashed:** the stock slot B archive under `_local/backup/stock-slot-b/`.
- **Not done:** no device access, nothing written to the box, and no run of
  the unit suite. Every "not proved on the box" below is therefore a
  statement about the records: a drill that ran and was not recorded reads
  the same here as one that never ran. The four document gates
  (`docindex`, `doccheck`, `linkcheck`, `leak`) were run after this page
  was written.

Evidence: (local workstation capture) (named in
code; nothing in `_local/` is tracked). Each file there carries the command
that made it and its exit status.

## What holds

- **The deploy path has no serial in it.**
  [deploy.py](../../tools/devkit/deploy.py) defaults to `v5.update.v2`, and
  it, `push.py` and `boot_audit.py` import nothing from `serialio`. The
  devkit tools that mention `serialio`, `COM6` or `COM9` are the drill, the
  `lk_*` writers, the `serial_*` tools and the mains socket
  (`03-serial-in-the-devkit.txt`). Its commit is guarded: `wait_for_boot`
  must read the new version before the audit and the commit run.
- **The writers gate as designed.**
  [v5slot](../../rootfs/usr/sbin/v5slot) writes only the inactive slot,
  refuses a mounted target and an active trial, loop-mounts the candidate
  for the four-fold gate, and reads both partitions back by hash.
  [S98v5boot](../../rootfs/etc/rc.d/S98v5boot) clears only the active
  slot's `TRY` and leaves the peer's alone.
- **The stock slot B archive is intact.** ADR-0050 calls `f0755929...` the
  hash of the "48,607,232 B squashfs extent". It is not: the archived file
  hashes to `10bf6b6d...`. The baseline recorded since 2026-11-08
  ([baseline-v4](../archive/reference/baseline-v4.md)) is the hash of the whole
  128 MiB partition, and the archived 48,607,232 bytes followed by zeros to
  134,217,728 reproduce it exactly (`01-stock-slot-b-backup.txt`). `p38`
  (`50a0cea5...`) and `vendor-md.sq` match their records too. The archive is
  whole and its label is wrong; the second, external copy ADR-0050 asks for
  cannot be checked from this workstation.
- **The fallback safe-mode survives the boot order.** `v5modem-up.sh` runs
  at `S30`, before `S98v5boot` writes `/run/v5/slot.fallback`; it reads the
  peer's `TRY` byte itself when the file is absent.

## Findings, ranked

### 1. HIGH: the boot-stage watchdog was not built, and a hang in `rcS` still needs the mains socket or `COM6`

**The design.** ADR-0050 Stage 2, item 2: "arm `/dev/watchdog` at the start
of `rcS` (e.g. 180 s) so any early boot hang resets and advances `TRY` into
A/B fallback". The design's table gives it the proof it wanted: a hang
injected into an `rc.d` hook, the hardware reset, the peer slot booting.

**The tree.** Nothing arms the dog before the supervisor runs:

- the only opener of `/dev/watchdog` in the image is
  [v5wdog.svc](../../rootfs/etc/v5/services/v5wdog.svc), a supervisor
  manifest; `rcS` and every `rc.d` script contain no watchdog at all
  (`02-watchdog-arming.txt`);
- [inittab](../../rootfs/etc/inittab) runs `::sysinit` `rcS` to completion
  and only then `::respawn` `v5super` - `S05v5logd`'s own header says so -
  so `v5wdog`, `v5trial` and `dropbear` all start after `rcS` exits;
- `v5super` has a feeder of its own, but it is opt-in twice over
  (`--watchdog`, or `/run/v5/watchdog.enable` at startup), nothing in
  `rootfs/`, `src/`, `configs/` or `tools/` sets either, and it too would
  start after `rcS`;
- the kernel keeps a dog the bootloader left running fed until userspace
  opens one (`CONFIG_WATCHDOG_HANDLE_BOOT_ENABLED=y`), so that is no reset
  either. Whether LK leaves one running was not measured.

**The consequence.** Until `rcS` returns there is no SSH, no trial timer and
no hardware reset. One line that blocks in any `rc.d` script is a dead box:
`TRY` stays where Preloader left it, nothing counts, nothing falls back.
The ways back are the mains socket on `COM9` - [access.md](../access.md)
section 9 says so in as many words for "a wedged box whose hardware
watchdog is not running" - four cycles before Preloader gives up on the
slot, or `COM6`. By the scope above that is still serial-free, since the
cycles can be four pulls of the plug; what it costs is a person at the box
and four boots, each time, until something resets the box by itself. This
is the class a dev loop meets most: PR #194 changed five boot scripts in
one change.

**The records say it was done.** Row 59 of
[the checklist](../reference/checklist-state.tsv) credits `v5wdog`
"alongside rcS early boot arming".
[health-plane.md](../archive/reference/health-plane.md) carries both stories: its
row says `v5wdog` opens the dog after `S98v5boot`, and its paragraph says
the watchdog is "deliberately dark", opt-in, and "not this watchdog" that
resets the box.

**A note for whoever builds it.** A one-shot open in `rcS` is not enough.
`nowayout` is not set, so the core stops the dog when its last opener
closes - `v5wdog`'s own clean stop relies on that - and the boot-stage
feeder has to be a process that outlives `rcS` and hands the device over.
Confirm that on the box before trusting it.

### 2. HIGH: the rollback nets have host tests and no recorded run on the box

The design names an on-box proof for every P0 and P1 row: a switch that is
left uncommitted and returns by itself, a hang injected into `rc.d`, a
controlled feeder test, `kill -9 dropbear` and SSH over `usb0` with `eth0`
unplugged, a panic on slot A read from slot B, a physical key press.

What the records hold for 2026-12-02 is four evidence directories before
this audit (`05-records-and-box-proofs.txt`): the `alpha.42.dev.1` deploy by
the old two-phase chain (`phase 1 dispatched`, 136 s), one Preloader dump,
one `mtk-eth` dmesg, and the ramoops records of the dpmaif panic. The one
`v5.update.v2` apply on record is `B -> A`, about 75 s, with the `commit`
that followed ([update.md](../runbooks/update.md),
[project-state](../reference/project-state.md)); so is the `kill -9`
respawn. No record claims that the trial timeout, a withheld kick, a
physical key or a cross-slot ramoops read ever ran. The eight
`_local/flash-state.tsv` rows of that day name no evidence
directory.

On the host the nets are proved thinly: `test_v5trial_script.py` runs
`v5trial` against a `v5slot` stub and a `reboot` stub,
`test_v5wdog_c.py` is one self-test of the decision function, and
`S98v5boot`'s trial branch - the lines that decide whether `TRY` is cleared
at all - are asserted by no test (`04-v2-test-coverage.txt`).

So the three mechanisms that make "serial-free" true for a bad image are
inferred from code and host tests. They may well work; nothing on record
shows one of them working.

### 3. MEDIUM: `v5update commit` does not check which slot is running

In the `v5.update.v2` path [v5update](../../rootfs/usr/sbin/v5update)
leaves `pending` (`mode=ab-apply`, `target_slot=<a|b>`) on `/data`, and
clears it only at `commit` or a manual `rollback`. The automatic returns do
not: `v5trial` on timeout removes the trial file and nothing else, and a
Preloader fallback or the panic budget in
[S05v5logd](../../rootfs/etc/rc.d/S05v5logd) only flips `bootctrl`
(`08-commit-and-auto-rollback.txt`).

After any of them the box runs the peer - the old version - with the job
still pending. `cmd_commit` there does not compare `bootslot` with
`target_slot`, nor the running version with the job's: it runs
`v5slot commit`, which clears the old slot's `TRY`, and raises the floor to
the version that is not running. Three texts point an operator exactly
there: `deploy.py` on a failed audit ("`v5update commit` if the box is
fine"), `v5update status` on a `phase=done` job, and the rollback section
of [update.md](../runbooks/update.md) ("`v5update commit` - raises/aligns
floor with restored slot if pending").

The stale `pending` has a second cost: the next `deploy.py` is refused with
"a job is pending", and clearing it by hand costs a `v5update rollback`,
which reboots a box that is already on the slot it names.

`deploy.py`'s own path is safe: it cannot reach `commit` until
`wait_for_boot` has read the new version.

### 4. MEDIUM: the default deploy path has no script test

[test_v5update_script.py](../../tests/unit/test_v5update_script.py) holds
15 tests, all of the two-phase `v5.update.v1` chain; none of `v2`,
`ab-apply`, `trial`, `bootslot` or `v5slot` appears in it. `test_deploy.py`
asserts the `--dry-run` strings and the bundle command;
`test_update_bundle.py` proves the host-side builder. The device-side
`apply`, `rollback` and `commit` of the path `deploy.py` now takes by
default are proved by one hand run on the box. Finding 3 is what that gap
lets through, and the rule was already written: a new tool gets a host test
that proves it refuses (AGENTS.md section 5).

### 5. MEDIUM: `v5wdog`'s SSH probe is fixed to port 22, and `S40ssh` lets the operator move the port

[v5wdog.c](../../src/v5wdog/v5wdog.c) defaults to 22 and `v5wdog.svc` passes
no `--ssh-port`, while [S40ssh](../../rootfs/etc/rc.d/S40ssh) reads `port=`
from `/data/v5/etc/ssh.conf` - an operator document, listed in
`configs/reset/paths.tsv` - and starts dropbear itself on any port but 22
(`09-ssh-port-coupling.txt`).

A box configured that way answers SSH where the probe never looks. After
the 120 s grace and three failed 10 s intervals the dog is withheld, and it
bites 31 s later: a reset about three minutes into every boot, and as
`/data` is shared, on both slots. The three probes are `connect()` calls to
loopback, so "SSH is up" means port 22 accepts a local connection, not
that the box is reachable from the wire.

### 6. LOW: a fallback is hard to see, and a reset may leave little to read

- **Not on the panel.** `system.slot`, `system.fallback_from` and
  `system.slot_pending` are pushed by `v5hwmon` and read by
  `v5ctl status`; `v5webd`, `v5state` and `v5health` contain none of them
  (`06-slot-observability.txt`). The design promised the GUI header and the
  health plane. An automatic fallback - the other slot just failed four
  times - is visible today only as a version that went backwards.
- **A reset leaves nothing of the fault.** Verified after this page was
  first written, from the box and the g26 source (`10-pretimeout.txt`): the
  `mtk_wdt` driver has a pretimeout path, but takes it only when its device
  node carries an interrupt, and the SoC dtsi's `watchdog@12007000` has
  none. The box reports `options=0x8180` (no `WDIOF_PRETIMEOUT`) and no
  `pretimeout` under `/sys/class/watchdog/watchdog0`, so
  `CONFIG_WATCHDOG_PRETIMEOUT_GOV_PANIC=y` in the config has nothing to
  run on: a withheld kick is a bare reset, no panic and no
  `dmesg-ramoops-*`, and the rotated `boot.log` and `dmesg` rings on
  `/data` are all that is left of that boot.

### 7. LOW: the records did not move with the change

- **No release record.** [CHANGELOG.md](../../CHANGELOG.md) has no entry
  under `[Unreleased]` for the A/B work, and
  [VERSIONS.tsv](../../VERSIONS.tsv) has no `alpha.42.dev.*` row, though
  `dev.3` and `dev.5` are on both slots.
- **Row 3 of the parity matrix**
  ([V5_PARITY_MATRIX.md](../reference/V5_PARITY_MATRIX.md)) still reads
  "p39 invariance ... must", and checklist row 3 marks the ADR done over
  it.
- **[AGENTS.md](../../AGENTS.md)** dates the third rung at 2m43 where
  [dev-loop.md](../runbooks/dev-loop.md) measures about 75 s, and its
  invariant 3 still names `S98v5boot` "the only boot-time writer that
  clears `TRY_A`": `S05v5logd` and `S08v5reset` write `bootctrl` during
  boot as well now.
- **Stale words in the code.** `S98v5boot`'s header still says LK "falls
  back to the vendor slot" and that the script never rewrites slot state
  from a B boot; `v5update`'s header, usage and `status` line still speak of
  phase 1 and phase 2; `v5slot`'s `check_boot_image` greps the image for
  the literal `cert1` - a spelling check, where the host builder verifies
  the signature layout.
- **The archive's label** (see "What holds").

## Verdict: which day-to-day cases still need a serial port

| Case | Needs `COM6`? | What carries it |
|---|---|---|
| Host tests, the second rung, a normal `deploy.py` | no | SSH over `br-lan` or `usb0` |
| A new image boots, is unhealthy, and answers SSH | no | the audit fails, the job stays pending, `v5trial` returns at 600 s (not drilled) |
| A new image boots and SSH is dead, the supervisor alive | no | `v5trial` at 600 s; `v5wdog` withholds about 150 s into the boot (not drilled) |
| A kernel panic at boot | no | `panic=10`, Preloader at the fourth `TRY`, the panic budget at the third |
| `rcS` hangs, the supervisor never starts, or the kernel hangs early without a panic | no, but only by hand | nothing is armed: the mains socket, four cycles - or four pulls of the plug (not drilled); Preloader's fallback at the fourth `TRY` does the rest |
| A `boot.img` that LK cannot load | not examined | - |
| Both slots bad, B0 or the GPT damaged | **yes** | the boundary ADR-0050 names |

## Conclusion

The redesign is sound as far as it was built. The vendor overwrite is gone,
the deploy path has no serial in it, the writers gate as designed, the
stock slot is archived whole, and a fallback now lands on V5. Daily
development is serial-free on the path that works.

It is when a change breaks the box - the case the ladder exists for - that
the console is still in reach. On the scope the design sets, only a dead
`boot.img` or two dead slots need `COM6`; but the one mechanism written for
a hung boot was not built, so a hang in `rcS` costs a person four power
cycles by hand, and the three nets that were built have never been seen to
run. Until both are true: **the happy path is off the console; the failure
path is off it too, but not yet off the mains switch.**

## Open items

In the order that closes the most risk first. Each is its own concern.

1. **Build the boot-stage feeder, and drill it once.** Arm at the top of
   `rcS`, independent of `v5super`; hand the device to `v5wdog`; then inject
   a hang into an `rc.d` hook on the box and record the reset and the peer
   boot. Correct checklist row 59 and the health-plane paragraph in the same
   change.
2. **Run each net once on the box, and record it.** A trial left to expire,
   a withheld kick, the WPS key held at power-on, SSH over `usb0` with the
   LAN cable out, a panic on one slot read from the other.
3. **Make `commit` check its slot** - `bootslot` equals `target_slot`, the
   running version equals the job's - and have the automatic returns clear
   `pending`.
4. **Test the `v5.update.v2` path** - `apply`, `rollback`, `commit` - and
   `S98v5boot`'s trial branch, as the `v1` path is tested.
5. **Give `v5wdog` the configured SSH port**, or have it probe the listener
   that exists.
6. **Move the records:** `CHANGELOG.md`, `VERSIONS.tsv`, parity row 3, the
   AGENTS.md cost and invariant 3, the stale headers, the archive's hash
   label.

## Follow-up: fixed the same day, and drilled on the box

The Lead took every finding as work - fix all of it, then drill the nets on
the box - with one scope note: "serial-free" does not include the mains
socket's own port (`COM9`), whose on and off a person at the plug can do.
Each fix is its own PR; the drill ran on the images those PRs built, and
what it found was fixed the same way. Evidence:
(local workstation capture) (its `README.md` indexes
every file); the conclusions are here.

### What was fixed

| Finding | PR | What changed |
|---|---|---|
| 1 HIGH, the boot-stage feeder was not built | #200 | `rcS` starts `v5wdog --boot-stage` before `/data`: it arms the dog (31 s) and kicks it every 5 s while `rcS` runs, lets go after 180 s without the magic close, and hands the device to `v5wdog.svc` when `rcS` returns ([health-plane](../archive/reference/health-plane.md)) |
| 2 HIGH, no run on record | the drill | below |
| 3 MEDIUM, `commit` off its slot | #202 | `commit` refuses off the job's slot and version; `S98v5boot` buries a returned job's `pending` |
| 4 MEDIUM, no script test of the v2 path | #202 | `apply`, `rollback`, `commit` and `S98v5boot`'s trial branch are tested as the `v1` path is |
| 5 MEDIUM, the SSH probe fixed to 22 | #201 | `S40ssh` publishes `/run/v5/ssh.port`; `v5wdog` and `v5probe` read it |
| 6 LOW, a fallback is hard to see | #203 | `slot.fallback` is a row (SEV3); the GUI's footer names the slot, the trial and the fallback |
| 7 LOW, the records | this change | `CHANGELOG.md`, `VERSIONS.tsv`, parity row 3, the AGENTS.md cost and invariant 3, `v5slot`'s `cert1` words, the archive's label in ADR-0050 and the recovery runbook. The stale headers of `S98v5boot` and `v5update` went with #202 |

### What the drill found

Six more defects, none visible from the host:

8. **MEDIUM - the boot storage pass ate the crash records and the panic
   counter** (found while preparing the drill). A file written before the
   clock is stepped is the oldest entry of its class, and the `logs` class
   sits at its cap: the pass deleted the early dmesg rings and the archive of
   a real panic while 48 MB of modem logs stayed. Fixed in #204: the archive,
   the rings, the boot log and the counter are classes of their own
   ([storage-budget](../reference/storage-budget.md), the fourth defect).
9. **LOW - `v5trial` named a reboot binary the image does not have.** The
   trial's expiry flipped `bootctrl` and then stayed up (#206).
10. **LOW - `v5trial`'s manifest could never be up.** A script unit run by
    its shebang is `/bin/sh /usr/sbin/v5trial` in `/proc`, and the roster
    matches a manifest's command line exactly: the row was down at every
    boot, and the first deploy's audit with it (#207).
11. **LOW - the incident ledger was trim fodder beside its own snapshots.**
    The boot after a trial return deleted `incidents.tsv` (#208; the fifth
    defect).
12. **LOW - the records said Preloader gives a slot four hung boots.** It
    gives it three: `TRY` is counted before it is judged, so 1, 2, 3 boot and
    the fourth attempt goes to the peer. The hang-on-request hook asked for
    four and its own guard - "the peer slot is at its `TRY` limit; this boot
    must come up" - saved the fourth boot, which was already the peer's.
    Fixed in #210: the hook asks for three at most, and the runbook says why.
13. **HIGH - the panic budget could not switch slots.** `v5slot` mounted its
    four-fold gate's candidate under `/mnt`, a directory of the read-only
    rootfs until `S30modem` mounts a tmpfs there; at `S05` the `mkdir` failed,
    the switch was refused with its stderr thrown away, and the counter was
    reset as if the budget had been spent. Measured: three `sysrq` panics in
    a row, `panic-streak` at 0, `bootctrl` unchanged. The WPS-key switch in
    `S08v5reset` (also before `S30`) had the same failure; `v5trial` and
    `v5update` run after `rcS` and never did. The host tests set
    `V5_SLOT_MNT` to a writable directory and so never ran the default. Fixed
    in #209: the gate mounts under `/run`, the budget says what happened, and
    a refusal no longer spends it. Drilled again on the image that carries
    it (below): the third panic switched the box to the peer.

Two facts of the box that are not defects but belong here: **a boot the dog
reset leaves nothing in pstore** - `console-ramoops` records appear only
after a `kmsg_dump`, a panic or a soft reboot - so the trace of a reset is
what `/data` held (`boot.log`'s synced line, `messages.log`); and the
supervisor's feeder logs its withholding through `v5logd`, where it survived
the reset that followed 25 s later.

### What was drilled

All of it over SSH from the update chain, no console and no hand at the
switch. Times are UTC.

| Net | Image and slot | What happened | Evidence |
|---|---|---|---|
| Trial expiry at its default 600 s | dev.6 on B, A on dev.5 | audit FAIL (`service.v5trial=down`, finding 10) left the job pending; at 13:00:35Z `trial on slot b expired (uptime 602s >= 600s); rolling back to slot a`; back on A in 53 s | `02`-`05` |
| D1: the chain, committed | dev.7 A -> B | 13:13:00-13:15:26Z: bundle built and pushed, apply, one soft reboot, audit ok at 62.1 s, commit ok, floor dev.7; the boot-stage dog's handover in dmesg (armed 4.19 s, `rcS finished; handing the dog over` at 30.34 s, the supervised feeder armed at 31.49 s); 15 classes in `v5disk status` | `11`, `12` |
| D2: a shortened trial | 43.dev.1 B -> A, `--no-commit` | deployed 13:18:59Z, audit ok 62.0 s, the job pending; the trial file shortened to uptime 139 s; returned to B at 13:22:25-59Z; `S98v5boot`: `pending job of slot a is not running; burying it` | `13`, `14a`-`14d` |
| D2: `commit` off its slot | B after the return | a hand-crafted pending job for A: `v5update commit` -> `FAIL: not on the job's slot`, rc 1; `v5update rollback` -> `already on slot b: job and trial cleared, nothing to reboot`, rc 0, uptime unchanged | `16` |
| D3: a hang in `rcS` | B on dev.7, `echo 4 > /data/v5/run/boot-hang` | three hung boots of about 228 s each (13:23:43Z -> 13:35:08Z), each reset by the dog and each logged `rcS: hanging on request, N more after this one`; the fourth boot was A's - `boot-hang dropped: the peer slot is at its TRY limit`, `bootdone: fallback from slot b (peer_try=0x04)`, `bootctrl=0f000100000e04010000`, `fallback_from=b`, no job, no trial | `17`-`19b` |
| D4: a withheld kick | B on dev.7 | `/run/v5netd.sock` removed at uptime 203 s; 29 s later `critical signal failed (super=1 netd=0 ssh=1, streak=3); withholding watchdog kick`; ssh gone about 50 s after the removal; back on the same slot 45 s later | `21`, `21b` |
| D5: `kill -9 dropbear` | B on dev.7 | the listener respawned by `v5super` in 0.7 s, `restarts=1`, the session that ran the kill still alive | `22` |
| D6: the panic budget | B on dev.7 | three `sysrq` panics, each archived as `dmesg-ramoops-0` and counted (1, 2), and at the third **the counter went to 0 and the box stayed** - finding 13 | `23`-`23c` |
| D6 again, on the fix | A on 43.dev.2 (from cb29c57, by the chain from B at 14:22Z: audit ok 60.1 s, committed, floor 43.dev.2) | three `sysrq` panics at 14:24:56, 14:25:59 and 14:27:02Z, each archived and counted (1, 2); at the third `boot.log` holds `panic budget: 3 panics in a row; switching to slot b`, then `sync` and the forced reboot; the box came up on B (dev.7) at 14:28:04Z, `bootctrl=0e000100000f00010000`, `TRY_b` cleared, the counter at 0 | `25a`-`25c` |
| Home again | A on 43.dev.2 | `v5slot switch a --yes` at 14:28:34Z, on A at 14:29:22Z: `bootctrl=0f000100000e00010000`, both `TRY` at 0, `fallback_from=none`, no job, no trial, floor 43.dev.2; Slot B holds dev.7 | `24` |

Back from B to A after D3 by `v5slot switch a --yes`, from A to B before D4
by `v5slot switch b --yes`, and home to A after the last drill the same way:
each one soft reboot, each landing with `TRY` cleared and
`fallback_from=none`. The drill ended with the box committed on A
(`43.dev.2`), Slot B on `dev.7`, and neither a job nor a trial pending. One
slip is on record: hunting finding 13, a `v5slot switch a --yes` was run by
hand without the device lock, labelled "dry" by mistake; it wrote `bootctrl`
to A-preferred while the box ran on, and the next deploy rewrote the pair
(`23b-d6-why-no-switch.txt`).

### What still needs a hand at the box

- **SSH over `usb0` with the LAN cable out.** The box brings `usb0` up at
  `S18usb` (`169.254.9.1/16`); this host has no NCM binding for it and no
  cable in the port.
- **The physical keys** (WPS held at power-on, Reset held at power-on).
  Nobody pressed them. `S08v5reset`'s switch shares the gate that finding
  13 broke and #209 mended, and it has not been run on the box since.
- **A `boot.img` LK cannot load** (the verdict table's "not examined").

### The verdict table, after the drill

| Case | Needs `COM6`? | Carries it, and what is on record |
|---|---|---|
| A new image boots, is unhealthy, and answers SSH | no | the trial returns it at 600 s (drilled), or sooner (drilled at 139 s); the job is buried, the floor not raised |
| A new image boots and SSH is dead, the supervisor alive | no | the feeder withholds about 150 s into the boot (drilled: reset 50 s after the signal died); the trial at 600 s |
| A kernel panic at boot | no | `panic=10`; the budget switches to the peer at the third (drilled on 43.dev.2: the switch and the reboot at 14:27Z); Preloader at the fourth attempt |
| `rcS` hangs, or the kernel hangs early without a panic | no | the boot-stage dog resets at about 228 s; Preloader gives the slot up at the fourth attempt (drilled; 11.5 min to SSH) |
| SSH over `usb0`, the physical keys | no, not drilled | need a hand at the box |
| Both slots bad, B0 or the GPT damaged | **yes** | the boundary ADR-0050 names |
