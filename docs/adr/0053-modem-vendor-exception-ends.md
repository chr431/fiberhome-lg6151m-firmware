# ADR-0053: the modem's vendor exception ends - B2 is zero

> Status: **accepted 2026-12-03** by the Lead. The beta gate counts
> [checklist](../reference/checklist-state.tsv) row 54 (Modem: B2 quarantine)
> among its functional must rows, and the row could not close while
> [ADR-0010](../archive/adr/0010-attended-vendor-first.md) said "the modem vendor bundle is a
> temporary B2 exception; B2 <= 3 is not claimed". The Lead accepted this ADR
> on the evidence below. It closes the modem half of that window; the window's
> WiFi half (ADR-0004's R1 exception) is not touched here.

> V6 applicability: holds for V6 unchanged - ADR-0060 decision 2 carries the source-first modem stack over as a feed package.

## Context

[source-control.md](../reference/source-control.md) defines B2 as vendor
userspace daemons and libraries with no source, with the target "zero or
quarantine <= 3 modem items" - the three being `ccci_mdinit`, `ccci_fsd` and
`ccci_rpcd_com`. On 2026-11-09 no source component brought the modem up, so
ADR-0010 opened an attended window and declined the claim.

Since then each vendor daemon was replaced in the boot path, one at a time
under the [substitution protocol](../archive/reference/substitution-protocol.md):
`nvram_daemon` by `v5modem-nvram`, `mipc_wan_cli` by `v5modemd`,
`ccci_mdinit` by `v5mdboot`, `ccci_rpcd_com` by `v5rpcd` and `ccci_fsd` by
`v5mdfs`. The registry is
[vendor-components.md](../reference/vendor-components.md).

**Measured on the box** (2026-12-03, `5.0.0-alpha.43.dev.4` on slot A,
uptime 4000 s; (local workstation capture) and
`beta-probe-6.txt`):

- **No process of the boot runs a vendor binary.** Every executable is in the
  read-only rootfs (`/usr/sbin`, `/bin/busybox`), and judged by `argv`
  tokens none names `ccci_fsd`, `ccci_mdinit`, `ccci_rpcd_com`,
  `nvram_daemon` or `mipc_wan_cli`. The modem chain is `v5rpcd` (pid 1564),
  `v5mdfs --serve` (1572), `v5mdboot --start` (1609), `v5modemd netagent`
  (2069) and `v5modemd --keep` (2081).
- **The image carries none.** No file of those names is under `/usr/sbin`,
  `/usr/bin` or `/bin` (the only matches are V5's own `v5modem-nvram` and
  `v5rpcd`), and `tools/build/rootfs_release.py` fails the build when one is
  in the packed image.
- **The capability is served:** `md1:4`, the bearer up with an address, the
  health plane 53 ok and 0 down at the time of the reading.
- **The vendor bundle is on `/data`, not in the image** (`/data/v5/p5bundle`,
  13 entries, and working copies under `/data/v5/modem`). A normal boot does
  not select it: `v5modem-up.sh` reads `SHIPPED_RPCD=v5` and
  `SHIPPED_MDFS=v5`, and only the substitution cell's overrides
  (`V5_RPCD_IMPL`, `V5_MDFS_IMPL`, `DAEMONS`) name the vendor one.

So B2 is 0 - below the quarantine of three, and below what the row asked.

## Decision

1. **The modem's temporary B2 exception ends.** B2 is 0 and is claimed from
   this ADR. Checklist row 54 is `done` on the evidence above.
2. **Source-first is the contract for the modem user space.** Every daemon
   and client in the boot path has a source record
   ([vendor-components.md](../reference/vendor-components.md)); a vendor
   binary returns to the boot path only by a new ADR.
3. **The bundle stays on `/data` as the substitution cell's control, and
   `ccci_fsd` stays `instrument`.** The cell needs the vendor file service to
   compare against, which is why "no script in the boot path names it" does
   not hold for it and its row does not move to `replaced`. It is a
   measurement control, not part of any release, and no row grants it
   permission to ship. Removing it from the box is a separate instruction
   from the Lead, with one boot to show the outcome unchanged.
4. **Nothing else in ADR-0010 changes.** Its WiFi half stays as it is.

## Consequences

- `tools/checklist/checklist.py check` stops counting row 54 against the beta
  gate.
- [source-control.md](../reference/source-control.md)'s acceptance line ("M6
  cannot pass with ... B2 > 3") is met with margin, and SC-6 (the isolation
  of quarantine binaries) has nothing to isolate in the image.
- [binary-inventory.md](../archive/reference/binary-inventory.md)'s section on the
  quarantine budget, which still read "candidate", is corrected in the same
  change.
