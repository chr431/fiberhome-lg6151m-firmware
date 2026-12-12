# What the replaced vendor daemons did that V5's replacements do not

## Question

V5 has replaced several vendor components with source. The replacements carry
the device today, which proves the *paths exercised so far* work - not that the
replacements are complete. Which vendor behaviour is still missing, and when
would it bite?

## Method

Static, from the shipped binaries rather than from boots: the dynamic symbol
tables and the string tables of the vendor daemons already pulled to
(local workstation capture) (`nm-dyn.txt`, `strings.txt`),
cross-checked against what `src/` actually calls. Every claim below is a symbol
or a path from the vendor binary that has no counterpart in our source.

| vendor component (sha256 prefix) | replaced by | on the boot path |
|---|---|---|
| `ccci_mdinit` (5003d260) | `v5mdboot` | yes, since 2026-11-12 |
| `nvram_daemon` (a47a9b43) | `v5modem-nvram` | yes, since 2026-11-12 |
| `mipc_wan_cli` (20f1357f) | `v5modemd` | yes, since 2026-11-12 |
| `ccci_rpcd_com` (0ef37242) | `v5rpcd` | no, instrument only |
| `ccci_fsd` (c1b6e095) | `v5mdfs` | no, bench only |

## Findings

### F1. The NVRAM first-boot initialisation is not replaced, only the marker

`nvram_daemon` imports `NVM_Init`, `NVM_GetFileDesc`, `NVM_CloseFileDesc`,
`Check_FileVerinFirstBoot`, `FileOp_RecoveryData` and `iFilePRODUCT_INFOLID`,
and carries the string `Check FILE_VER in first boot, and fail to generate
FILE_VER`. So it is not a marker writer: it opens the NVM files directly,
checks a file-version record on first boot, and **recovers data and validates
product info** when that record is missing or wrong.

`v5modem-nvram` writes the readiness marker and nothing else - `src/` has no
`FILE_VER`, `PRODUCT_INFO` or recovery path at all. On this device the NVM
files are already initialised by the vendor's own history, so nothing shows.
The gap opens on a **first boot, a blank or restored p3-p5, or a factory
reset**: the modem would be told its NVRAM is ready while nobody created the
records it is about to read.

### F2. The modem's timezone and config directory are not propagated

`ccci_mdinit` links `libuci.so` and calls `uci_load`/`uci_lookup_next` on
`/etc/config/system`; it also carries `/data/ccci_cfg`, `/data/ccci_cfg/%s` and
`/data/ccci_cfg/timezone`. So it reads the system UCI configuration, creates a
per-modem config directory and writes the timezone into it.

`v5mdboot` reads no UCI and never creates `/data/ccci_cfg` (`src/` has no
match for either). Latent effect: the modem keeps its own default timezone, so
`+CCLK`, log timestamps and any NVRAM record carrying a local time are offset -
quiet, wrong, and only visible when someone compares a modem timestamp with
the AP's.

### F3. Modem logging config and `/dev/devmap` are not touched

The same binary carries `/dev/devmap`, `/data/mdlog/mdlog1_config` and
`/data/mdl/mdl_config`, and imports `pthread_create`/`gettimeofday` around
them. `v5mdboot` has `--mdlog-mode` as a boot-data word with a default of 0 and
never opens `/dev/devmap`.

This is the least dangerous of the three - it costs diagnostics, not function -
but it is the same class of gap: a vendor-side file we could honour and do not.

### Also noted: the CCB user check

`ccci_mdinit` imports `ccci_ccb_init_users` and `ccci_ccb_check_users`, i.e. it
registers a user and refuses to run twice through a shared counter. V5 relies on
`pidof` in the boot script instead (`src/lg6151m-modem/lg6151m-modem-up.sh`, `start_one`).
That is a different guarantee: `pidof` cannot see a bootstrap that is mid-start
but not yet named, so two starts in the same second are still possible.

## What this does not cover

`mipc_wan_cli` -> `v5modemd` is **not** reviewed here: the client is a socket
and epoll program whose surface is large, and the dial it performs is already
verified on hardware (`ping`, DNS and HTTP after the boot chain). A field-level
comparison of the MIPC messages would be its own pass.

`ccci_rpcd_com` and `ccci_fsd` are instruments, not boot-path replacements, and
their contracts are the subject of the sibling investigation; they are out of
scope here.

## Consequence

None of the three is a reason to change the boot path today - the device works,
and F1 only matters at initialisation time. They are reasons to (a) know that a
blank-NVRAM boot is not covered, and (b) decide deliberately whether to
implement FILE_VER recovery and the timezone propagation, rather than discover
them on a board that has been wiped.
