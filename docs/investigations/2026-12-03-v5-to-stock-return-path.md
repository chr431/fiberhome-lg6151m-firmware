# V5 to Pure Stock: Shortest Two-Step Serial-Free Return Path (2026-12-03 Analysis)

> **Conclusion first.** Returning an LG6151M running V5 back to stock firmware
> on both slots takes at shortest **two steps**, both over SSH: write the
> locally backed-up stock pair into the inactive slot, then boot that stock
> slot so its own `S99zmtk_boot_done` mirrors itself to the peer slot. At the
> time of this analysis (2026-12-03), only the slow retry-overflow trigger
> (~15 min) was available; the single-reboot activation trigger needed a tool
> to write the 10-byte `bootctrl` (`SUCCESS=0x00`), which was later implemented
> as `v5slot switch --uncommitted` in [ADR-0051](../adr/0051-stock-v5-round-trip.md).
> Byte-for-byte verification or wiping `/data/v5` still requires one serial
> session (or `--clean-v5-data` in `v5trip.py`).
>
> **This is an analysis, not an execution.** No device login or partition write
> occurred.
>
> **Applies to**: device running V5 with local stock RP0103 boot + rootfs
> backups (stock firmware is never distributed by this repository; users provide
> their own bytes). **Does not apply to**: full-disk backups or backups from
> another device. Reverse direction:
> [stock-to-current-image-path](2026-12-02-stock-to-current-image-path.md).

## Question

What is the shortest path from V5 back to pure stock, assuming the user holds a local stock backup and the repository distributes only hashes and tools?

"Pure stock" means: both slots hold the stock pair, `bootctrl` is in stock healthy state, and `/data` has no V5 leftovers (stock `/data/config` reset is optional, section 6).

## Method

Read-only analysis on 2026-12-03 (`8b55f13`, no device login):
- **Records**: [ADR-0050](../adr/0050-dual-v5-ab-slots.md), [ADR-0003](../adr/0003-p39-disaster-restore.md), [ab-slot-vendor-overwrite](ab-slot-vendor-overwrite.md), [baseline-v4](../archive/reference/baseline-v4.md), [b0-hashes.tsv](../reference/b0-hashes.tsv), [firmware.lock](../../firmware.lock), [gpt-layout.tsv](../reference/gpt-layout.tsv), and `vendor-slot-operations`, `lk-raw-shell`, `recovery`.
- **State & Scripts**: 2026-12-02 23:52 read-only capture, `zmtk_boot_done`, `bootctrl.sh`, `0mount_all`, `1restore`, plus tracked `v5slot`, `v5update`, `rcS`, `S05v5logd`, `S08v5reset`, `v5trial`, `v5modem-up.sh`, `lk_flash.py`, `lk_bootctrl.py`.

## Evidence

Local workstation capture (`host-checks.txt`, `vendor-stock-scripts/`).

## Findings

### 1. Only Four Partitions, `bootctrl`, and `/data/v5` Need Restoration

| Location | What V5 Touched | Action to Return to Stock |
|---|---|---|
| `p25`, `p26` (slot A) | V5 boot and rootfs | Write back stock pair |
| `p38`, `p39` (slot B) | V5 since [ADR-0050](../adr/0050-dual-v5-ab-slots.md) (older boxes still stock) | Write back stock pair (skip if already stock) |
| `p1[2060..2069]` | `bootctrl` | Healthy stock bytes, `TRY=0` on both slots |
| `p46` (`/data`) | Added `/data/v5` (`secrets`, `dropbear` host keys, logs) | Delete (stock does not clear it) |
| `p3`, `p4`, `p5`, `p6` | V5 mounts `nvcfg`, `nvdata`, `protect1`, `protect2` rw | Leave untouched (same stock `md1img` firmware) |
| B0, preloader, GPT, `p45` `fh_conf`, etc. | No write path in V5; `fh_conf` unmounted | Leave untouched |

Tracked block-device writes target only `p25`, `p26`, `p38`, `p39`, and `p1` (10 bytes). [v5modem-up.sh](../../src/lg6151m-modem/lg6151m-modem-up.sh) mounts `p3`–`p6` rw for `v5mdfs` using the stock modem firmware ([firmware.lock](../../firmware.lock)), so they remain consistent for stock.

### 2. Only Two Backup Images Are Needed

| Image | Size (B) | SHA-256 | Repo Reference |
|---|---|---|---|
| Stock `boot` (identical A/B) | 33,554,432 | `50a0cea5...f7f02844` | [firmware.lock](../../firmware.lock) (`boot_a`, `boot_b`) |
| Stock `rootfs` (raw squashfs) | 48,607,232 | `10bf6b6d...75880e9bb` | [ADR-0050](../adr/0050-dual-v5-ab-slots.md) |
| Stock `rootfs` (zero-padded to full partition) | 134,217,728 | `f0755929...0feaa93e2` | [baseline-v4](../archive/reference/baseline-v4.md), [lk-raw-shell](../runbooks/lk-raw-shell.md) |

Per stock `0mount_all`, per-unit data lives in `nvcfg`, `nvdata`, `protect1/2`, `fh_conf`, `fh_data`, and `/data`; `boot` and `rootfs` are model/version-wide images. The local full-disk image cannot be used here because it is RP0102 (`rootfs_b.bin` squashfs length 48,520,137 vs RP0103's 48,605,539), carries unit identity, requires raw-disk writes (refused by V5 tools), and [ADR-0003](../adr/0003-p39-disaster-restore.md) reserves full-disk restore for disaster exceptions.

### 3. Stock Repairs the Peer Slot Itself

At the end of init, stock `S99zmtk_boot_done` checks the active slot from `bootctrl` priority and mirrors all 16 partition pairs (starting from preloader `boot0`/`boot1`) via `dd` whenever either holds:

| Condition | Script Branch | Meaning |
|---|---|---|
| Active slot `success != 01` | `check_bootctrl` | Upgrade activation: new slot mirrors itself back on first boot |
| Peer slot `TRY > 3` | `ql_ab_status_check` | Rollback repair: healthy slot repairs failed peer |

Both directions were coded symmetrically; slot-B rollback repair was directly observed with byte evidence ([ab-slot-vendor-overwrite](ab-slot-vendor-overwrite.md)). Of the 16 pairs, 11 are identical A/B in [b0-hashes.tsv](../reference/b0-hashes.tsv) (10 B0 firmware + stock boot); `preloader`, `mcf1`, `mcf2`, and `connsys_gnss` are unrecorded (`mcf1`/`mcf2` are mounted ro by V5 at `/mnt/vendor/mdota`).

### 4. Two-Step SSH Path

| Step | Action | Tools | Write Set | Cost |
|---|---|---|---|---|
| 1 | Push stock pair and write inactive slot | `push.py`, `v5slot write-inactive` | Inactive pair | ~1–2 min, no reboot (reversible while V5 runs) |
| 2 | Boot stock slot with a section-3 trigger | Reboot + trigger | Peer 16 pairs + `bootctrl` | ~15 min (hang=3) or 1 reboot (activation byte) |

Step 1 shape (from active slot A):
```sh
python3 tools/devkit/push.py --yes --local <stock-boot>   --remote /data/v5/update/stock-boot.img
python3 tools/devkit/push.py --yes --local <stock-rootfs> --remote /data/v5/update/stock-rootfs.squashfs
# On the box:
v5slot write-inactive --boot /data/v5/update/stock-boot.img \
    --rootfs /data/v5/update/stock-rootfs.squashfs \
    --boot-sha256 <boot-sha256> --rootfs-sha256 <rootfs-sha256> \
    --allow-vendor-forensics --yes
```
`--allow-vendor-forensics` bypasses only the four-fold rootfs gate; boot validation and readback digests still run.

Step 2 triggers:

| Trigger | Pre-reboot `bootctrl` | Stock Branch | Status on 2026-12-03 |
|---|---|---|---|
| Upgrade activation | `0e 00 01 00 00 0f 00 00 00 00` (`SUCCESS_B=0x00`) | `check_bootctrl` | Later implemented in `v5slot switch --uncommitted` (ADR-0051) |
| Retry overflow | `0e 04 01 00 00 0f 00 01 00 00` (written by Preloader) | `ql_ab_status_check` | Available via `echo 3 > /data/v5/run/boot-hang; sync; reboot` (~15 min) |
| Bare slot switch | `0e 00 01 00 00 0f 00 01 00 00` (`v5slot switch`) | Neither branch runs | Trap: leaves peer slot V5 with no SSH |

### 5. Single Serial Session (All Four Slot Partitions)

Without relying on stock's mirror script, all four partitions can be flashed from slot-A raw shell (`v5slot switch a` first if active on B):
```sh
MSYS_NO_PATHCONV=1 python3 tools/devkit/lk_flash.py --yes --resume \
    --part p26=/data/v5/update/stock-rootfs.squashfs --sum p26=sha256:<rootfs-sha256> \
    --part p39=/data/v5/update/stock-rootfs.squashfs --sum p39=sha256:<rootfs-sha256> \
    --part p25=/data/v5/update/stock-boot.img       --sum p25=sha256:<boot-sha256> \
    --part p38=/data/v5/update/stock-boot.img       --sum p38=sha256:<boot-sha256> \
    --bootctrl a --reboot COM6
```
`lk_flash.py` checks sizes and readback digests without V5 rootfs gates, leaves B0 untouched, allows removing `/mnt/data/v5` in the same shell, and requires explicit Lead exemption to invariant 3. (`lk_bootctrl.py --slot a` cannot be used here because it checks `flash-state.tsv`.)

### 6. After Returning

- **Verification**: stock has no SSH; partition digests require LK raw shell, while SSH-free paths verify via stock HTTP availability and V5 LAN/SSH absence.
- **Config**: stock `/data/config` persists across V5 unless wiped; factory-reset from stock UI if clean defaults are desired.
- **Leftovers**: stock leaves `/data/v5` intact; holding the Reset key before leaving V5 clears `etc`/`secrets`/`dropbear` ([reset-key](../runbooks/reset-key.md)), while full removal requires raw shell (or `--clean-v5-data` before final reboot).

### 7. Risks

1. **Irreversible once stock reaches end of init** (peer slot is overwritten immediately).
2. **Stock rewrites all 16 pairs** (power loss mid-mirror carries stock upgrade risk).
3. **No fallback if stock fails to boot** (after `TRY=4`, only serial recovers; verify digests before writing).
4. **V5 daemons never switch to stock** (without `--allow-vendor-forensics`, the four-fold gate refuses).
5. **`boot-hang` requires images from 2026-12-02+ (`01e9cc1`)**; older images must use serial.
6. **Backup must match box's stock version (RP0103)**.
7. **Stock formats `/data` if mount fails**.
8. **`check_bootctrl` and slot-A-active mirror paths were unexecuted on 2026-12-03** (later verified on hardware 2026-12-08 per ADR-0051).

### Rejected Candidates

| Candidate | Why not |
|---|---|
| Full-disk restore | RP0102/unit-specific, raw-disk write, downgrades B0/modem ([ADR-0003](../adr/0003-p39-disaster-restore.md)) |
| Bare `v5slot switch` | Leaves peer slot as V5 (section 4) |
| Stock cloud upgrade | Requires enabling `RemoteUpgradeEnable`; uninstrumented format |
| Stock root channels | Requires vendor creds and manual `bootctrl`, violating [AGENTS.md](../../AGENTS.md) invariants 2 & 3 |
| `lk_bootctrl.py --slot a` | Strictly checks `flash-state.tsv` |

## Open Questions (at 2026-12-03)

1. Whether `boot0`/`boot1` and A/B `mcf1`/`mcf2`/`connsys_gnss` are identical.
2. Whether stock factory reset wipes `/data`.
3. Reliability of catching LK on soft reboot from V5 slot A (`vendor-slot-operations` vs `lk-raw-shell` section 9).
4. Whether `p38`/`p39` open cleanly from slot-A raw shell.
5. Whether factory `rootfs` A and B were identical out of box.
6. Stock script reads `priority` byte rather than `/proc/cmdline`.

## Disposition & Follow-up

- **Device**: no login, no writes.
- **Follow-up items (1–4)** were subsequently resolved in [ADR-0051](../adr/0051-stock-v5-round-trip.md), [firmware.lock](../../firmware.lock), [`v5slot`](../../rootfs/usr/sbin/v5slot), and [stock-v5-round-trip](../runbooks/stock-v5-round-trip.md).

## See Also

- [ADR-0051](../adr/0051-stock-v5-round-trip.md)
- [stock-v5-round-trip](../runbooks/stock-v5-round-trip.md)
- [stock-to-current-image-path](2026-12-02-stock-to-current-image-path.md)
- [ab-slot-vendor-overwrite](ab-slot-vendor-overwrite.md)
- [vendor-slot-operations](../runbooks/vendor-slot-operations.md)
- [ADR-0050](../adr/0050-dual-v5-ab-slots.md)
