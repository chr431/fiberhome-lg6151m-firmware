# ADR-0043: the Reset key restores the image's defaults, after ten seconds

Status: **accepted 2026-11-27**

> **Amended by [ADR-0050](0050-dual-v5-ab-slots.md) (2026-12-02):** Early boot
> key sampling (`S08v5reset` + `v5keyd --boot-check`) now checks a continuous
> 5 s hold of either Reset (`pio 110`, factory reset before `/data` consumers)
> or WPS (`pio 1`, force switch to peer V5 slot without serial). Runtime Reset
> (10 s hold) behavior remains unchanged.

> **Accepted 2026-11-27 by the Lead** in the working session: the gesture
> and its scope as proposed, and the device tree as the way to reach the key.

> V6 applicability: revised for V6 by ADR-0060 - `v5keyd` carries over as a feed daemon (decision 2), while the reset action (`v5reset` and its default path list) is V5 userspace.

## Context

The product has a Reset hole on its bottom label - the vendor's own web text
tells a user to hold it "8 秒以上" to restore the factory defaults - and V5
could not see it. Nothing in the image read a key, and nothing in V5 was a
"restore defaults" at all.

Two readings settled where the key is, and they disagree.

- **The stock device tree** puts `RESTORE_KEY` on pio 6 and `WPS_KEY` on pio
  1. The vendor kernel registers them, and **no program in the shipped
  firmware reads them**: the one that would, Quectel's `ql_key_controller`,
  has no `rc.d` link and is in neither start list.
- **The vendor's own board driver** (`fhdrv_kdrv_board.ko` and its `_impl`
  half) keeps a table named by hardware configuration word, and for this
  board (`0x10007060`) `IN_SYS_RESET` is its GPIO 386 - **pio offset 110**,
  an input, pressed when it reads 0. `peripheral` polls it every 100 ms
  through that driver and sorts a press into four tiers by duration, each
  with its own action and LED pattern. The same table puts the WPS key on
  pio 1, which agrees with the DT, and the WiFi lamp on pio 191, which V5
  lights: so the arithmetic that maps 386 to 110 is checked twice against
  hardware that works.

The stock DTB describes MediaTek's EVB, as it does for the front panel:
none of the seven panel lamps is in it either. **pio 110 is named by no node
in either tree**, so V5 had no way to see the Reset key; pio 6 is the EVB's.
On the box, pio 110 exported and read for 30 s answers a solid high, the
shape of a pulled-up input nobody is pressing. What has **not** been done is
a press: that this unit's hole is on pio 110 is one probe away. Evidence:
(local workstation capture) and
(local workstation capture).

## Decision

1. **The board DT describes the product's key.** `gpio-keys` gains a button
   on `&pio 110`, active-low, `KEY_RESTART`. The EVB's pio 6 stays and reports
   the same code, so the image is right whichever pad a unit's hole turns out
   to be on; once the press probe has answered, the pad that is not the hole
   can go in a later generation. This is a DTB change, so it is **generation
   g19** ([ADR-0041](0041-g18-one-field-profile.md): a DT node is one of the
   things only a generation can carry); the kernel config does not move.
2. **One destructive gesture: hold the key for 10 seconds or more.** The box
   then restores the image's defaults and reboots (a soft reboot). A shorter
   press does nothing but acknowledge itself - the panel, one log line, a
   counter - so the key can be tried without a consequence.
3. **A key that is already down when the reader starts counts for nothing**
   until it has been seen up. A jammed key, or a pad wired to ground, cannot
   reset a box: it is published as `key.stuck`, the panel says so, and the
   health plane carries the row.
4. **"Defaults" means the image's defaults, nothing else.** The paths a reset
   removes are one tracked table,
   [configs/reset/paths.tsv](../../configs/reset/paths.tsv): the operator's
   documents and credentials (`/data/v5/etc`, `/data/v5/secrets`), the uplink
   plugin, the device's own SSH host keys, the traffic history and the DHCP
   leases. Each owner regenerates what it needs when the file is absent, which
   is the same path as a first boot and as `DELETE
   /api/v1/control/<domain>`. **The list is an allowlist of removal**: a path
   the table does not name survives.
5. **What a reset never touches:** p25, p26, p39 and the boot-control bytes;
   the update chain's own state - its floor, a pending job, the backup pair,
   the rollback class; the storage pin; the vendor NVRAM under `/mnt/vendor`;
   and the system's evidence - logs, the incident ledger, the pstore copies.
   The identity material goes **with** the operator state: a reset device has
   new SSH host keys and a new GUI certificate, so nobody who knew the old
   device can stand in for it.
6. **The destructive act happens once, at boot, before anything has read the
   old documents.** A request (`v5reset request`) writes a marker and is
   refused while an update job is pending; `S08v5reset` performs the removal on
   the next boot, before `S15netid`, and removes the marker only after the
   whole set is gone and synced - a power cut in the middle resumes where it
   stopped. `v5reset plan` prints the set and writes nothing.
7. **Two doors ask for it:** the key daemon, and an operator over SSH. A GUI
   button is not part of this decision.

## Consequences

- **An unauthenticated physical act deletes credentials.** That is what a
  reset key is on every CPE, and the ten-second hold is the only guard. After
  a reset the GUI stands on its published default again, so "whoever signs in
  first owns the GUI" ([ADR-0027](../archive/adr/0027-gui-password.md)) applies a second
  time; `must_change` forces the change at that first sign-in.
- **On this lab unit a reset costs:** the uplink plugin and its configuration
  (reinstalled by hand), the WiFi passphrases (new random ones; the phone
  cannot rejoin until an operator reads them or sets new ones over the GUI on
  a cable), the GUI password, every operator document, the traffic history,
  and the SSH host key the workstation pins. The drill therefore backs the
  table's paths up first and puts them back after.
- **`health.overall` reads `down` while a key is held at the reader's
  start.** That is the intent of decision 3: a jammed key is a fault, and
  hidden faults are what the plane exists to end.
- **The panel belongs to the key while it is held:** its channels light one
  per 2 s pass, all of them once the ten seconds are up, until the reboot.
  A release before that returns the panel at the next pass.
- A reset is one more writer under `/data/v5/run`, one more rc.d step and one
  more service; the boot-order contract, the state-bus budget and the health
  registry each grow by one row.

## Alternatives considered

- **Read the key through the GPIO character device and leave the DT alone.**
  Rootfs only, and reachable through the update chain without a generation.
  Rejected: it leaves the board DT saying the Reset key is somewhere it is
  not, and splits the keys over two subsystems - the WPS key is already an
  input event.
- **Trust the DT's pio 6 alone.** Rejected: it is the EVB's pad, and the
  firmware the product ships never reads it.
- **The vendor's use: a power key.** Its long press toggles the modem for a
  battery variant. A mains-powered CPE has no such state to offer.
- **A short press that reboots.** The mis-press costs more than it returns;
  a soft reboot is already one GUI request, one SSH command or
  `ctrlaltdel`.
- **Release inside a window (10 to 20 s) instead of a threshold.** A jammed
  key would never fire, but everybody who holds a reset key "long enough" and
  lets go at 25 s gets a cancel and a support call. Decision 3 gives the
  jammed-key safety without the trap.
- **Wipe in place and reboot.** Running owners can write a document back
  between the removal and the reboot. Decision 6 removes that window.
- **The key held while powering on.** Deferred: the supervised reader starts
  only after `rcS`, so a box whose boot a persisted document breaks still
  needs the console, and that case has not happened. It is additive to this
  design, not a change to it.
- **Keep the SSH host keys and the GUI certificate.** Convenient for the one
  operator who pins them; rejected for the reason in decision 5.

## Verification

Host: the classifier (press, hold, release, held-at-start, bounce, a refused
request) as a C core test; `v5reset plan/request` and `S08v5reset` against a
fake `/data`, including a marker left behind by an interrupted run; the reset
table against every persisted path the image's code names; the DT oracle
([ADR-0023](0023-board-dts-in-git.md)) moved for g19.

On the box, 2026-11-27, after the image went on by the update chain
(`alpha.39.dev.2`, g19): a 6256 ms press only acknowledged itself, and a
10019 ms hold asked `v5reset`; the next boot emptied the five directories
and removed the leases file, and kept the update state, the logs and the
ledger. Two things in that order are not done: the press probe on the old
image was skipped, so the hole is known to be on one of the two pads and
not on which; and the stuck-key rehearsal is still to be walked. The
panel does not step once a second either - it steps with `v5led`'s 2 s
pass, which the [runbook](../runbooks/reset-key.md) now says. Evidence
(local workstation capture).
