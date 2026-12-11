# ADR-0042: a completed boot arms the kernel's own reset

Status: **accepted 2026-11-25**

> V6 applicability: V5 userspace only - historical for V6; the arming chain is `S98v5boot`/`S05v5logd`/`S35lan`, which V6's procd-based boot does not carry.

## Context

On 2026-11-23 the box stopped answering management for two and a half
hours: every component that needed `rtnl_lock` froze, everything else kept
running, and the only way back was a serial reboot. No automatic reset
fired, no stack was kept, and the pstore record that would have named the
holder was never visible (`docs/investigations/wedge-2026-11-23.md`).

Three separate defects produced that outcome:

1. The hardware watchdog ships **dark** (opt-in twice: `--watchdog` or
   `/run/v5/watchdog.enable`). Even armed, its feeder is `v5super`'s own
   loop, so it proves only that the supervisor is spinning - the wedge had
   `v5super` alive while the netlink plane was dead.
2. The kernel's hung-task detector was compiled but `hung_task_panic=0`,
   so the D-state tasks that were the wedge's visible symptom produced a
   warning nobody kept and no reset.
3. `/sys/fs/pstore` was an empty sysfs directory: BusyBox init never mounts
   the pstore filesystem, so the records the kernel **did** recover were
   invisible. The earlier conclusion that the ramoops write path was broken
   was an observer error (2026-11-25: the record was in the region, and one
   mount produced `dmesg-ramoops-0`, 135,664 B, naming the holder).

## Decision

**The box's automatic reset is the kernel's panic path, armed only by a
completed boot.**

1. `S98v5boot` - after the four gate conditions pass and before the TRY_A
   early exit - sets `kernel.hung_task_timeout_secs=120`,
   `kernel.hung_task_panic=1`, `kernel.softlockup_panic=1` and
   `kernel.hardlockup_panic=1`, and logs one line. This is the last rcS
   step, so only a rootfs that completed its whole service list arms it.
   A boot that hangs or fails earlier does not, which keeps LK's retry and
   the vendor-slot fallback intact and keeps one bad image from
   panic-looping into a mirror ([ADR-0014](0014-boot-success-handshake.md),
   [ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md)).
2. `S05v5logd` mounts `pstore` before it copies records, and copies each
   record under the record's own time so a later crash cannot overwrite an
   earlier one. The mount is idempotent and best-effort.
3. `S35lan` waits up to 10 s for `eth0` carrier after the bridge is up; if
   it is still 0 it performs one down/up and logs the outcome. Measured
   2026-11-25: the panic reset left `eth0` up with NO-CARRIER and the box
   was unreachable until one toggled it.
4. The hardware watchdog stays opt-in. It is not the automatic reset:
   its feeder cannot see the failure class that actually happened, and a
   warm reboot can leave it armed with no userland left to disarm it. The
   kernel path leaves a stack; the watchdog leaves nothing.

The chain is: a task enters an uninterruptible wait for 120 s ->
`khungtaskd` panics and its report names the mutex holder -> the panic
dump lands in ramoops -> `panic=10` in the cmdline resets the box -> S98
arms it again -> S05 mounts pstore and keeps the record -> S35lan repairs
the wire.

## Consequences

- A task that is genuinely in D state for 120 s now costs a reboot. Normal
  D-state waits are seconds; the wedge was hours. The cost is accepted.
- **A persistent post-boot D-state becomes a reboot loop.** Each panic boot
  reaches S98, clears `TRY_A` and arms again, so LK's four-retry fallback never
  runs and the vendor mirror never happens: the box reboots about every 2.5
  minutes until an operator stops it (the mains socket is the switch). That is
  the failure this decision accepts, and it is bounded by a follow-up the next
  round owes: a panic budget (three resets without a clean window, then do not
  arm) and a `recovery.off` marker an operator can create over the console.
- A panic that happens in the first seconds of a boot, before S98, is not
  covered by this path. LK's retry and the vendor fallback are the cover
  there, unchanged.
- The record is only as good as the next mount: `S05` must run before
  anything overwrites the ramoops dmesg slots. It is the second rc.d step.
- The update chain's phase-1 kernel is still the 2026-11-20 build with the
  g17 DTB, so it does not reserve the g18 ramoops region and can overwrite a
  record that predates an update (measured 2026-11-25: the drill's record was
  gone after a chain that ran two phase-1 boots). The record path is sound for
  a panic followed by a normal reset; rebuilding the update kernel per
  generation is the fix and is not part of this ADR.
- The hardware watchdog remains a separate, still-unfinished drill. Its
  row in the health plane stays absent for the same reason as before: a
  row for an unarmed feature would read `unknown` forever.

## Proof, 2026-11-25

A test module (`v5rtnl_hold.ko`, `_local` only) took `rtnl_lock` in a
kthread and slept. With `hung_task_timeout_secs=30` and
`hung_task_panic=1`, the box panicked, reset, and came back with a new
boot id (`0adaae85` -> `6298cf52`); `TRY_A` read 00 after the boot. The
pstore record contains, at line 1172:

    INFO: task hostapd:1705 is blocked on a mutex likely owned by task v5rtnl_hold:4468.

which is the sentence the 2026-11-23 investigation could not produce. The
same reset boot came up with `eth0` NO-CARRIER; one down/up restored it,
which is what S35lan now does by itself. Evidence:
(local workstation capture).

## Alternatives considered

- **Arm the hardware watchdog by default.** Rejected: its feeder sees only
  the supervisor, the wedge had the supervisor alive, a warm reboot can
  leave the card armed, and a reset leaves no stack.
- **Feed the watchdog from the health plane's verdict.** Rejected: a
  restarted health daemon would become a box reset, and a frozen producer
  currently still reads green (the claim row judges the value, not its
  producer's age), so the gate would be both too eager and too blind.
- **Mount pstore in S35lan.** Rejected: S05 owns the boot ring and the pstore
  copy, and it runs first; two owners of the same evidence is the defect
  this repository keeps paying for.
- **Leave the panic off and rely on the operator.** Rejected: that is the
  2026-11-23 status quo, and it cost a serial session.

