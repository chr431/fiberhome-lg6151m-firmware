# Stock to Current V5 Image: Shortest Two-Hop Path and the Missing Stock-Upload Tool (2026-12-02 Analysis)

> **Conclusion first.** Taking an LG6151M with stock firmware on both slots to
> the current slot-A pair (`g26` kernel + `5.0.0-alpha.43.dev.2` rootfs) takes
> at shortest **two hops**, with no step-by-step intermediate upgrades: hop 1
> catches LK on `COM6` and flashes the pair directly into slot A; hop 2 flashes
> slot B to V5 over SSH. Serial cannot be skipped on hop 1 because stock has no
> update chain. At the time of this analysis (2026-12-02), the path was blocked
> by one missing piece: no tracked tool could upload ~56 MB of images onto `/data`
> on a stock box. (Subsequently implemented in [ADR-0051](../adr/0051-stock-v5-round-trip.md)
> via `v5trip.py` and `depot.py`.)
>
> **This is an analysis, not an installation.** Only read-only SSH sessions ran;
> no tools were modified and the path was not executed.
>
> **Applies to**: stock **RP0103** boxes matching [firmware.lock](../../firmware.lock).
> **Does not apply to**: stock RP0102 boxes, or boxes already running V5 (use
> [dev-loop](../runbooks/dev-loop.md)).

## Question

What is the shortest path from pure stock firmware to the current V5 image?

"Current image" here means the pair actually running on the box (`5.0.0-alpha.43.dev.2`
+ `g26`), rather than the older `5.0.0-alpha.41` in `VERSION` whose kernel hardcoded
`root=/dev/mmcblk0p26` and could not boot slot B ([ADR-0050](../adr/0050-dual-v5-ab-slots.md)).

## Method

Read-only analysis on 2026-12-02 night (`8b55f13`, clean tree):
- **Records**: `flash-state.tsv`, [VERSIONS.tsv](../../VERSIONS.tsv),
  [project-state](../reference/project-state.md), ADR-0050, and the four runbooks
  (`recovery`, `lk-raw-shell`, `lk-bootctrl`, `vendor-slot-operations`).
- **Code**: `v5slot`, `v5update`, `v5modem-up.sh`, `rcS`, and `tools/devkit/`
  (`drill.py`, `lk_console.py`, `lk_write.py`, `lk_flash.py`, `lk_bootctrl.py`, `serial_put.py`).
- **V4 workspace context**: `lg6151m-public` (`install/README.md`, `install/lk_flash.py`, `tools/lk_flash_v4_eth1.py`, `docs/FINDINGS.md`).
- **Host & Box**: size/SHA-256 checks, `p26_gate.py`, and read-only SSH inspection (`v5update status`, `v5slot status --hashes`, `bootctrl`, `/data` layout).

## Evidence

Captured on the local workstation (`device-readonly-state.txt`, `host-checks.txt`, `device-log-trace.txt`).

## Findings

### 1. Box and Artifacts Match Records

Observed at 2026-12-02 23:52 local: slot A held `5.0.0-alpha.43.dev.2` (`cb29c57`, `dirty:false`), `bootslot=a`; slot B held `alpha.42.dev.7`; both boots were `g26`; `bootctrl` was `0f000100000e00010000`; running version and floor were both `5.0.0-alpha.43.dev.2`, no pending trial; `/data/v5/firmware/vendor-md.sq` matched `firmware.lock`. Host artifacts matched `VERSIONS.tsv` and passed all five `p26_gate` checks.

### 2. Hop 1 Cannot Use the Update Chain

`v5update`, `usign`, and `update.pub` live inside the V5 image; stock has none of them and no SSH ([vendor-slot-operations](../runbooks/vendor-slot-operations.md)). Thus the first write to a stock box must use the LK raw shell on `COM6` ([lk-raw-shell](../runbooks/lk-raw-shell.md)): catch LK on power-cycle, `kcmdline append init=/bin/sh`, mount `p46` at `/mnt/data`, and write `p26` then `p25` with `lk_flash.py`.

### 3. No Step-by-Step Intermediate Upgrades Needed

The current pair is self-contained with no per-version `/data` migration: `rcS` creates `/data/v5/logs`, `v5update` seeds the floor from the running version when no state file exists, and `v5disk` exits 2 without deleting when no pin list exists. Intermediate versions (`<= alpha.41`) only spoke update format v1 (`v2` became default in `alpha.42`, ADR-0050 phase 3) and are not smaller. The 2026-11-08 first V5 boot used serial only because its rootfs was 1,062,374 B; the current pair is 55,922,688 B.

### 4. Path

| Hop | Action | Tools | Write Set | Cost |
|---|---|---|---|---|
| 1 | Catch LK, enter raw shell, stage images on `/data`, flash slot A | `lk_console.py`, missing upload step (section 5), `lk_flash.py` | `p26`, `p25`, `p1[2060..2069]` | 1 power-cycle; ~6 min over Ethernet (or +28 min over serial) |
| 2 | Stage `vendor-md.sq`, flash slot B to V5 | `push.py`, `v5slot` | `p39`, `p38` | ~1–2 min, no reboot |

Hop 1 shape (unexecuted sketch):
```sh
python3 tools/devkit/lk_console.py --mount-data
# Missing step at the time: upload boot + rootfs to /data/v5/update/ and verify SHA-256
MSYS_NO_PATHCONV=1 python3 tools/devkit/lk_flash.py --yes --resume \
    --part p26=/data/v5/update/<rootfs> --sum p26=sha256:<rootfs-sha256> \
    --part p25=/data/v5/update/<boot>  --sum p25=sha256:<boot-sha256> \
    --bootctrl a --reboot COM6
```
`--bootctrl a` writes the healthy stock-shaped 10 bytes and clears `TRY_A` after both readback digests pass ([recovery](../runbooks/recovery.md)).

Hop 2 shape (unexecuted sketch):
```sh
python3 tools/devkit/push.py --yes --local <vendor-md.sq> --remote /data/v5/firmware/vendor-md.sq
python3 tools/devkit/push.py --yes --local <boot>     --remote /data/v5/update/boot.img
python3 tools/devkit/push.py --yes --local <rootfs>   --remote /data/v5/update/rootfs.squashfs
# On the box:
v5disk pin /data/v5/firmware/vendor-md.sq
v5slot write-inactive --boot /data/v5/update/boot.img --rootfs /data/v5/update/rootfs.squashfs \
    --boot-sha256 <boot-sha256> --rootfs-sha256 <rootfs-sha256> --yes
v5slot status --hashes
```

- **Why not `deploy.py`**: after hop 1 the floor equals `43.dev.2`, and `deploy.py` refuses versions `<= floor` ([TOOLS.tsv](../../tools/TOOLS.tsv)).
- **`v5slot write-inactive` ignores version**: it checks no active trial, target unmounted, source SHA-256 match, boot `ANDROID!` + `cert1`, and rootfs four-fold gate.
- **`vendor-md.sq` must land before slot B**: otherwise `v5modem-up.sh` falls back to mounting `p39`, which would then be V5 and lack modem operator data ([ADR-0049](../archive/adr/0049-modem-operator-data.md)).
- **On a second box**: archive that box's own `p38`/`p39` and pack `vendor-md.sq` from its `p39` first (ADR-0050 decision 2).

### 5. What Was Missing

No tracked tool could upload large images to `/data` on a stock box:
- `lk_flash.py` only reads files already on `/data`;
- `lk_write.py` sends 76 base64 chars per 6 ms line (> 3 days for a 32 MiB boot image);
- `serial_put.py` hardcodes `/data/v5`, requires device `sha256sum`, and its 33 KiB/s rate was measured on a quiet `g16` V5 console ([access.md](../access.md)), whereas stock console has CCCI noise and inconsistent `sha256sum` observations ([board-facts](../reference/board-facts.md) section 3).

V4 solved this with `ifconfig eth1 up` in raw shell + `/fhrom/bin/curl` from a PC HTTP depot (`tools/lk_flash_v4_eth1.py`), which V5 had dropped ([devkit README](../../tools/devkit/README.md)). Also missing: a first-install runbook, a tracked tool to pull `p38`/`p39`, and a tool to pack `vendor-md.sq` from `p39`.

### 6. Path Not Yet Walked

V5's first install replaced V4 (which had SSH), not pure stock. Closest evidence is the Reset-key drill on `alpha.39` (2026-11-27), which wiped `/data/v5/{etc,secrets,plugins,dropbear,stats}` and booted on image defaults ([reset-key](../runbooks/reset-key.md)).

### 7. Risks

1. **Failure returns to stock, not brick.** Three failed boots on slot A cause Preloader to boot slot B, where `S99zmtk_boot_done` clones stock back to slot A ([ab-slot-vendor-overwrite](ab-slot-vendor-overwrite.md)). Slot B is then active and `p25`/`p26` may not open in raw shell (`lk-raw-shell` section 11.2).
2. **Wait until slot A V5 is healthy before hop 2**, as stock slot B is the only fallback until then.
3. **RP0103 only.** `g26` uses MTK test keys ([boot-image-signing](../reference/boot-image-signing.md)); a box with different LK keys rejects it.
4. **Raw shell is single-use.** Closing serial causes stock PID 1 to panic on EOF (`vendor-slot-operations`).
5. **A second box at the same IP hits `_local/known_hosts` mismatch** (`access.md` section 4); re-pin per `reset-key` step 4.

### Rejected Candidates

| Candidate | Why not |
|---|---|
| Direct update chain | Stock has no `v5update`, `usign`, or pubkey (section 2) |
| Stepwise older V5 versions | Extra reboots and v1-only updater (section 3) |
| `drill.py` | Stages over SSH, absent on stock |
| Stock FOTA / `/lib/upgrade` | Needs vendor web creds, unverified against V5 rootfs |
| Stock root channels (telnet/shadow) | Requires vendor creds and manual `bootctrl`, violating [AGENTS.md](../../AGENTS.md) invariants 2 & 3 |
| Pure serial upload | ~28+ min and no raw-shell uploader existed (section 5) |

## Open Questions (at 2026-12-02)

1. **Networking in stock raw shell**: conflicting notes between `access.md` (HTTP depot listed), `lk_write.py` (stale comment), `board-facts` / `lk-raw-shell` (no carrier on `eth1`), and V4 evidence (worked). Needed live measurement.
2. **Clean `/data` without `/data/v5`**: needed live drill confirmation.
3. **Devkit extension**: depot pull from PC in raw shell (`TOOLS.tsv` row + refusal test).
4. **First-install runbook**.
5. **Side finding**: `lk_bootctrl.py --slot b` wrote `00 00 01 ... 0e` while `lk_flash.py --bootctrl b` and `v5slot` wrote `0e 00 01 ... 0f` (which stock uses; see [V5-to-stock analysis](2026-12-03-v5-to-stock-return-path.md)).

## Disposition

- **Device**: four read-only SSH sessions, no lock, no writes.
- **Repo**: added this analysis and index entry only.

## See Also

- [ADR-0051](../adr/0051-stock-v5-round-trip.md) (2026-12-03 decision implementing this path via `to_v5.py` / `depot.py`, later unified into `v5trip.py`),
- [stock-v5-round-trip](../runbooks/stock-v5-round-trip.md) (runbook),
- [ADR-0050](../adr/0050-dual-v5-ab-slots.md) (dual-V5 A/B slots and archiving stock slot B),
- [recovery](../runbooks/recovery.md), [v4-migration](../archive/reference/v4-migration.md),
- [2026-12-03-v5-to-stock-return-path](2026-12-03-v5-to-stock-return-path.md) (reverse direction).
