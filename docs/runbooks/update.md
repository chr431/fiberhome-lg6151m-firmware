# Update runbook: applying a signed bundle on the box itself

> The box updates itself from a signed bundle; this page owns the operator
> flow, and since 2026-11-20 it is **the normal way an image reaches the box**
> (rung 3 of [dev-loop.md](dev-loop.md)). Since **2026-12-02 ([ADR-0050](../adr/0050-dual-v5-ab-slots.md))**,
> the normal update format is **symmetric A/B (`v5.update.v2`)**: direct write to
> the inactive slot (`p38`/`p39` from A, `p25`/`p26` from B), **one** soft reboot,
> and automatic `v5trial` rollback after 600 s if uncommitted. Legacy `v5.update.v1`
> (`boot-update.img` + two reboots, [ADR-0025](../adr/0025-update-chain.md))
> remains opt-in via `--legacy-v1` only for pre-`alpha.42` single-slot images.
> Serial disaster recovery stays [drill.md](drill.md).

## What exists where

| piece | owner |
|---|---|
| `v5update` (on-box apply/verify/commit/rollback) | [rootfs/usr/sbin/v5update](../../rootfs/usr/sbin/v5update) |
| `v5slot` (on-box slot status & inactive-slot writer) | [rootfs/usr/sbin/v5slot](../../rootfs/usr/sbin/v5slot) |
| `v5trial` (monotonic 600 s commit-or-rollback guard) | [rootfs/usr/sbin/v5trial](../../rootfs/usr/sbin/v5trial) |
| legacy phase-2 initramfs (only `--legacy-v1`) | [configs/update/update-init.sh](../../configs/update/update-init.sh) |
| bundle create/verify (host) | [update_bundle.py](../../tools/build/update_bundle.py) |
| the names a version may have, and their order | [ADR-0052](../adr/0052-version-ladder-grammar.md): `alpha.N`, `beta.N`, `rc.N`, `x.y.z`, each with an optional `.dev.M` - one grammar in the three mirrors |
| usign (sign/verify, ed25519) | [usign_build.sh](../../tools/build/usign_build.sh), pinned in [sources.lock](../../sources.lock) |
| the public key | [rootfs/etc/v5/keys/update.pub](../../rootfs/etc/v5/keys/update.pub) (the private half lives in `_local/keys/v5-update/`, never in git) |
| the storage classes the chain writes | [classes.tsv](../../configs/storage/classes.tsv): `update` and `rollback` (legacy v1) |

## Building a bundle (workstation, WSL)

```sh
# once per source pin change (both targets + selftest):
OUT=_local/build/usign bash tools/build/usign_build.sh

# Symmetric A/B bundle (v5.update.v2, current default - ~55 MB, no boot-update.img):
python3 tools/build/update_bundle.py create \
  --format v2 \
  --version <version> \
  --boot out/release/boot-g26.img \
  --rootfs out/release/rootfs-<version>.squashfs \
  --key _local/keys/v5-update/update.key \
  --mtk-cert <vendor cert1.der> \
  --out out/update-<version>.v5u
```

For legacy pre-`alpha.42` single-slot devices (`--format v1` default on `update_bundle.py` if `--format v2` is omitted), `--boot-update out/release/update-image/boot-update.img` is still required. Creation verifies its own signature against the tracked public key before writing the tar, and refuses to ship a boot image that does not carry the known MTK cert1 bytes (`--no-mtk-cert` says "I know" out loud). A bundle is a deployable artifact: it gets a [VERSIONS.tsv](../../VERSIONS.tsv) row.

**Phase 2 is the kernel slot A runs, plus an initramfs.** That was the decision
in [ADR-0041](../adr/0041-g18-one-field-profile.md) and it was false in practice
until 2026-11-25: `_local/build/update-image/` held a hand-built kernel from
2026-11-20 with a **g16** DTB, and every bundle through `alpha.38.dev.5` carried
it next to a g18 p25. A phase-2 boot with that DTB does not reserve the g18
ramoops region, so it overwrote a crash record the previous boot had written
([ADR-0042](../adr/0042-completed-boot-arms-reset.md)). Two gates now hold the
line: the stage builds phase 2 from the same `Image`/`DTB`/config, and
`update_bundle.py create` refuses a pair whose two images carry different DTBs.
`out/release/update-image/update-image.json` is the record of what phase 2 actually is
(generation, kernel release, config/DTB/Image hashes, size against the budget).

## Applying on the box

**The normal path is one command on the workstation**, and it is the rung the
dev loop uses for any image-level change:

```sh
python tools/devkit/deploy.py --rootfs out/release/rootfs-5.0.0-alpha.42.dev.5.squashfs
# Or out-of-band over USB NCM/ECM (usb0):
python tools/devkit/deploy.py --host 169.254.9.1 --rootfs out/release/rootfs-5.0.0-alpha.42.dev.5.squashfs
# Legacy v1 two-phase bundle (pre-alpha.42 images only):
python tools/devkit/deploy.py --legacy-v1 --rootfs out/release/rootfs-<ver>.squashfs
```

`deploy.py` defaults to symmetric A/B (`v5.update.v2`): it builds and signs the
bundle, pushes it via `push.py`, runs `v5update verify` and `apply` (which
writes the unmounted inactive slot, verifies full read-back SHA-256 + MTK
`cert1` + four-fold rootfs gate, sets `/data/v5/update/trial`, and performs
**one** soft reboot), waits for the new active slot to answer, judges the boot
with slot-aware [boot_audit.py](../../tools/devkit/boot_audit.py) (`down` bar
default), and runs `v5update commit` on pass (raising the anti-rollback floor
and clearing `trial`). Measured 2026-12-02 on `alpha.42.dev.5` (`B -> A`): **~75 s**
for `apply` + single soft reboot + `commit` (compared to 2m43 s on the legacy
two-reboot `v5.update.v1` chain).

The manual steps on the box (`v5.update.v2`) are:

```sh
python tools/devkit/push.py --local out/update-<version>.v5u \
    --remote /data/v5/update/update-<version>.v5u --yes [--host 169.254.9.1]

v5update verify /data/v5/update/update-<version>.v5u   # read-only check
v5update apply  /data/v5/update/update-<version>.v5u   # writes inactive slot, 1 soft reboot
```

On the newly booted trial slot (within the 600 s `v5trial` window):

```sh
v5update status     # pending=mode=ab-apply version=<version> target_slot=<a|b> peer_slot=<b|a> phase=done
v5ctl health        # judge overall + rows
v5update commit     # clears TRY, removes the trial marker, raises the anti-rollback floor
```

`v5update commit` is refused unless the box is on the job's own slot, running
the job's own version. After an automatic return - `v5trial`'s 600 s, the
watchdog, the panic budget, the WPS key, Preloader's fourth `TRY` - the box is
back on the old slot, and a commit there would raise the floor for a version
that is not running.

If `v5update commit` is omitted, `v5trial` automatically restores `bootctrl` to
the peer slot and soft-reboots after 600 s. An automatic fallback from Preloader
(`TRY >= 4`) likewise boots the peer V5 slot without touching the failed slot or
requiring a serial cable. **The job does not outlive its trial:** on the next
boot `S98v5boot` buries a pending job whose slot is not the one running, trial
file and all, so the next `deploy.py` is not refused on it. Before that boot -
or after a return that happened without one - `v5update status` says the trial
returned by itself, and `v5update rollback` clears the files without a reboot.
Note that `v5update apply` refuses while a trial job is still uncommitted
(`pending != none`).

## Rolling back

`v5update rollback` in symmetric A/B mode verifies the peer slot's boot (`cert1`)
and rootfs (four-fold gate), switches `bootctrl` back to the peer slot, and
soft-reboots once — no `dd` and no `/data/v5/rollback/` copy needed (legacy
`v5.update.v1` bundles still fall back to restoring `/data/v5/rollback/` through
phase 2). If the box already runs the peer slot - the trial returned by
itself and only the files are left - `rollback` clears them and reboots
nothing. After booting back:

```sh
v5update status     # pending=none once S98v5boot buried the job, or mode=ab-apply before that boot
v5update rollback   # clears a job the box left behind: no reboot when already on the peer
```

After a symmetric rollback there is no commit to make: the floor never
moved, and it already names the old slot's version. The legacy chain's
restore still ends with `v5update commit`, which follows the restored image.

## Recovery interplay (parity row 62)

Any `p25/p26` or `p38/p39` write in a recovery session starts from an artifact whose
sha256 matches a [VERSIONS.tsv](../../VERSIONS.tsv)/`_local/flash-state.tsv`
row, or from a bundle that passes
`python3 tools/build/update_bundle.py verify <bundle>`. See
[recovery.md](recovery.md) section 2. The drill keeps its own decision
path unchanged.

## Measured

The round's numbers (timings, bundle sizes, the self-update and rollback
runs on the box) are in (local workstation capture); this
page records the flow, not the session.

The 2026-11-20 hasher round is (local workstation capture):
`sha256sum` at 2.0 MB/s (32 MiB in 16.35 s, identical from a file, a pipe and
a partition), 32 MiB of eMMC read in 0.17-0.21 s, `tar` of 50 MB in
0.24-0.30 s, and the after-numbers above. One directory per deploy:
`_local/evidence/<stamp>-deploy/` (`deploy.log`, `state.json`, `report.md`).
