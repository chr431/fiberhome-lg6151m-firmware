# ADR-0050: dual-V5 A/B slots and the phased path off the serial console

> Status: **accepted 2026-12-02** by the Lead. Architectural decision and
> staged implementation contract. No device partition, bootctrl byte, or
> firmware image has been modified in this PR yet. Acceptance of this ADR
> supersedes [ADR-0003](0003-p39-disaster-restore.md)'s read-only `p39` rule
> for normal operations (with governance/tool gate updates landing in Phase 1
> PRs) and schedules targeted amendments to
> [ADR-0014](0014-boot-success-handshake.md),
> [ADR-0015](0015-image-provenance.md),
> [ADR-0025](0025-update-chain.md),
> [ADR-0042](0042-completed-boot-arms-reset.md),
> [ADR-0043](0043-reset-key.md), and
> [ADR-0049](../archive/adr/0049-modem-operator-data.md). The companion engineering specification
> is [ab-slot-and-serial-free-design.md](../reference/ab-slot-and-serial-free-design.md).

> V6 applicability: revised for V6 by ADR-0060 - the symmetric A/B layout carries over (decision 1), but Slot B carries V6, not a second V5.

## Context

Since day one ([ADR-0003](0003-p39-disaster-restore.md), 2026-11-08), slot A
(`p25` `boot_a` + `p26` `rootfs_a`) has carried V5 while slot B (`p38` `boot_b`
+ `p39` `rootfs_b`) has remained untouched stock vendor firmware. That layout
was the right floor while V5 lacked a working kernel, WiFi, modem, and update
chain. At `5.0.0-alpha.41` (2026-12-01), V5 is a complete, source-built system,
and keeping pure vendor firmware in slot B now causes four operational defects:

1. **Fallback destroys slot A.** When slot A's retry counter exceeds 3, the
   stock Preloader switches to slot B, and the vendor rootfs's
   `S99zmtk_boot_done` runs `ab_image_sync "_a"`, overwriting `p25`, `p26`, and
   all other 14 A-slot pairs from slot B
   ([ab-slot-vendor-overwrite](../investigations/ab-slot-vendor-overwrite.md)).
2. **Slot B is inoperable without a serial cable.** Stock slot B disables the
   serial getty when `/fhconf/uart_conf` is absent, silences kernel logs when
   `/fhconf/printk_ctl` is absent, offers no usable SSH/ADB, ignores UART SysRq
   BREAK (`5.15.134`), and returns to slot A only by trapping LK on `COM6`
   ([vendor-slot-operations](../runbooks/vendor-slot-operations.md)).
3. **Slot B failed as a live vendor-forensics venue.** The 2026-11-29 slot-B
   round showed that starting stock `procd` from `init=/bin/sh` stalls without
   PID-1 early mounts, whereas offline analysis of unpacked `rootfs_b` plus
   running 64-bit musl vendor binaries under V5 with `LD_PRELOAD` resolved the
   IMS/SMS bring-up ([sms-ims-331-handoff](../investigations/sms-ims-331-handoff.md)
   sections 6-8). Stock `0mount_all` also runs `e2fsck` on NVRAM/data partitions
   and formats `/dev/block/user_data` if mount fails twice.
4. **Update and recovery carry avoidable complexity.** Because `p39` was off
   limits, [ADR-0025](0025-update-chain.md) had to build a two-phase update
   chain with a 32 MiB `boot-update.img` initramfs, two reboots per deploy, an
   ~89 MB bundle, a power-loss window during phase 2's `p25` write, and a 55 MB
   `/data/v5/rollback/` copy.

Static disassembly of `lk_a` ((local workstation capture))
and the Preloader ((local workstation capture))
confirms that the immutable B0 boot chain natively supports symmetric dual-V5
slots:

- **Preloader (`ab_ota_boot_check` / `ql_increase_boot_retry_count`)** is
  symmetric across `_a` and `_b`: every boot increments the active slot's `TRY`
  byte; at `TRY >= 4`, if the peer slot has `TRY < 4`, Preloader promotes the
  peer's priority to `0x0f`, demotes the failed slot's priority to `0x0e`,
  **leaves the failed slot's `TRY >= 4` intact**, syncs eMMC `EXT_CSD[179]`
  boot partition (`boot0`/`boot1`), and reboots. If both slots have `TRY >= 4`,
  Preloader refuses to ping-pong.
- **LK (`get_suffix`)** selects `_a` iff `priority_a >= priority_b`, else `_b`,
  and performs no partition copying. Both `boot_a` and `boot_b` use the same
  MTK RSA2048 `sec_level_0` verification chain (`tools/build/mtk_sign.py`).
  `app_load_rootfs_sig` is a stub returning `0`: neither `rootfs_a` nor
  `rootfs_b` is signature-checked by LK.
- **LK `kcmdline_subst` (`0xda20afdc`)** rewrites the exact placeholder
  `root=/dev/mmcblk0p24` to `root=/dev/mmcblk0p26` on `_a` and
  `root=/dev/mmcblk0p39` on `_b`. V5's current board DTS hardcodes
  `root=/dev/mmcblk0p26`, which would mount `p26` even from a slot-B boot;
  changing that one token to `root=/dev/mmcblk0p24` makes a single signed
  `boot.img` work identically in both slots.
- **Only one V5 runtime path touches `p39`**:
  [v5modem-up.sh](../../openwrt/feed/lg6151m-modem/files/lg6151m-modem-up) mounts `p39` read-only for
  one directory, `/vendor/etc/md` (768 files, 132 KB;
  [ADR-0049](../archive/adr/0049-modem-operator-data.md)). The V5 kernel already builds
  `CONFIG_BLK_DEV_LOOP=y`.

## Decision

Transition the board to **dual-V5 A/B slots** and systematically close every
remaining dependency on the serial console (`COM6`) in **three ordered stages**,
so each stage is independently verifiable and zero Phase 1 work is discarded in
Phase 2:

### Stage 1 (Phase 1): Dual-V5 static layout (Slot A = active V5, Slot B = Golden V5 recovery)

1. **New write boundary (replaces ADR-0003's `p39` read-only rule on acceptance).**
   - **Never writable by routine operations:** the **currently active** rootfs
     partition, all 14 B0 firmware pairs (`preloader`, `lk_*`, `tee_*`,
     `md1img_*`, `md1dsp_*`, `mcf1/2_*`, `spmfw_*`, `pi_img_*`, `dpm_*`,
     `medmcu_*`, `sspm_*`, `mcupm_*`, `connsys_gnss_*`), raw `/dev/mmcblk0`, and
     the GPT.
   - **Normal writable set:** the **inactive slot's** boot and rootfs pair
     (`p25`+`p26` while running on B; `p38`+`p39` while running on A), plus
     `p1[2060..2069]` (`bootctrl`), behind full read-back SHA-256 verification
     and the four-fold rootfs gate.
   - Full-disk restore remains a Lead-authorized disaster exception only.
2. **Archive stock slot B off-device and decouple `/vendor/etc/md` (amends ADR-0049).**
   - Pull and SHA-256-verify stock `p38` (`50a0cea5...`, 32 MiB) and stock
     `p39` (squashfs extent 48,607,232 B, `10bf6b6d...`; `f0755929...` is the
     full-partition hash, which the extent followed by zeros reproduces - the
     label was corrected on 2026-12-02, the archive was not touched) to
     workstation backup storage outside git before any write to `p38`/`p39`.
   - Pack `/vendor/etc/md` (132 KB) once from stock `p39` into a read-only
     squashfs image `/data/v5/firmware/vendor-md.sq`, record its SHA-256 in
     `firmware.lock`, pin it with `v5disk pin`, and update `v5modem-up.sh` to
     loop-mount it read-only (falling back to `p39` only if the archive is
     absent).
   - Rare future live vendor-forensics sessions remain reversible: flash the
     archived stock pair into the inactive slot from V5 over SSH, optionally
     place `/fhconf/uart_conf` and `/fhconf/printk_ctl` on `p45`, keep
     `TRY_A=0` and `SUCCESS_B=01` to prevent `zmtk_boot_done` sync, and restore
     V5 to the slot afterwards.
3. **Single dual-slot `boot.img` via LK placeholder.**
   - Change `root=/dev/mmcblk0p26` to `root=/dev/mmcblk0p24` in
     [mt6990-fiberhome-lg6151m.dts](../../board/lg6151m/mt6990-fiberhome-lg6151m.dts)
     and update the DTS oracle ([ADR-0023](0023-board-dts-in-git.md)).
4. **Slot-aware V5 runtime and tooling (amends ADR-0014 and ADR-0015).**
   - `S98v5boot` reads `bootslot=a|b` from `/proc/cmdline` and clears **only**
     the active slot's `TRY` byte (`p1@2061` for A, `p1@2066` for B), preserving
     both priorities and the peer slot's `TRY` byte. A peer `TRY >= 4` is
     published as `system.fallback_from=<peer>` so automatic fallbacks are
     visible in `v5state`/GUI/health and Preloader's double-failure guard stays
     intact.
   - `v5modem-up.sh` symlinks `md1img`, `md1dsp`, `mcf1`, and `mcf2` using the
     active slot suffix (`_a` or `_b`).
   - `v5state`, `v5ctl`, and `v5webd` expose `system.slot=a|b`.
   - `flash-state.tsv` and devkit tools (`lk_bootctrl.py`, `lk_flash.py`, and a
     new SSH-native `v5slot` utility) track and gate both slots (`p25/p26` and
     `p38/p39`).
   - `v5slot`'s four-fold gate mounts the candidate rootfs under `/run`, the
     tmpfs `rcS` mounts before the first service, so a switch asked for early
     in boot works (amended 2026-12-02: the gate sat under `/mnt`, a directory
     of the read-only rootfs until `S30modem` mounts a tmpfs there, and the
     panic budget's switch at `S05` was refused on the box before it began).
   - Slot B is populated with a proven, release-grade V5 image ("Golden V5").
     Slot A continues using the existing update path until Stage 3.

### Stage 2 (P0/P1): Serial-free management and self-healing guardrails

To eliminate routine reliance on `COM6`, close every failure mode that can
strand management without triggering A/B recovery:

1. **Trial-or-Rollback confirmation window (P0):** switching to a newly flashed
   slot enters `pending=trial`; if `v5update commit` is not received within a
   bounded window (e.g. 10 min), the device automatically restores `bootctrl` to
   the previous committed slot and reboots. Prevents "soft brick" (kernel boots
   and clears `TRY`, but network/SSH is broken).
2. **Boot-stage and multi-signal runtime hardware watchdog + Panic Budget (P0/P1, amends ADR-0042):**
   arm `/dev/watchdog` at the start of `rcS` (e.g. 180 s) so any early boot hang
   resets and advances `TRY` into A/B fallback; hand over after `S98v5boot` to a
   multi-signal feeder watching `v5super`, `v5netd`, and SSH reachability; add a
   panic budget (e.g. 3 panics within 10 min) that refuses to clear `TRY` or
   triggers fallback to the peer slot.
3. **Ethernet `eth0` runtime resilience (P0):** add bounded runtime carrier
   self-healing in `v5netd` for the mid-run `NO-CARRIER` failure mode
   ([hardware-driver-gaps.md](../archive/reference/hardware-driver-gaps.md) row 18), and
   close the `mtk_eth_soc` lost-completion root cause + 24 h soak.
4. **Independent local out-of-band management and SSH supervision (P0):** move
   `usb0` (`169.254.9.1/16`, [ADR-0016](0016-usb-device-mode.md)) earlier in
   boot, add `usb0` to `S40ssh`'s priority list, keep `usb0` converged at
   runtime, and move `dropbear` under `v5super` supervision with a health row.
5. **`/data` common-mode fault immunity (P1):** because both slots share `p46`
   (`/data`), guarantee fallback to read-only image defaults for LAN/USB/nft/SSH
   when `/data` fails to mount or operator configs fail validation; run
   non-destructive `e2fsck -p` on mount failure; bypass `/data/v5/dev/`
   experimental overrides when booted in automatic fallback (`peer TRY >= 4`).
6. **Physical escape hatches and cross-slot crash forensics (P1, amends ADR-0043):**
   detect held Reset key at `S08v5reset` (early boot, before `v5keyd`) and held
   WPS key (`pio 1`) at boot as a physical force-slot-switch; keep `ramoops`
   geometry identical across both slots and rotate >=5 boot logs so panic stacks
   from a failed slot are always readable over SSH from the surviving slot.

### Stage 3 (Phase 2): Symmetric A/B OTA (supersedes ADR-0025 two-phase apply)

Once Stages 1 and 2 are field-proven, upgrade `v5update`, `update_bundle.py`,
and `deploy.py` to symmetric A/B switching:

- `v5update apply` refuses to write the inactive slot unless the active slot is
  `committed` (`pending=none`), preventing two unverified builds from occupying
  both slots simultaneously.
- `v5update apply` writes `boot.img` and `rootfs.squashfs` directly to the
  unmounted inactive slot, verifies full SHA-256 read-backs plus MTK `cert1` and
  four-fold rootfs gates, sets the target slot `priority=0x0f, TRY=0x00` and
  current slot `priority=0x0e, TRY=0x00`, enters `pending=trial`, and reboots
  **once**.
- `boot-update.img` and `configs/update/update-init.sh` are retired (cutting
  bundle size by ~32 MiB and removing the `p25` power-loss write window).
- `v5update rollback` verifies the peer slot and flips `bootctrl` back in one
  reboot, freeing `/data/v5/rollback/`.

## Consequences

- **No more vendor overwrite on fallback.** Slot B no longer contains
  `S99zmtk_boot_done`, so exhausting `TRY_A` never clobbers `p25`/`p26`.
- **Fallback lands on a full V5 gateway.** An automatic fallback preserves LAN,
  WiFi, 5G, SSH, Web GUI, SysRq, and `pstore` capture; the failed slot's
  partitions are unmounted and can be inspected and repaired over SSH without a
  serial cable.
- **Explicit governance shift.** Replacing `p39` invariance requires updating
  [AGENTS.md](../../AGENTS.md) invariant 1, parity matrix row 3, `flash-state.tsv`,
  and unit tests that currently hard-forbid `p39` writes; those edits land in
  the Phase 1 implementation PRs after Lead acceptance of this ADR.
- **Residual hardware boundary.** Corrupting B0 (`preloader`/`lk_*`), GPT, or
  suffering eMMC hardware failure still requires serial/hardware recovery; V5
  never writes B0 or GPT, and the committed-before-write gate prevents double-slot
  software bricks.

## Alternatives

- **Keep status quo (`A=V5, B=pure stock`).** Rejected: preserves the vendor
  overwrite hazard on `TRY_A` overflow, leaves fallback inoperable without
  `COM6`, and keeps the two-phase update-kernel cost forever.
- **Patch stock vendor rootfs in `p39` (strip `ab_image_sync`, enable UART/SSH).**
  Rejected: breaks `p39` immutability without gaining V5 availability or
  symmetric A/B OTA; introduces an unmaintained binary-repacked vendor image
  with `5.15.134` (no SysRq) and `0mount_all`'s `/data` format hazard.
- **Jump straight to symmetric A/B OTA in one big-bang PR.** Rejected: couples
  bootloader DTB validation, `p39` decoupling, slot-aware boot scripts, and a
  rewrite of `v5update`/`deploy.py` into a single high-risk cutover. Staged
  rollout (Stage 1 -> Stage 2 -> Stage 3) proves each invariant on the box
  before retiring the two-phase updater.
