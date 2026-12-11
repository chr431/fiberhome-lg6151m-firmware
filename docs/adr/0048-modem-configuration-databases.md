# ADR-0048: the modem's configuration databases are mounted read-only at boot

Status: **accepted 2026-11-30**

> V6 applicability: revised for V6 by ADR-0060 - `v5mdfs` and the modem stack carry over (decision 2), but the mount lives in `v5modem-up.sh`, which V6 replaces.

## Context

MD1 keeps its operator and network configuration in two partitions of its
own, `mcf1` (8 MiB, `mmcblk0p7`) and `mcf2` (8 MiB, `mmcblk0p8`). The vendor
fstab mounts them at `/mnt/vendor/mdota` and `/mnt/vendor/mdota2`, and at
every modem start MD1 asks the file service for `mdota2/mtk_default|custom/
MTK_OPOTA_SBPID_388.mcfopota`, `MTK_NWOTA_SBPID_388.mcfnwota`,
`MTK_OPOTA_GENERAL.mcfopota` and `mdota2/misc_data/*` - the IMS certificates
under `cacerts/{tls,ikev2}` and the PLMN tables under `plmn/TS25`. `mcf2`
holds 1.9 MB: MediaTek's default set for every SBP id, the product's
`custom/` overrides, and `misc_data`.

V5's bring-up, `v5modem-up.sh`, linked `/dev/block/mcf1_a` and `mcf2_a` and
mounted only the four NVRAM views. Measured 2026-11-29: at every modem start
MD1 opens six database names under each of `mdota/`, `mdota2/mtk_default/`
and `mdota2/custom/` - eighteen opens - and on `alpha.41.dev.2` every one
answered `-9 No such file or directory`; the modem ran on its built-in
defaults. No image before `alpha.41.dev.3` ever served them. No document
recorded that as a decision: the script's own test pinned "the four NVRAM
views and nothing else", written to keep p39 unmounted
([ADR-0003](0003-p39-disaster-restore.md)), and the two were pinned
together.

What the databases change on this box is measured only in part. With them
mounted the modem read them at its next start and defined its PDP context
table from them; IMS did not register either way
([modem-ims-netagent](../investigations/modem-ims-netagent.md)).

## Decision

1. `v5modem-up.sh` mounts `/dev/block/mcf1_a` at `/mnt/vendor/mdota` and
   `/dev/block/mcf2_a` at `/mnt/vendor/mdota2`, read-only and `noload`, beside
   the four NVRAM views and before the modem starts.
2. They are not a boot gate. The modem boots without its databases, as every
   earlier image did: one that does not mount is logged (`WARN modem
   configuration databases (mcf1, mcf2) not mounted`) and the bring-up goes
   on. The boot log's `views=<n> mcf=<n>` says how many are up.
3. Nothing in V5 writes them. They are the vendor's data, read in place and
   never copied into git or into an image
   ([AGENTS.md](../../AGENTS.md) invariant 5), and `custom/` stays whatever
   the vendor's own means put there.
4. The running slot's own pair is used (`_a` with slot A), as `md1img_a` is.
5. `v5mdfs` serves them through the root table it already carries (`T:` is
   `/mnt/vendor/mdota2`, `S:` is `/mnt/vendor`): the file service does not
   change.

## Consequences

- The modem gets its operator customisation (SBP 388's OPOTA and NWOTA
  tables) and its certificates at every start. On the box the PDP context
  table then came from the databases - one `IP` profile at one start, one
  `IPV4V6` profile at another - where before it held whatever the
  NVRAM had kept.
- `AT+ESBP=7,"<flag>"` readbacks taken on an image without this change are the
  built-in defaults, not the product's. None of them is to be quoted again
  until it has been re-read with the databases mounted.
- Read-only with `noload` leaves a journal the vendor did not replay as it
  is, and never writes to the partition.
- Six views under `/mnt/vendor` where there were four: anything that judges
  the mounts reads `views=` from the boot log rather than assuming a count.

## Alternatives

- **Leave them unmounted**, as every image before this one did: the modem
  runs unconfigured, and nothing in V5 can say which of its behaviours the
  missing tables explain. Rejected.
- **Copy the databases into the image**: vendor data in git or in a squashfs,
  and stale the day the vendor updates `custom/`. Rejected.
- **Mount them read-write, as the vendor does**: V5 has nothing to write
  there, and the first write would be a new decision. Rejected for now.
