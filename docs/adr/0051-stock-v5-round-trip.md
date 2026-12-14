# ADR-0051: Stock <-> V5 Round-Trip Tooling — What Each Direction Writes, Mandatory Backups, and How Stock Return Is Triggered

> Status: **accepted 2026-12-03** by the Lead; revised on 2026-12-08 for the public
> repository. The tooling is implemented and verified end-to-end on real
> hardware (`V5 -> stock -> V5`, with slot A returning byte-for-byte identical to
> pre-departure); measured timings are in
> [round-trip](../runbooks/stock-v5-round-trip.md) ("Measured").
> 2026-12-08 revision: `to_v5.py` and `to_stock.py` were unified into
> `v5trip.py` (preserved on `release/5.0`; superseded on `main` by `stocktrip.py`), the lab mains relay
> (`power_socket.py`) was removed, and [`stock_web.py`](../../tools/devkit/stock_web.py)
> retains only read-only route discovery and HTTP state probing. `to-v5` hop 1
> uses a manual reboot (via stock gateway UI or physical power cycle) to catch
> LK; `v5slot switch --uncommitted` (`SUCCESS=0x00`) lets `to-stock` trigger
> stock `S99zmtk_boot_done`'s upgrade-activation branch in a single soft reboot
> to sync both slots (older images fall back automatically to `boot-hang=3`);
> fresh stock installs auto-stage the RP0103 archive, hop 1 stages SSH public
> keys for keyless `prod` images, and `to-stock --clean-v5-data` performs a full
> cleanup. On 2026-12-03 Lead set four requirements: stability first, optimize
> speed within stability; `V5 -> stock` uses SSH by default (serial only as
> fallback when V5 is unreachable), while `stock -> V5` hop 1 uses serial;
> scope is stock RP0103 and post-A/B-redesign V5; mandatory backups and user
> settings restore.
>
> Read-only analyses of both directions:
> [2026-12-02](../investigations/2026-12-02-stock-to-current-image-path.md) and
> [2026-12-03](../investigations/2026-12-03-v5-to-stock-return-path.md). This
> ADR grants one documented exception to [AGENTS.md](../../AGENTS.md) invariant
> 3 and answers the question [ADR-0050](0050-dual-v5-ab-slots.md) left open:
> how to leave V5.

> V6 applicability: V6 decision pending - ADR-0061 settles the V6 install and return path that replaces the stock round trip.

## Context

- **Two-slot layout** ([ADR-0050](0050-dual-v5-ab-slots.md)): slot A is `p25` + `p26`, slot B is `p38` + `p39`; `bootctrl` is 10 bytes at `p1` offset 2060. LK picks the slot by priority byte and rewrites `root=/dev/mmcblk0p24` to `p26` or `p39`, so stock boot images are identical across slots and slot B mounts `p39`. Preloader increments the slot's `TRY` on every boot and switches to the peer at 4.
- **Stock mirror script** (`S99zmtk_boot_done`, only in stock rootfs) checks two bytes at the end of init: if its own `success != 01` (upgrade activation) or the peer slot's `TRY > 3` (rollback repair), it copies all 16 partition pairs from the active slot to the peer slot. Rollback repair was observed twice (2026-11-09 and 2026-11-11) with byte evidence; upgrade activation existed in code but had not yet been observed before 2026-12-08.
- **Stock firmware has no SSH**; the only entry point is the LK raw shell over serial. Stock BusyBox provides `md5sum`, `dd`, `cmp`, `head`, `openssl`, but lacks `base64`, `od`, `reboot`, and `sha256sum` behaved inconsistently across two observations ([board-facts](../reference/board-facts.md) section 3). Under the stock kernel's raw shell, inactive-slot partitions may fail to open ([lk-raw-shell](../runbooks/lk-raw-shell.md) section 11.2).
- **Already in repo**: `v5slot write-inactive` (writes inactive slot with readback verify; `--allow-vendor-forensics` skips only the four-fold rootfs gate); `rcS` on-request hang hook (`/data/v5/run/boot-hang`, max 3); `lk_flash.py` gated device writes. **Missing**: pushing images to a stock box, pulling over SSH, settings backup/restore, and an orchestrator chaining these steps with mandatory backups.
- **Measured on the box (2026-12-03)**: among the 16 pairs, `mcf1` and `mcf2` differ in partition digest between A and B, but their file contents are byte-for-byte identical (ext4 metadata differs); `boot` and `rootfs` differ (both V5); preloader `boot0` and `boot1` match. Evidence is in local workstation captures.

## Decision

### 1. Directions and Channels

- **V5 -> stock: SSH by default.** Serial is only a fallback when V5 is unreachable via SSH.
- **Stock -> V5: hop 1 must use serial** (power-cycle to catch LK and enter raw shell); hop 2 uses SSH.
- Scope is limited to stock **RP0103** and post-A/B-redesign V5 pairs. Stock boot digests are in [firmware.lock](../../firmware.lock) (`boot_a`, `boot_b`); stock rootfs rows `rootfs_stock` and `rootfs_stock_extent` were added to `firmware.lock`. Other stock versions are refused.

### 2. V5 -> Stock: Write Inactive Slot, Then Trigger Sync via `v5slot switch --uncommitted` (Fallback: `boot-hang=3`)

1. Mandatory backup (section 6).
2. Write stock pair into inactive slot: `v5slot write-inactive --allow-vendor-forensics`. Zero-pad rootfs to full partition size, then verify full-partition digest equals `rootfs_stock`. Read back twice: once through page cache and once with `O_DIRECT`, trusting media; if cached read mismatches while `O_DIRECT` matches, retry up to 3 times and log every digest. (Added after a 2026-12-03 uncached/cached mismatch anomaly.)
3. Leave a return ticket (section 8).
4. Trigger (auto-selected via `v5slot --help` on target, or explicit `--trigger-mode switch|hang`):
   - **Fast path (recommended, newer V5 images)**: `v5slot switch <peer> --uncommitted --allow-vendor-forensics --yes` sets the peer stock slot to higher priority with `SUCCESS=0x00` via `/dev/mmcblk0p1` (`2060..2069`, e.g., `0e000100000f00000000` from A -> B), followed by one soft reboot. Stock `S99zmtk_boot_done`'s `check_bootctrl()` sees `SUCCESS != 0x01`, runs `ab_image_sync` across all 16 pairs, and clears `TRY`, restoring both slots in one reboot while keeping the V5 slot healthy (`SUCCESS=0x01, TRY=0x00`) for Preloader fallback.
   - **Compatibility path (older V5 images)**: write `3` to `/data/v5/run/boot-hang` and soft-reboot. After 3 hangs (~12 min), Preloader falls back to the peer stock slot on boot 4 and stock mirrors itself back (~19.5 min total to stock HTTP).
5. Only two outcomes exist: both slots are stock, or stock fails to boot and Preloader returns to V5. No intermediate state.

**Do not guess stock's LAN IP.** `/data/config/network` may say `192.168.1.1` while stock actually comes up on `192.168.8.1` via DHCP. `trigger` uses `stock_web.discover_hosts()` to read default gateways across all PC NICs plus `--host` / `--stock-host`.

**Comparison with earlier single-reboot notes.** Initially deferred on 2026-12-03 until upgrade activation was proved; verified on hardware on 2026-12-08 with `rootfs/usr/sbin/v5slot` `--uncommitted` (writing `SUCCESS=0x00`, unlike WPS long-press which writes `SUCCESS=0x01` and would strand the box in a mixed slot state).

### 3. Serial Fallback: Write All Four Slot Partitions to Stock

When V5 will not boot or SSH is unreachable: catch LK, enter raw shell, write `p26`, `p39`, `p25`, `p38` all to stock, write slot-A healthy `bootctrl`, and reboot.

**Documented exception to invariant 3.** Invariant 3 requires the four-fold `p26` gate before writing `bootctrl`. Here, `bootctrl` intentionally points to stock `p26`, permitted only when all three hold:
- `p25` and `p26` were just written by this tool and read back matching `firmware.lock` stock rows;
- the local stock archive was verified against `firmware.lock`;
- the operator explicitly passed `--serial`.

Outside this path, invariant 3 applies unmodified.

### 4. Stock -> V5 Hop 1: Write Active Slot In-Place in Raw Shell

- Read `bootslot` from `/proc/cmdline` and write the **active slot** pair: rootfs first, then boot; set `bootctrl` healthy on the same slot.
- **Do not write the inactive slot.** Under stock kernel it may not open (section 11.2); V4's `flash.sh` also wrote active `p26` + `bootctrl` in place.
- **Before writing rootfs**, read all rootfs files into page cache (`find` + `md5sum`) so programs running until reboot remain in RAM.
- Version gate: active-slot digests must match `firmware.lock` stock rows; if `/etc/release` is readable, `BUILDNUM` must match RP0103.
- Stock raw shell facts (measured 2026-12-03): kernel `5.15.134`, BusyBox `v1.36.1`, `sha256sum` present, no `base64` applet, OpenSSL 3.x (`openssl base64` reads stdin only, not positional file args, so encoders always pipe via stdin; after echo-off, prompt and marker share a line `~ # B64START`, matched by line suffix).
- Session end: closing serial is not an exit. Stock kernel panics on console EOF (V5 does not). Every session ends with a reboot observed to reach boot markers.
- Failure mode: if V5 fails 3 times on the active slot, Preloader falls back to stock on the peer slot and stock mirrors itself back; the next install reads the then-current `bootslot`.

### 5. Hop 2: Write Peer Slot over SSH from V5

Backup the still-stock peer slot, then `v5slot write-inactive` the V5 pair. If active slot is B, `v5slot switch a` and reboot. Final state: both slots V5, slot A active, no trial.

### 6. Mandatory Backup

Before writing anything, the tool must hold a verified copy of every byte it will overwrite; any mismatch aborts with no bypass flag.

| Side | What is backed up | How it is verified |
|---|---|---|
| V5 (SSH) | Full partitions `p25`, `p26`, `p38`, `p39`, `p7`, `p8`, `p9`, `p10`; `bootctrl`; both settings trees; state | Device computes SHA-256 first, pulled to PC and recomputed; must match |
| Stock (raw shell) | Active pair, peer pair (if openable); `bootctrl`; `/data/config` | Device digest matched against local RP0103 archive verified against `firmware.lock`; `/data/config` pulled over serial |

Both `mcf1` and `mcf2` pairs are backed up because stock's sync rewrites slot A's `mcf1_a`/`mcf2_a` (section 9).

### 7. User Settings

- V5 settings: `/data/v5/{etc,secrets,plugins,cfg,dropbear,storage.pin}`; stock settings: `/data/config`.
- Both are backed up before leaving either side, verified on arrival, and restored from backup only if missing or changed.
- Restore checks the device identity digest first and refuses another device (settings contain host keys and local address overrides).

### 8. Return Ticket

Before leaving V5, save the active slot's V5 pair into `/data/v5/roundtrip/`, reading directly from the active partitions and verifying digests against backup. On return, if the ticket matches, no image transfer is needed. Fresh installs without a ticket use HTTP depot (`tools/devkit/depot.py`, device uses stock `/fhrom/bin/curl`) or slow serial upload fallback.

### 9. Stock Script Remains the Only B0 Writer

This tool never writes B0. On `V5 -> stock`, stock's own script mirrors all 16 pairs; `mcf1_a`/`mcf2_a` ext4 metadata changes while file contents remain identical. Backups capture all 4 `mcf` partitions; restoring them still requires a Lead-authorized disaster exception.

## Consequences

- **V5 -> stock takes ~5 min** (measured 2026-12-08): `v5slot switch --uncommitted` completes in one soft reboot (~2 min 47 s from reboot to stock HTTP 200 + 60 s settle; 5 min 10 s total including mandatory backup/write). Legacy images fall back to `boot-hang=3` (~20 min).
- **Stock -> V5 takes 6 min 55 s / 7 min 50 s** (measured 2026-12-08, `v5trip.py to-v5`; earlier `to_v5.py` took 440 s on 2026-12-03). Serial upload is 31.7 KiB/s (~30 min without a ticket), making the return ticket worthwhile.
- **Post-round-trip state**: slot A is byte-identical to pre-departure backup; slot B holds slot A's pair.
- **No image changes**: round-trip tested on existing `alpha.43.dev.2` + `g26` without modifying `rcS` or `v5slot`.
- **Tool inventory**: `v5trip.py` (V5 orchestrator on `release/5.0`; superseded on `main` by [`stocktrip.py`](../../tools/devkit/stocktrip.py)), [`stock_web.py`](../../tools/devkit/stock_web.py), [`tripbackup.py`](../../tools/devkit/tripbackup.py), [`depot.py`](../../tools/devkit/depot.py), each with a row in [TOOLS.tsv](../../tools/TOOLS.tsv) and host unit tests; [firmware.lock](../../firmware.lock) tracks RP0103 and `vendor-md.sq`; procedure is in [round-trip](../runbooks/stock-v5-round-trip.md).
- **Parity matrix & checklist row 75** (added 2026-12-03 per Lead, [matrix](../archive/reference/V5_PARITY_MATRIX.md), [checklist](../archive/reference/v5-checklist-state.tsv)): `should` extension row, `partial` pending verification of section 3 serial fallback and ticketless fresh install.

## Alternatives

| Candidate | Why not |
|---|---|
| Activation-byte trigger, single reboot (rejected 2026-12-03, adopted 2026-12-08) | Adopted on 2026-12-08 after hardware verification of `v5slot switch --uncommitted` triggering `S99zmtk_boot_done` `check_bootctrl()` |
| Write inactive slot, boot it, write peer over SSH | Inactive slot may not open under stock kernel |
| Full-disk restore | Local full-disk image is RP0102 with device identity; ADR-0003 reserves it for disaster exceptions |
| Bare `v5slot switch` to stock | Leaves peer slot as V5 with no serial-free cleanup (2026-12-03 analysis) |
| Faster `rcS` fail to shorten hang | Requires changing the image; stabilize image-agnostic path first |
| `sha256sum` in stock raw shell | Tool probes first and falls back to `md5sum`; 2026-12-03 confirmed both shells have `sha256sum` and agree |
