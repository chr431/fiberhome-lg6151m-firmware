# ADR-0025: the update chain - signed bundles, a two-phase apply, and a floor against rollback

Status: **accepted 2026-11-19**

> **Amended/Superseded in normal flow by [ADR-0050](0050-dual-v5-ab-slots.md) (2026-12-02):**
> Symmetric dual-V5 A/B OTA (`v5.update.v2`, `deploy.py` default) replaces the
> two-phase `boot-update.img` apply with direct inactive-slot writes (`a -> p38/p39`,
> `b -> p25/p26`), one soft reboot, and `v5trial` 600 s monotonic auto-rollback.
> Legacy `v5.update.v1` remains available via `--legacy-v1` only for pre-`alpha.42` images.

## Status

Accepted 2026-11-19. Closes roadmap P6.4 and parity rows 61/62
([V5_PARITY_MATRIX.md](../reference/V5_PARITY_MATRIX.md)); the operator flow
is [docs/runbooks/update.md](../runbooks/update.md) and the measured runs are
(local workstation capture).

> V6 applicability: V6 decision pending - ADR-0061 settles the V6 upgrade chain, its signing, persistence and trial.

## Context

Until this decision every p25/p26 write came from the workstation: `make drill`
decides and flashes, over serial from LK, with the host holding the hashes.
That is a fine lab loop and a poor product: roadmap R16 says unsigned updates
are not allowed, and row 61 wants the box itself to apply a signed p25+p26
pair with anti-rollback. Three hard constraints shape the only safe design:

1. **A running system cannot write its own root.** Slot A's root is the
   squashfs on p26, mounted read-only and read continuously; a live `dd` to
   p26 corrupts the running system's backing store, and an interrupted one
   leaves slot A unbootable with no commit point.
2. **Slot B is not ours to write.** p39 is the vendor rollback baseline and
   read-only by [AGENTS.md](../../AGENTS.md) invariant 1, so "write the
   inactive slot, then switch bootctrl" - the classic A/B update - would
   destroy the one floor this repo keeps. The A/B in row 61 is the *pair*
   discipline (p25+p26 commit together), not dual-slot switching.
3. **The only quiet moment for both partitions is before root mounts.** LK
   loads the kernel from p25 into RAM and never looks back; from the moment
   Linux is up, p25 is dead storage (safe to write from the live system) and
   p26 is live (never safe until reboot).

## Decision

### The apply is two-phase, with a dedicated update kernel as phase 2

- **Phase 1 - the running system** (`/usr/sbin/v5update apply`): verify the
  bundle (ed25519 signature, per-artifact sha256+size, anti-rollback floor),
  back the current pair up to `/data/v5/rollback/`, write the *update kernel*
  (a p25 image whose kernel carries a built-in initramfs) to p25 - safe,
  nothing reads p25 after boot - write a pending job to
  `/data/v5/update/pending`, sync, soft reboot.
- **Phase 2 - the update kernel** (`/init` in its initramfs; nothing is
  mounted): re-mount `/data`, re-verify the staged images against the pending
  job, `dd` the new rootfs to p26 **first** (an interrupted p26 write simply
  boots phase 2 again - it is idempotent), then the new boot image to p25,
  verify both by hash over exactly their extents, clear LK's TRY_A the same
  ten-byte way [S98v5boot](../../rootfs/etc/rc.d/S98v5boot) does, mark the
  job done, reboot.
- **Phase 3 - the new system**: it boots with a pending-done job;
  `v5update status` shows it, the operator judges the health plane, then
  `v5update commit` raises the anti-rollback floor to the new version.
  Automatic rollback stays what it already is: LK's TRY_A exhausts on a slot
  that cannot finish a boot and falls back to the vendor baseline
  ([ADR-0014](0014-boot-success-handshake.md)) - the update chain does not
  build a second one.

Commit point: the p25 write in phase 2. Before it, every interruption
self-heals (phase 2 boots again from the update kernel still on p25 and
redoes the work); during/after it, the box either boots the new pair or LK
walks to the vendor slot and [recovery](../runbooks/recovery.md) applies.
Phase 2 orders p26 before p25 so the *longer* window (16 MiB) is the one that
retries, and the p25 window (a few seconds of `dd`) is the only one that can
end in a vendor-slot fallback.

### The trust chain is ed25519 via usign, and the vendor RSA signature stays what it already was

- Bundles are signed by an **ed25519** key with OpenWrt's
  [usign](https://openwrt.org/docs/guide-user/security/signatures) (source
  pinned in [sources.lock](../../sources.lock) at the fork's own
  `package/system/usign` commit; built by
  [usign_build.sh](../../tools/build/usign_build.sh), cross-static for the
  image and initramfs, host for the bundle tools). usign is the same tool
  OpenWrt's own upgrade path trusts, it is 7 self-contained C files with no
  dependencies, and it keeps this repo from growing its own crypto.
- The **public** key is tracked at
  [rootfs/etc/v5/keys/update.pub](../../rootfs/etc/v5/keys/update.pub) and
  baked into both the image and the update kernel's initramfs. The private
  key lives in `_local/keys/v5-update/` only (AGENTS invariant 4;
  [leak_check](../../tools/check/leak_check.py) gates it with everything else
  in `_local`).
- The **MediaTek RSA signature on p25 images** is unchanged and independent
  ([boot-image-signing.md](../reference/boot-image-signing.md)): LK enforces
  it, so every image that enters a bundle - the target boot image *and* the
  update kernel - must already carry it. The bundle tools assert the known
  cert1 bytes are present rather than re-verifying RSA: the box's LK is the
  verifier of that signature, as it is for every boot.

### Anti-rollback is a floor the box raises, not a chain of hashes

`/data/v5/update/state` holds `floor=<version>`. `apply` refuses any bundle
whose version is below the floor; `commit` sets floor to the applied version.
The floor starts from the running version the first time v5update runs, so an
upgrade from a box that never updated (alpha.31) is a normal apply, not a
special case. **`v5update rollback` is the deliberate, recorded exception**:
it restores the backup pair taken before the apply and lowers the floor to
the restored version - anti-rollback exists to stop *drift into old,
vulnerable images*, not to make the operator's own restore lever impossible
to pull. The restore is itself a signed-chain-free operation by construction:
it rewrites exactly the two files the box itself saved, verified by the same
hashes recorded in the pending job before anything was written.

Version order (enforced identically in
[update_bundle.py](../../tools/build/update_bundle.py) and both device
scripts, tested both sides):
`alpha.N < alpha.N.dev.M' for M' > M < alpha.N.dev.M < alpha.N+1` - a dev
image is a pre-release of its own release number, per the AGENTS naming
rule, so `5.0.0-alpha.32.dev.2 < 5.0.0-alpha.32 < 5.0.0-alpha.33`.

### The bundle format is flat on purpose

`v5.update.v1`: a tar of `manifest` (flat `key=value` lines), `manifest.sig`
(usign detached), `boot.img` (32 MiB padded, MTK-signed), `rootfs.squashfs`,
`boot-update.img` (the update kernel, MTK-signed). Flat lines because the
box parses the manifest with busybox `sh` - no JSON tool exists there - and
because a format both `sh` and python parse the same way is one less seam
between the signer and the verifier. Sizes travel with hashes; every reader
re-verifies both.

### Backup and restore

Before phase 1 writes anything it saves the current pair to
`/data/v5/rollback/p25.bin` (32 MiB) and `p26.bin` (the squashfs extent,
read from the superblock's `bytes_used`), with hashes into the pending job.
Both live in the storage budget's `rollback` and `update` classes
([storage-budget.md](../reference/storage-budget.md); the `update` cap was
raised to 160 MiB for the bundle + extraction peak). `rollback` re-enters
phase 2 with the backup pair as targets - the same code path, no special
restore mode that only runs on Tuesdays.

### Recovery verifies before it writes (parity row 62)

[recovery.md](../runbooks/recovery.md) now requires every p25/p26 write in a
recovery session to start from an artifact whose sha256 matches a
[VERSIONS.tsv](../../VERSIONS.tsv)/`_local/flash-state.tsv`
row *or* a bundle that passes `update_bundle.py --verify`. The drill keeps
its own decision path; this closes the "recovery flashes whatever file was
lying around" hole.

## What an apply costs, and what it may skip (2026-11-20)

The chain's first two deploys took 8m20 end to end, and almost none of it was
the eMMC. Where the time went, measured on the box (`deploy.log` and `state.json`
of (local workstation capture), and a benchmark run on the same
evening):

| step | time | what it is |
|---|---:|---|
| bundle | 108 s | host: `update_bundle.py` in WSL, signing included |
| push | 108 s | 85.7 MB over SSH to `/data` (0.8 MB/s - transport, not the chain) |
| verify | 43 s | the box extracting and hashing 85.7 MB |
| apply (phase 1) | 159 s | extract, verify, back up 50 MB, write 32 MiB, reboot |
| wait (phase 2 + boots) | 95 s | re-verify, write 50 MB, two partition read-backs, reboot |
| audit | 87 s | the health plane's down bar |

The I/O is not what costs. On the box, with the device lock held: 32 MiB read
off `/data` or off p25 takes 0.17-0.21 s (~170 MB/s), a 32 MiB write plus
`sync` takes 0.18 s + 2.15 s, and busybox `tar -c`/`-x` of 50 MB takes 0.24-0.30 s.
**busybox `sha256sum` takes 16.35 s for the same 32 MiB - 2.0 MB/s**, and it is
the same from a file, through a pipe and off a partition. One apply hashed
~300 MB in phase 1 (the bundle twice: `cmd_apply` verified it and so did
`stage_update_kernel_and_reboot`; the backup pair twice for its proof; the
update kernel's read-back) and ~100 MB in phase 2. That is ~200 s of a 500 s
device-side apply spent in the hasher, and the hasher is the one thing on this
box that has hardware it does not use: the CPU has the ARMv8 crypto
extensions (A55, `sha2` in `/proc/cpuinfo`), the kernel already builds the CE
assembly (`CONFIG_CRYPTO_LIB_SHA256_ARCH=y`, driver `sha256-lib`), and the
userspace crypto API that would reach it was off.

Three changes, none of which removes a check:

1. **`v5sha256`** ([src/v5sha/v5sha.c](../../src/v5sha/v5sha.c)) asks the
   kernel for the digest over AF_ALG, and `hash_extent` in both scripts
   prefers it. busybox's `sha256sum` stays as the fallback: a rootfs that
   predates the tool, and a kernel built without
   `CONFIG_CRYPTO_USER_API_HASH` (the tool exits 3 there), both keep the old
   path. That option is now in
   [10-base.conf](../../configs/kernel/fragments/10-base.conf) - a missing
   accelerator makes an update slower, never failed.
   The protocol has one trap worth recording: algif_hash starts a **new**
   request for every `sendmsg` that arrives without `MSG_MORE`
   (`crypto/algif_hash.c`), so the first version of the tool hashed only the
   last chunk and returned a plausible wrong digest. The host test caught it
   before the box (extents 0, 1, 63/65, 4095/4097, 65535/65537 and whole files
   against `sha256sum`, plus two published digests); the tool now sends every
   chunk with `MSG_MORE` and one zero-length message to finalise.
2. **A write whose target already holds the bytes is skipped.** Phase 1 hashes
   p25 before writing the update kernel; phase 2's `write_verify` hashes p26
   and p25 before writing either. The decision is the hash of the target, so a
   skipped write is proved rather than assumed - and a replayed phase, which
   the script header always claimed was a no-op, now costs a read instead of
   50 MB of writes.
3. **`apply` short-circuits when the box already runs the pair.** If p25 and
   p26 hash to the bundle's own artifacts, the job is staged as `done` and
   nothing is written or rebooted. That is the retry path - a deploy whose
   audit failed, or one interrupted after phase 2 - and it is what makes
   re-running the same bundle honest instead of expensive. `commit` still
   raises the floor exactly as after a real apply.

What stays: the backup read-back proof before any forward write, phase 2's
re-verification of the staged artifacts, both read-backs after the writes, and
the floor check before anything else. `stage_update_kernel_and_reboot` no
longer re-verifies the bundle a second time - both callers verify before they
call it, and the second pass was 42 s of the same 2.0 MB/s hasher.

Measured after the round, on the box: 32 MiB hashed in **0.29 s** against
16.39 s (`/usr/sbin/v5sha256` against `sha256sum`), `v5update verify` of the
85.78 MB bundle in **2.06 s** against 43.00 s, phase 1 **18 s** against 159 s,
and a re-apply of a pair the box already holds in **8.73 s** with nothing
written and no reboot. The whole deploy went from **7m41 s to 4m33 s**; what
is left of it is the 108 s push, the 87 s audit and the 55 s boot.
(local workstation capture) holds the raw runs.
## What is deliberately not in this decision

- **No network fetch.** Bundles are staged to the box over the existing
  channels (devput/ssh); FOTA-style download scheduling is a separate row if
  it is ever wanted.
- **No dual-slot switching**, per constraint 2 above.
- **No unattended auto-commit.** Phase 3's commit is the operator's call
  after the health plane converges; an unattended soak timer can be added
  later without touching phases 1-2.
- **No second rollback mechanism.** LK's TRY_A fallback to the vendor slot
  is the crash safety net; the backup pair is the *clean* rollback; both are
  already documented paths.

## Consequences

**The medium coupling, recorded 2026-11-21 (audit A16).** The rollback pair
(`p25.bin` 32 MiB + `p26.bin`), the pending job and the anti-rollback floor all
live under `/data`, the same eMMC the update writes. A `/data` failure
therefore removes the clean rollback and the update state together. The
recovery path that remains is the one this ADR already owns - LK's TRY_A
fallback to the vendor slot, the serial/LK raw shell, and the workstation
`drill` - plus the image bundle and signing key kept off-device
([key-custody](../reference/key-custody.md)). Moving the pair to a second
medium is not available on this board, so the coupling is an accepted risk
with that named path, not an oversight.

- Every image that wants to receive updates must carry `/usr/sbin/v5update`,
  `/usr/bin/usign`, the public key, and a boot-update image in its bundles;
  alpha.31 and older take updates only through the drill (the workstation
  path), which remains valid forever.
- p25 is written by two different writers now (drill from LK, v5update from
  Linux); both verify by full read-back hash, both record in
  `_local/flash-state.tsv` (ADR-0015), and both leave the
  ten bootctrl bytes to the paths that already own them.
- The update kernel is a real kernel build (same source pin and config as
  the running kernel plus `CONFIG_INITRAMFS_SOURCE`); it must be rebuilt
  when the kernel source moves, and the bundle tools refuse an update image
  that is not the one recorded in the bundle manifest.
- Worst case (power lost inside the p25 write of phase 2) is a slot A that
  no longer boots; LK falls back to the vendor slot after three tries and
  the existing serial recovery runbooks apply. That window is a few seconds
  per update and is recorded here as accepted, not eliminated.
