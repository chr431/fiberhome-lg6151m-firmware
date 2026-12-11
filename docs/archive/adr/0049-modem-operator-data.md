# ADR-0049: the modem's operator data is read from the vendor rootfs, read-only
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0049-modem-operator-data.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-30**

> **Amended by [ADR-0050](../../adr/0050-dual-v5-ab-slots.md) section 2 (2026-12-02).**
> The tree is served from `/data/v5/firmware/vendor-md.sq` first, and the `p39`
> bind in decision 2 is the fallback when that archive is absent. ADR-0003's
> read-only `p39` rule is superseded by ADR-0050; the mount below stays read-only.

## Context

At SIM ready MD1 reads, through the file service, the drive `R:` - the vendor
rootfs's `vendor/etc/md` (768 files, 132 KB): the per-PLMN APN table
(`apncfg/<mcc>_<mnc>.conf`), the PLMN name tables (`plmn/TS25`) and the CA
stores (`cacerts/{tls,ikev2}`). The static substitution audit of 2026-11-30
([substitution-audit-2026-11-30](../../investigations/substitution-audit-2026-11-30.md),
finding 1) ranked it first among the differences between the vendor components
and V5's: the conf for this box's operator is one line, an IMS-typed APN, and
no V5 image ever served it. `v5mdfs` maps `R:` to `/vendor/etc/md` as the
vendor daemon does, but the V5 image had no `/vendor` tree, so every `R:` open
answered -9 and the modem ran without an operator IMS APN - consistent with
its IMS stack never registering and `AT+EMGS` answering `+CME ERROR: 331`
([modem-ims-netagent](../../investigations/modem-ims-netagent.md)).

The tree is vendor data and cannot be packed: `apncfg` carries APN names with
usernames and passwords ([AGENTS.md](../../../AGENTS.md) invariant 4), and
copying vendor data into an image was rejected for the configuration databases
already ([ADR-0048](../../adr/0048-modem-configuration-databases.md)). It lives in one
place, p39 - the vendor B-slot rootfs, a squashfs, and the rollback floor
([ADR-0003](../../adr/0003-p39-disaster-restore.md)). Until now nothing in V5's boot
path mounted p39: `v5modem-up.sh` said so in as many words, and its test
pinned it.

## Decision

1. The image carries the empty directory `/vendor/etc/md`
   ([rootfs_release.py](../../../tools/build/rootfs_release.py)): the mount point,
   and nothing of the vendor's.
2. `v5modem-up.sh` mounts `/dev/mmcblk0p39` read-only, squashfs, at `/mnt/p39`,
   binds `/mnt/p39/vendor/etc/md` onto `/vendor/etc/md`, and unmounts
   `/mnt/p39` again - once, before the modem starts. Only that directory stays
   mapped; no other path of the vendor rootfs is reachable afterwards.
3. p39 stays read-only ([ADR-0003](../../adr/0003-p39-disaster-restore.md)): a squashfs
   cannot be written, the mount is `ro`, and nothing else in V5 reads or
   writes the partition.
4. It is not a boot gate. A p39 that will not mount, or that holds no
   `vendor/etc/md`, is released, said in the boot log (`operator data (R:)
   absent`), and the bring-up goes on - the modem then runs as every earlier
   image did.
5. `v5mdfs` serves the tree through the row it already carries (`R:` is
   `/vendor/etc/md`) and answers the modem's path queries the way the vendor
   daemon does: the attribute of a path, a directory listing (FindFirst,
   FindNext, FindClose) and a file's times.

## Consequences

- Whether this is what the modem was missing for IMS is measured on the box,
  not by this ADR: the audit could not say whether the modem holds a built-in
  default IMS APN that the missing file only overrides.
- V5 on slot A now depends on slot B's rootfs for one directory. Nothing that
  worked before depends on it; the modem's operator data does.
- A disaster restore of p39 ([ADR-0003](../../adr/0003-p39-disaster-restore.md)'s
  exception) changes what the modem reads at its next start.
- Bench knobs in `modem.env`: `V5_P39_DEV`, `V5_P39_MNT`, `V5_MD_DIR`, so a
  host venue can place the three paths.

## Alternatives

- **Pack the tree into the image**: vendor data with APN names in a squashfs,
  stale the day the vendor updates it. Rejected, as for
  [ADR-0048](../../adr/0048-modem-configuration-databases.md).
- **The vendor `ccci_fsd` in a mount namespace rooted at p39**, inside the
  attended window ([ADR-0010](0010-attended-vendor-first.md)): it would prove
  the same tree with the vendor daemon, but it is a cell rather than a
  shipping path, and it puts a vendor component back on the boot path
  ([ADR-0012](../../adr/0012-source-built-implementation-boundary.md)). Not chosen.
- **Copy the tree to `/data` when an image is deployed, and bind from
  there**: a second copy of vendor data with no owner for its freshness.
  Rejected.
