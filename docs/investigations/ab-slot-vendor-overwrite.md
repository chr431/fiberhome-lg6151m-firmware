# The vendor slot reverts slot A: re-confirmed with byte evidence

> **Status of this page.** The behaviour itself is already documented in
> [lk-raw-shell section 11](../runbooks/lk-raw-shell.md) (observed
> 2026-11-09). This page exists for the 2026-11-11 re-confirmation, which
> produced a cleaner fingerprint than the first observation, and for the part
> that is still unknown: **which component does the write**.

## What was measured on 2026-11-11

A V5 alpha.11 image failed to bring the LAN up, LK fell back to slot B, and
every later A boot behaved impossibly: the kernel banner said
`Linux version 5.15.134` while the command line said
`root=/dev/mmcblk0p26 bootslot=a` - the vendor kernel with our rootfs, hence
an empty `/dev` and `v5super: bind: No such file or directory`.

From the LK raw shell, with no Linux involved:

```
dd if=/dev/mmcblk0p25 bs=1024 count=1024 | md5sum  # A slot boot
  aa05933e0effaf94b7eaaa63a036bba1
dd if=/dev/mmcblk0p38 bs=1024 count=1024 | md5sum  # B slot boot
  aa05933e0effaf94b7eaaa63a036bba1
dd if=<our boot-g5.img> bs=1024 count=1024 | md5sum   # what A should hold
  7ee9ae322c3ab550f485016f608b77b1
```

`boot_a` had become byte-identical to `boot_b` over that region, and our boot
image was gone. The kernel in the A slot of the following boots was the
vendor 5.15 kernel - exactly what section 11 predicts.

Difference from 2026-11-09: this time **p26 was not reverted**; it still held
our rootfs (which is why the symptom was "vendor kernel + our userspace"
rather than "everything vendor"). So the revert is not guaranteed to be
atomic over both partitions, and a restore must assume either may have been
touched.

## 2026-11-11 17:0x: a fallback with a good image (TRY_A overflow)

This one was not caused by a bad image. At 16:5x the alpha.13 release rootfs
had been written to p26 and read back byte-identical, and that same image had
already booted. The bootctrl block read `0f 04 01 00 00 0e 00 01 00 00`
before the reboot: **TRY_A was 4**. LK chose slot B on the next boot.

From the LK raw shell, before any restore:

```
bootctrl  0e 00 01 00 00 0f 00 01 00 00    # B active, A priority 0
```

Whether the vendor side also reverted p25/p26 this time is **not known**: the
recovery plan wrote both partitions before anyone hashed the old contents.
What is known is the trigger - a TRY overflow - and that the same p26 image
booted again after it was restored from `/data`.

Recovery, in order:

1. operator power cycle, LK trapped, `init=/bin/sh` raw shell;
2. p26 restored from `/data/v5/rootfs-a13.squashfs` and verified
   (`b04ee987…c073`);
3. p25 restore refused by its own gate: `/data/v5/boot-g5.img` is the
   **alpha.10** boot image (`05775b58…f29f`); the p25 readback hash matched
   that gate's expectation instead of the alpha.12 image, so no bootctrl was
   written;
4. bootctrl written to A (`0f 00 …`) and the box booted the alpha.10 kernel
   with the alpha.13 rootfs - which works, and gives SSH on the **2.5G** port
   because the alpha.10 kernel predates the 1G-port SGMII fix;
5. over that SSH, `boot-g5.img` (alpha.12, `556ed8ca…8dfbf`) was uploaded and
   written to p25, read back byte-identical.

One A boot later TRY_A read `0x01`, which settled the open question in
[board-facts](../reference/board-facts.md) section 1.2. The fix ships in
alpha.14: [ADR-0014](../adr/0014-boot-success-handshake.md).

## Why it matters for diagnosis

- "The A slot is broken" is not a conclusion until p25 has been hashed: a B
  boot may have replaced it.
- Read the bootctrl block first. `0f 04 …` means LK spent its retries, not
  that the kernel or rootfs is bad.
- The signature of this state is a `bootslot=a` boot that prints a 5.15
  kernel, an empty `/dev`, and our services failing to bind.
- Recovery is p25 (+ p26 when in doubt) from verified copies, then a
  power cycle - not a rootfs rebuild.

## The writer, identified 2026-11-22

The writer is **not** the LK and not an explicit fallback-only hook: it is
the vendor rootfs's late-init service `/etc/init.d/zmtk_boot_done`
(`S99zmtk_boot_done`), read out of rootfs_b (p39, mounted read-only; full
files and hashes in (local workstation capture)). The
mechanism, now closed end to end:

1. **Counter.** The stock LK (lk_a/lk_b, `5550839c…`, never touched by V5)
   increments `TRY_A` on every A boot. The block lives in `misc` (p1, byte
   2048): priority A 2060, try A 2061, success A 2062, uptype A 2063,
   priority B 2065, try B 2066, success B 2067, uptype B 2068 -
   `/lib/upgrade/bootctrl.sh` is the field table, and it matches the ten
   bytes our tools read at 2060 (`0f 00 01 00 00 0e 00 01 00 00`).
2. **Fallback decision - LK only.** At `TRY_A > 03` LK boots slot B and
   demotes A's priority (post-fallback `0e 00 01 00 00 0f 00 01 00 00`).
   LK's strings (`bootctrl_get_current_slot`, `bootctrl_switch_slot`,
   `slot-retry-count:a`) show slot selection plus counter handling and
   **nothing else** - no partition copy.
3. **The write - vendor userspace.** Booted as slot B, at the end of init
   the service runs `boot()` → `check_bootctrl()` → `ql_ab_status_check()`:
   **while `current_slot = _b` and `retry_a > 0x03`, it calls
   `ab_image_sync "_a"`** (kmsg `[QL_AB] restore _a`), then clears `TRY_A`.
   `ab_image_sync("_a")` walks `PARTITION_LIST_A` - **sixteen A/B pairs**
   (preloader, mcf1/2, md1img, md1dsp, spmfw, pi_img, dpm, medmcu, sspm,
   mcupm, lk_a, tee_a, boot_a, rootfs_a, connsys_gnss_a) - and
   `clone_image_adapter` performs a raw **`dd if=<B twin> of=<A twin>`** of
   each full partition.

That is the whole phenomenon: p25 becomes byte-identical to p38 because the
copy's source is boot_b (still the stock image), p26 becomes
byte-identical to p39 because the source is rootfs_b. The other fourteen
twins are written with identical bytes, so the *effective* damage is the two
partitions V5 owns; on a board whose lk_a/tee_a ever diverged from lk_b/tee_b
the repair would revert those too.

### Why the negative control stayed negative

The 2026-11-12 control wrote `TRY_A = 0` along with B-active, so
`ql_ab_status_check`'s condition was false. The service's *other* repair
branch (`check_bootctrl`: `success_b != 1` → `ab_image_sync "_a"`) is the
**stock sysupgrade-activation path** - a slot that finishes its first boot
after a stock upgrade mirrors itself over the inactive one - and V5's writes
keep both success flags at `01`, so that branch is dead in our environment.
Both documented reverts are the `retry_a > 3` branch, and both are consistent
with one rule: **the repair runs only when a vendor B boot completes init
with slot A's retry counter overflowing** - which is why a fallback that
never reaches `S99` (early power cut) can leave slot A intact, and why
`S98v5boot` clearing `TRY_A = 0` every completed boot (ADR-0014) keeps the
condition from ever existing in steady state.

### Fingerprints for the next observation

A fallback boot that reaches the vendor's late init prints, on kmsg:

```
[QL_AB] retry_a:04,retry_b:00 current_slot=_b
[QL_AB] restore _a
[QL_AB] enter ab_image_sync
Cloning /dev/mmcblk0p38 to /dev/mmcblk0p25
Cloning /dev/mmcblk0p39 to /dev/mmcblk0p26
```

Capturing those lines on a live fallback would be the final in-vivo
confirmation; the static evidence above makes the controlled experiment
(hash p25 → boot B with `TRY_A = 4` → hash again) unnecessary for the
mechanism, and it would still cost a fallback, so it stays unperformed.

## 2026-11-12: an explicit B-active boot did NOT revert (one negative sample)

The slot-B control boot of 2026-11-12 (md1:5 discrimination, see
[ccci-rpcd-fsd](ccci-rpcd-fsd.md) round 23) wrote bootctrl to B-active
deliberately - no fallback, no TRY overflow - and the vendor system ran
twice, ~20 minutes total. Afterwards, from the LK raw shell, both images
were verified byte-exact against their pre-boot identities:

    p25 full 32MiB   md5 3851a537cc664253b435f541c9b2f987  == boot-g6.img
    p26 13021184B    md5 304ff9d62c0bc650d404f13b9453a4ac  == rootfs a23-dev

So the writer (still unidentified) does **not** fire on every vendor boot.
Both documented reverts followed LK *fallback* (a TRY overflow, a failed A
boot), which keeps candidates 1-3 alive but bounds the trigger to the
recovery path - or to time intervals longer than 20 minutes. One sample;
verify, don't assume.

## Operating rules until then

- The gate is in the tool, not the operator:
  [lk_bootctrl](../../tools/devkit/lk_bootctrl.py) refuses a slot-A write
  unless p25 and p26 hash-match `_local/flash-state.tsv`
  ([ADR-0015](../adr/0015-image-provenance.md)). There is no override flag.
- Keep `/data/v5/boot-g5-alpha12.img` (md5 `dd5df666…`) and the newest
  `rootfs-alpha.16.dev.N.sq` on `/data` as the restore sources; never overwrite them
  with unverified builds, and record what they are in flash-state.tsv.
- After any B boot, restore and verify p25 before diagnosing an A failure.
- Vendor-slot operations:
  [vendor-slot-operations](../runbooks/vendor-slot-operations.md).

Evidence: (local workstation capture) and
(local workstation capture).
