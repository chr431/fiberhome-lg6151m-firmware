# ADR-0015: image provenance - flash-state.tsv and tool-enforced expectations

Status: **accepted 2026-11-15**

> V6 applicability: holds for V6 unchanged - ADR-0060 decisions 2 and 4 carry `tools/devkit/` and the provenance rule over.

## Context

The 2026-11-12 slot-B control boot exposed three image-management failures
in one night (evidence:
(local workstation capture)):

1. **A blind return was one keystroke away.** The planned
   `lk_bootctrl --slot a` return would have written A and rebooted without
   verifying p25/p26, although the vendor slot has a *measured* history of
   reverting them
   ([ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md)).
   Only an operator challenge stopped it.
2. **Nobody could say what p26 held.** The running rootfs was a dev build
   archived on the device (`/data/v5/rootfs-alpha.16.dev.9.sq`), the host's release
   notes said "p26 = alpha.15", and the host's own rebuilds had drifted
   from the on-device archives. The return halted on a false mismatch, and
   resolving it needed a second LK session and a second operator power
   cycle.
3. **Doc hashes rot silently.** `vendor-slot-operations` and the overwrite
   investigation quoted a first-MiB md5 (`7ee9ae32…`) for a boot image
   whose on-disk file had since been rebuilt (`7248dd0c…`), and stale
   `/data` restore-source hashes.

The common root: the truth about *what is flashed where* had no owner.
`VERSIONS.tsv` tracks deployable releases only; dev intermediates,
on-device restore copies and partition state were tracked nowhere.

## Decision

1. **`flash-state.tsv` at the repository root is the single source of
   truth for what slot A holds.** One row per partition:
   `partition  md5  bytes  image  source`, where `md5` is over exactly
   `bytes` bytes from offset 0 (state byte windows, never block counts:
   49 x 262144 is 12845056, not 12849152). It is seeded from the
   2026-11-12 three-way verification (host image == /data copy == partition).
2. **Flashing updates the manifest in the same change.** Any write to
   p25/p26 (or a bootctrl change) lands its row in the same pull request;
   an untouched flash-state.tsv on a flashing PR is a review finding, the
   same rule the project-state snapshot applies to its dated bullets.
3. **The tools enforce it.** [lk_bootctrl.py](../../tools/devkit/lk_bootctrl.py)
   refuses a slot-A write unless p25 and p26 hash-match flash-state.tsv,
   verified on-device from the LK raw shell *before* the ten bootctrl
   bytes are touched, readback-verified before the reboot. There is no
   override flag: if the images fail, restore them first
   ([vendor-slot-operations](../runbooks/vendor-slot-operations.md)
   section 4). Other flashing paths (`lk_flash.py`, manual `dd`) gain the
   same check when they are next touched.
4. **Dev images are archived before flashing.** An image that goes to a
   device must exist in two places - the flashed partition and a named,
   hash-recorded copy (host `_local/build/…` or `/data/v5/…`) - and the
   flash-state row names both. "Built, flashed, rebuilt over" is no longer
   an acceptable lifecycle.
5. **Restore sources on `/data` are inventory, not folklore.** Their
   hashes live in flash-state.tsv rows (image column names the /data
   path); bench scripts that overwrite them must re-record.

## Consequences

- A slot-B excursion can no longer strand the return leg: the tool knows
  what "intact" means and refuses to boot A on unverifiable images.
- Reviewers get one file to diff for any flashing change.
- The md5-not-sha256 choice is deliberate: md5sum is what the vendor
  raw shell offers; the sha256 of each image stays in `VERSIONS.tsv`
  and `firmware.lock`, which flash-state rows reference by name.
- Cost: one more file to keep honest; the PR rule (2) is what keeps it
  honest, and `make check` can grow a consistency probe later (rows
  parse, files exist) without a device.
