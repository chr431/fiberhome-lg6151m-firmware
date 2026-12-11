# ADR-0014: a completed boot clears LK's TRY_A

Status: **accepted 2026-11-11**

> **Amended by [ADR-0050](0050-dual-v5-ab-slots.md) (2026-12-02):** Under the
> dual-V5 A/B layout, `S98v5boot` is now slot-aware (`bootslot=a` clears `TRY_A`
> at `p1@2061`, `bootslot=b` clears `TRY_B` at `p1@2066`), preserves priorities
> and peer `TRY` (recording `fallback_from` if peer `TRY >= 4`), and defers
> clearing when `/data/v5/update/trial` is active (`v5trial` / `v5update commit`).

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 4 carries the A/B write boundaries over.

## Context

LK keeps a ten-byte boot-control block at p1 offset 2060. Byte 1 is slot A's
TRY counter. On 2026-11-11 the counter was measured at `0x04` at the start of a
boot whose p25/p26 were the freshly flashed release pair; LK chose slot B and
the vendor side demoted A to priority 0. The image was not at fault - it had
booted from those partitions minutes earlier ([the
incident](../investigations/ab-slot-vendor-overwrite.md)). One A boot after the
restore took TRY_A from `0x00` to `0x01` with no write in between, which
settles the open question in [board-facts](../reference/board-facts.md) section
1.2: **LK increments TRY_A on every slot-A boot and falls back when a boot
starts above 3.**

V5 had no handshake. Every A boot spent one of four retries, so a normal
development session - a handful of reboots - could lose the slot and cost a
raw-shell recovery. The vendor firmware clears the byte late in boot
(`S99zmtk_boot_done`); V4's own firmware deleted that script and wrote zero
itself.

## Decision

1. [S98v5boot](../../rootfs/etc/rc.d/S98v5boot) is the boot-success handshake.
   It runs last in `rcS`, after the LAN, WiFi, modem and SSH services, so
   reaching it means our rootfs completed its whole service list.
2. It rewrites the ten bytes at p1 offset 2060 with slot A active and TRY_A = 0
   (`0f 00 01 00 00 0e 00 01 00 00`), through `/dev/mmcblk0p1` only, then
   reads them back and logs the verdict.
3. It writes only when the four-fold p26 gate holds - the same conditions
   [p26_gate.py](../../tools/devkit/p26_gate.py) verifies on the host - and only
   when `/proc/cmdline` says `bootslot=a`. A B boot never rewrites slot state.
4. It is idempotent: if TRY_A already reads 0, it logs and exits without a
   write. A gate failure or a readback mismatch logs and exits 0; boot control
   must never take the management channel down.

## Consequences

* A successful boot resets the retry budget, so reboots no longer accumulate
  toward a fallback. An image that hangs or panics before `S98v5boot` keeps its
  count and LK still retries the slot - the retry mechanism keeps working for
  the failure it was built for.
* The success criterion is "our userspace completed rcS", not "the WAN is up".
  A boot with a dead modem or no carrier still clears the byte. That is
  deliberate: a slot that boots and offers a shell is recoverable, and tying
  the slot's life to the operator's network would burn it for an outage.
* One eMMC page program per boot while the byte is dirty; none once it is 0.
* The gate exists twice, on the host (`p26_gate.py`) and on the device
  (`S98v5boot`), because the device has no Python. A unit test pins both sets
  of conditions and says so in the script header; changing one alone is a
  defect.
* Recovery is unchanged: a fallback still means restoring p25/p26 from verified
  copies in the raw shell. After this ADR the likely cause of a fallback is a
  genuinely unbootable image, not a counter.

## Alternatives considered

* **Clear the byte in `S35lan`.** Too early: the LAN and SSH services have not
  run yet, so a rootfs that fails after the bridge would still reset the count.
* **Clear it from a daemon after the first successful WAN probe.** Rejected:
  it ties slot health to the operator's network and adds a second writer with
  its own failure modes.
* **Stop LK from retrying (write TRY_A = 0 and never let it increment).** Not
  possible without replacing LK, and the retry is valuable for a truly broken
  image.
* **Do nothing; rewrite the byte by hand after a fallback.** That is the status
  quo that failed: the cliff is four boots away and the recovery costs a
  power cycle and a raw-shell session.
