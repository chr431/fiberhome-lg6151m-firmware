# ADR-0061: the V6 update chain - one signed bundle, one trial, and a slot gate with a name

Status: **accepted 2026-12-12**

> Amended by [ADR-0068](0068-v6-lead-rulings-on-stock-return-portal-and-scope.md):
> V6 implements direct bidirectional V6 <-> stock switching (`stocktrip`),
> overruling decision 11's V5-intermediate hop.

## Context

V5's chain is [ADR-0025](0025-update-chain.md) as [ADR-0050](0050-dual-v5-ab-slots.md)
amended it: a usign-signed bundle, a write to the inactive slot through
`v5slot`, one soft reboot, a bounded trial, and `v5update commit`. The
anti-rollback floor lives in `/data/v5/update/state`; the bootloader's TRY byte
is the crash net, and `S98v5boot` clears it only after a completed boot
([ADR-0014](0014-boot-success-handshake.md)). V6 keeps the shape and changes
the pieces: the userspace is OpenWrt, the slot tool is `lg6151m-slot`, the
bundle is a sysupgrade tar, and the data root is `/data/v6`.

The current V6 prototype is in `openwrt/feed/lg6151m-slot/files/` and
`openwrt/target/base-files/lib/upgrade/`. Read as files, not as a running
system:

- `lg6151m-upgrade` verifies a tar of `CONTROL`, `CONTROL.sig`, `boot.img` and
  `rootfs.squashfs`; `CONTROL` is flat `key=value` with `format`,
  `board`, `version`, `boot_size`, `rootfs_size`, `boot_sha256` and
  `rootfs_sha256`. The signature is usign/ed25519, verified against
  `/etc/lg6151m/keys/update.pub`. The build that packs it reads that public
  key from `rootfs/etc/v5/keys/update.pub` and takes the version from
  `openwrt/VERSION`.
- The floor is read from `/data/v6/update/state`; when the file has no
  `floor=` line, the tool seeds it from the running image's
  `/etc/lg6151m-release`. `commit` raises the floor to the committed version.
- Two trial mechanisms coexist. The bootloader increments the active slot's
  TRY byte on every boot and falls back to the peer at four; the userspace
  trial is a `slot=`, `peer=`, `deadline_s=` file under `/data/v6/update/`,
  watched by `lg6151m_trial`. `lg6151m_boot_done` clears the TRY byte at late
  init on every boot, including a boot that is still in a trial.
- After the slot tool writes the rootfs, `lg6151m-upgrade` writes 1 MiB of
  zeros to the inactive rootfs partition at the first 64 KiB boundary after
  the rootfs extent, with its own `dd`, outside the slot tool.
- The trial's expiry calls `lg6151m-slot switch "$peer" --allow-vendor-forensics
  --yes`. The flag that exists to bypass the V5 rootfs gate for a vendor image
  is therefore on the automatic rollback path.
- The gate the slot tool applies to a V6 rootfs is three conditions -
  `/etc/openwrt_release`, an executable `/sbin/procd`, an executable
  `/etc/init.d/lg6151m_boot_done` - plus the absence of the vendor
  `S99zmtk_boot_done` marker. It has no name and no document. The same tool
  still carries V5's four-condition gate (`/etc/init.d/rcS`, `toor` in
  `/etc/passwd` and `/etc/shadow`, `/etc/rc.d/S98v5boot`, no vendor marker).
- `99-lg6151m-restore` extracts `/data/v6/update/sysupgrade.tgz` straight into
  `/` with `tar -xzf -C /`: no member filter, no size limit, no hash, no
  record of which slot or version the backup belongs to.

Three rulings bound this decision. **Ruled by the Lead on 2026-12-12:** V5 to
V6 is installed only over the serial console (`drill`), with no bridge
release; the Lead's reason is that installing V5 already requires opening the
case and soldering a serial connector, so every V5 user has a working serial
path. The two directions are asymmetric: V5 to V6 needs the serial console
every time; V6 back to V5 does not, because the V6 slot tool accepts a V5
rootfs. The V5 freeze therefore has no planned exception. **Ruled by the Lead
on 2026-12-12:** V6 and later releases are signed with a new release identity,
`lg6151m-release-2026`, and the device update key pair is kept. **Ruled by the
Lead on 2026-12-12:** V6 versions restart at `6.0.0-alpha.1`; `main` carries
`6.0.0-alpha.1.dev.N`.

## Decision

1. **One bundle format, one verifier, one key.** The V6 device bundle is a tar
   whose `CONTROL` is flat `key=value` with `format=lg6151m-sysupgrade-v1`,
   `board=fiberhome,lg6151m`, `version`, `boot_size`, `rootfs_size`,
   `boot_sha256` and `rootfs_sha256`; `CONTROL.sig` is a detached usign
   signature; `boot.img` and `rootfs.squashfs` are the payload. The device
   refuses any other format string, a board other than `fiberhome,lg6151m`, a
   boot image that is not exactly 32 MiB, a rootfs over 128 MiB, a version
   below the floor, and any artifact whose sha256 does not match its manifest
   line. The signature is checked before the payload is read. The boot image's
   MediaTek RSA signature is a separate chain that LK enforces; the bundle
   tools assert its marker, they do not re-verify it (ADR-0025's rule,
   unchanged).

2. **The device update key pair is kept; the release identity is new.** The
   public half of the existing device update key pair is baked into every V6
   image at `/etc/lg6151m/keys/update.pub`; its bytes are the kept pair's
   public half, and the private half stays under the custody ADR-0037
   defines. V6 and later release tags and release manifests are signed with
   `lg6151m-release-2026`, a new release identity under ADR-0058's scheme;
   V5 releases keep `release_ed25519`. The two signatures are independent:
   the usign signature gates a device update, the release signature gates a
   download. The V6 build does not read the public key from a V5 source path;
   the V6 feed carries its own copy (ADR-0062 decision 3).

3. **Every write to a slot partition from a running V6 system goes through the
   slot tool.** The serial-console drill is the out-of-band exception
   (decision 11). The V6 slot tool owns the rootfs write, the boot write, the
   read-back of both, the overlay-tail clear, the bootctrl write and its
   read-back. The overlay-tail clear is 1 MiB of zeros at the first 64 KiB
   boundary after the rootfs extent, performed by the slot tool as part of
   `write-inactive`, logged, and covered by the same gate as the write.
   `lg6151m-upgrade` extracts the payload and calls the slot tool; it holds no
   `dd` to a `/dev/mmcblk0p*` node. A write that fails its read-back is never
   switched to: the active slot is untouched, and the target slot is not
   selected.

4. **One trial, two layers, one watcher.** The userspace trial is the commit
   window: `apply` writes the inactive slot, arms a trial file, switches
   bootctrl and reboots; the trial file records the target slot, the peer, the
   version and an **absolute monotonic deadline** (`deadline_uptime_s`, read
   against `/proc/uptime`), not a duration, so a reboot cannot extend it.
   `lg6151m_trial` is its only watcher; the slot tool arms it.
   `lg6151m_boot_done` defers the TRY clear
   while the trial targets the active slot; `commit` clears TRY, removes the
   trial and the pending job, and raises the floor. The bootloader's TRY byte
   is not a second trial: it is the crash net for a slot that cannot reach
   `lg6151m_boot_done`, and it keeps working for that failure.

5. **The trial returns through the gate, not around it.** When the deadline
   passes uncommitted, `lg6151m_trial` switches back to the peer only after the
   peer passes the rootfs gate that any other switch must pass. The
   `--allow-vendor-forensics` flag is not used on the trial path; a trial
   return goes through the gate. If the V6 tool keeps the flag for a vendor
   image, it never appears on an automatic path. If the peer fails the gate,
   the trial stays active and logs the refusal; the box does not switch to a
   slot the gate would refuse. An automatic return leaves the floor unchanged,
   because the floor was never raised.

6. **The floor's version comes from the running image, and only `commit`
   raises it.** The floor is stored in `/data/v6/update/state` as
   `floor=<version>`. The first time the chain runs on a box it seeds the
   floor from the running image's `/etc/lg6151m-release`; it never seeds it
   from the bundle, the network or a host tool. `commit` sets the floor to the
   committed version after checking that the job's target slot is the active
   slot and the job's version equals the running version. An explicit
   `rollback` after a commit lowers the floor to the version it returns to and
   records that it did; this is the one deliberate exception, as ADR-0025
   decided for V5. A serial-console install resets the floor to the installed
   version, because that path writes the slot out of band and the chain must
   not refuse the version the box now runs. Proposed, and open in its marker:
   the first boot recognises that case by the absence of a pending job and a
   running version below the floor; it resets the floor to the running version
   and records the install as out-of-band. What is not open is the outcome: a
   stale floor must not refuse the version the box runs, or the next update
   cannot be judged.

7. **The version grammar is ADR-0052's, and V6 starts at `6.0.0-alpha.1`.**
   A version is `x.y.z`, `x.y.z-alpha.N`, `x.y.z-beta.N` or `x.y.z-rc.N`, each
   with an optional `.dev.M`; the order is the same fixed-width key. The
   image's version comes from the repository's root `VERSION` file, not from
   `openwrt/VERSION`; the image's `/etc/lg6151m-release` is generated from it,
   and the bundle's `version` must equal it. **Ruled by the Lead on
   2026-12-12:** V6 restarts at `6.0.0-alpha.1`; on `main` the version is
   `6.0.0-alpha.1.dev.N`.

8. **`/data/v6` is the whole V6 persistence boundary, and the overlay is
   per slot.** `/data/v6/update/` holds the pending job, the trial, the state
   (floor, committed version) and the configuration backup; it is shared by
   both slots because the trial and the job must be visible to the peer.
   `/data/v6/overlay/<slot>/` holds the OverlayFS upper and work directories,
   one pair per slot, so a slot that returns never mounts the failed slot's
   configuration. `/data/v6/logs/` is shared and append-only. V6 never writes
   `/data/v5`; the only V5 path it reads is the registered interoperation
   surface (ADR-0062 decision 4). A V6 slot's first boot starts from the
   image's defaults plus the configuration backup the job recorded, never from
   the peer slot's overlay.

9. **The restore boundary is a validated, one-shot, target-slot restore.** The
   configuration backup is `sysupgrade.tgz`, written by the running slot before
   the switch. The pending job records its sha256, its uncompressed size and
   its member count. On the first boot of the target slot,
   `99-lg6151m-restore` runs only when the job's `target_slot` equals the
   active slot and the job's version equals the running version; it then
   checks the hash and size, extracts into a staging directory, and accepts
   only regular files and directories under `/etc/` and `/root/.ssh/`, with no
   absolute path, no `..`, no symlink, no hardlink and no device node; it
   normalizes owner and mode, copies the accepted tree into `/`, and renames
   the backup to `sysupgrade.tgz.applied`. A backup that fails any check is
   left in place, logged and not applied. The caps are proposed: 16 MiB
   uncompressed and 4096 members.

10. **The V6 rootfs gate has a name, and it is one function with two
    generations.** The gate is the **V6 rootfs gate**. Its conditions are:
    `/etc/openwrt_release` exists; `/sbin/procd` is executable;
    `/etc/init.d/lg6151m_boot_done` is executable; `/etc/rc.d/S99zmtk_boot_done`
    is absent. The first three say the image is OpenWrt, has its init, and
    carries the handshake that clears the bootloader's TRY; the fourth says the
    vendor mirror script cannot run. The tool probes the candidate: a rootfs
    that meets the V6 conditions passes the V6 gate; a rootfs that meets V5's
    four conditions passes the V5 gate; a rootfs that meets neither is
    refused. The V5 gate is the interoperation surface that lets V6 return to
    V5 (decision 11). Both gates mount the candidate read-only, check the
    conditions and unmount; the host and device forms of each gate carry the
    same conditions and are pinned by one test. The gate proves the slot can be
    retried and can clear its retry; it does not prove the image boots. The
    trial and the bootloader's TRY cover that.

11. **The install paths are explicit, and the two directions are not
    symmetric.** **Ruled by the Lead on 2026-12-12:** V5 to V6 is the serial
    console (`drill`) only, with no bridge release; the V5 freeze has no
    planned exception.

    | From | To | Path | Serial console |
    |---|---|---|---|
    | V5 | V6 | `drill` writes the V6 pair to the inactive slot from LK; the host form of the V6 rootfs gate checks the image before the write, and both partitions are read back | every time |
    | V6 | V6 | `lg6151m-upgrade apply` (decision 1) | no |
    | V6 | V5 | the slot tool writes a V5 rootfs to the inactive slot through the V5 gate and switches; V5's own update chain then works from `/data/v5`, which V6 never wrote | no |
    | stock | V5 | V5's `v5trip` ([ADR-0051](0051-stock-v5-round-trip.md)); unchanged | hop 1 |
    | V6 | stock | not carried in the first V6 release; a V6 box returns to V5 first and uses V5's tool | via V5 |

    The V5 tool cannot install V6: its four-condition gate names `toor` and
    `S98v5boot`, which an OpenWrt rootfs does not carry. That is why the V5 to
    V6 direction has no in-band path and why the serial console is not an
    extra requirement. The V6 to V5 direction is an operator action through
    the slot tool, not an automatic return; a failed V6 trial returns to the
    peer V6 slot, never across generations. The V6 stock return is proposed
    and open: if a direct V6 stock return is wanted, it is a separate decision
    with its own tool and drill. There is no V4 cutover: V4 is retired, and the
    only cross-generation install is V5 to V6 over the serial console. V6
    builds no recovery initramfs: the peer slot is the recovery, and the serial
    drill is the path when neither slot boots.

12. **The state machine is small, and every refusal is named.** The states are
    `idle`, `staged`, `trial`, `committed` and `returned`. `status` prints the
    running version, the floor, the active slot, the trial and the pending
    job. The chain refuses: a bad or missing signature; a wrong format or
    board; a version below the floor; a boot size other than 32 MiB; a rootfs
    over 128 MiB; a target partition that is mounted; an apply while a trial or
    a pending job exists; a commit off the job's slot; a commit whose version
    is not the running version; a rollback to a peer that fails the gate; and a
    restore member outside the boundary of decision 9. There is no network
    fetch, no unattended commit and no second rollback mechanism.

13. **What enforces this.**
    - The V6 slot-tool change lands `test_v6_upgrade` with one case per refusal
      in decision 12, a test that `lg6151m-upgrade` contains no write to a
      `/dev/mmcblk0p*` node, a test that the trial deadline is absolute
      uptime, a test that `lg6151m_boot_done` defers during a trial, a test
      that each V6-gate condition is necessary and that a V5 rootfs passes the
      V5 gate, and a test that an automatic return leaves the floor unchanged
      while an explicit rollback lowers it.
    - The V6 base-files change lands the restore tests: `../`, an absolute
      member, a symlink, a device node, an oversized member and a wrong hash
      each have a refusal case.
    - The release-engineering change adds the V6 branch of the release gate: a
      V6 manifest signed by `release_ed25519` is refused, and a manifest whose
      version does not match the image's `/etc/lg6151m-release` is refused.
    - The naming gate of ADR-0062 covers the names this ADR introduces; the
      slot tool and the upgrade tool carry no `v5` identifier outside the
      registered interoperation surface (`S98v5boot`, ADR-0062 decision 4).
    - The serial-only install rule and the V6 stock-return scope have no
      mechanical gate. The serial rule is a property of the artifacts - there
      is no bridge image - and of the V6 drill runbook; the stock-return rule
      is a scope statement. Both are marked here as unenforced by a check.

## Consequences

- **A V6 update is one signed bundle, one write path and one commit window.**
  The slot tool is the only writer of a slot partition, so a refusal, a
  read-back and a gate have one home. The upgrade tool becomes a verifier and
  an orchestrator, which is what a tool that runs on a box with no recovery
  console should be.
- **The trial is honest about what it covers.** The userspace deadline covers
  a slot that boots but is not accepted; the bootloader's TRY covers a slot
  that never reaches the handshake. Deferring the TRY clear during a trial
  keeps the second layer armed until the operator commits, which is the
  behaviour V5 has and the prototype lost.
- **The floor has one source and one exception.** Seeding from the running
  image means a box that never updated has a floor without a special case;
  raising it only on commit means an automatic return cannot strand the box
  below its own version; lowering it only on an explicit rollback keeps the
  operator's restore lever usable.
- **A returned slot does not inherit the failed slot's configuration.** The
  per-slot overlay is a change from the prototype's single overlay. It costs
  the size of one overlay per slot and it buys the property the trial model
  needs: the old slot's configuration is exactly what it was before the
  update.
- **The restore is narrower than `tar -xzf -C /`.** A backup that carries a
  path outside `/etc` and `/root/.ssh`, a link, a device node or an oversized
  member is refused. The cost is that an operator cannot use the backup
  channel to restore an arbitrary file; that is the point.
- **The V6 gate is a named contract, not a branch's private condition.** A
  rootfs that is OpenWrt but cannot clear TRY, or that carries the vendor
  mirror script, is refused before a bootctrl write. The V5 gate stays for the
  return direction, which is why the two directions are asymmetric.
- **What is given up.** There is no in-band V5 to V6 install: a V5 user must
  open the case and use the serial console, which the Lead accepted because
  installing V5 already required it. There is no direct V6 stock return in the
  first release. There is no unattended commit.

## Alternatives

- **A bridge release: a V5 image that carries a V6 installer.** Rejected by
  the Lead's ruling. It would be a V5 release after the freeze, and it would
  put a V6 installer in a V5 rootfs whose gate, tools and tests are frozen;
  the serial path already exists for every V5 user.
- **Keep the prototype's single overlay and restore the peer's configuration
  after a return.** Rejected: it makes the old slot's configuration a function
  of the failed slot's last write, and the trial model cannot then say what a
  return restores.
- **Keep the two trial mechanisms as two independent timers.** Rejected: the
  bootloader's TRY is a crash net, not a commit window; clearing it during a
  trial removes the only retry a slot that boots-but-fails would have.
- **Let the trial rollback bypass the gate, as the prototype does with
  `--allow-vendor-forensics`.** Rejected: the flag exists for a vendor image;
  using it on a V6 peer means an automatic switch to a slot no gate has
  checked.
- **Seed the floor from the bundle or from the host.** Rejected: the bundle is
  what is being judged, and the host is not the box. The running image is the
  only version the box can prove it has.
