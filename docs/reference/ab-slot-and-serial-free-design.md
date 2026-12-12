# Dual-V5 A/B slots and serial-free operations: engineering design

> **Status: active (approved 2026-12-02, PRs #190–#196).**
> Engineering design companion to [ADR-0050](../adr/0050-dual-v5-ab-slots.md). Stages 1–3
> landed in `5.0.0-alpha.42.dev.5` + kernel `g26` and run on both Slot A and Slot B. The
> [audit](../investigations/ab-slot-serial-free-audit-2026-12-02.md) of the same day found
> that the boot-stage watchdog of Stage 2 was not in that image and that the rollback nets
> had no recorded run on the box: which of the table's proofs hold is that page's, and its
> open items are what remains of this design. Historical bootloader disassembly notes are
> backed by binary inspection recorded in
> (local workstation capture) and
> (local workstation capture).

## 1. Binary-verified Preloader and LK A/B contract

The immutable B0 boot chain on this board (`mmcblk0boot0`/`mmcblk0boot1`
Preloader + `p23`/`p36` `lk_a`/`lk_b`) implements a symmetric A/B state machine
backed by the 32-byte `boot_control` structure at `/dev/mmcblk0p1` (`misc`)
offset `2048..2079`:

```text
p1 offset  len  field
2048        4   reserved / slot_suffix prefix (00 00 00 00)
2052        4   magic = 0x42414342 LE ("BCAB", bytes 42 43 41 42)
2056        1   version = 0x01
2057        1   nb_slot = 0x02
2058        2   reserved (00 00)
2060        1   slot A priority  (0x0f active, 0x0e standby, 0x00 demoted)
2061        1   slot A TRY       (incremented by Preloader on every A boot)
2062        1   slot A success   (0x01 in V5 steady state)
2063        1   slot A uptype    (0x00 in V5 steady state)
2064        1   slot A reserved  (0x00)
2065        1   slot B priority
2066        1   slot B TRY       (incremented by Preloader on every B boot)
2067        1   slot B success
2068        1   slot B uptype
2069        1   slot B reserved
```

### 1.1 Preloader (`mmcblk0boot0`, load VA `0x00200e80` at file offset `0x800`)

Disassembly of `preloader_boot0_512k.bin` proves the exact transition table:

| Function (VA) | Exact behaviour | Design implication |
|---|---|---|
| `ql_increase_boot_retry_count` (`0x201690`) | Reads `p1@2048`; picks `slot = (pri_a < pri_b) ? 1 : 0`; increments `retry[slot] += 1` (`p1@2061` or `p1@2066`) and writes back. | Symmetric for A and B. Every boot spends 1 retry regardless of slot. |
| `ab_ota_boot_check` (`0x202418`) | Reads active `suffix`, `ab_retry`, `ab_boot_success`, and eMMC `EXT_CSD[179]` boot part. If `ab_retry < 4`, continues booting active slot. If `ab_retry >= 4`: skips switch if `is_abnormal_boot()`; otherwise reads peer's retry via `0x201878`. If `peer_retry >= 4`, prints `[AB] [QL_AB] A/B system ab_retry abnormal, don't switch boot` and stops switching. If `peer_retry < 4`, calls `ab_switch_boot_part` (`0x2023c0`). | Preloader enforces a built-in double-failure stop when both `TRY_A >= 4` and `TRY_B >= 4`. |
| `rollback_slot` (`0x201a7c`, called by `0x2023c0`) | Sets `priority[peer] = 0x0f`; if `priority[old] == 0x0f`, sets `priority[old] = 0x0e`; **does not clear `retry[old]` (`>= 4`) or touch `retry[peer]` or `success`**. | **Critical invariant:** after an automatic fallback from A to B, B boots with `pri_a=0e try_a=04 pri_b=0f try_b=01`. Preserving `try_a=04` gives V5 an exact hardware signal of fallback (`system.fallback_from=a`) and keeps Preloader's double-failure guard armed. |
| `ab_switch_boot_part` (`0x2023c0`) | Calls `rollback_slot(peer)`, switches eMMC `EXT_CSD[179]` (`1` for `_a`, `2` for `_b`) via `0x201c5c`, then resets (`0x24833c`). Also runs if `misc` priority disagrees with current eMMC boot part. | Linux userspace only needs to write `p1@2060..2069`; Preloader reconciles `EXT_CSD[179]` automatically on reboot. |

### 1.2 LK (`lk_a.img`, link VA `0xda200000` at file offset `0x200`)

| Function (VA) | Exact behaviour | Design implication |
|---|---|---|
| `get_suffix` (`0xda20aaa8`) | Reads `p1@2048`; verifies magic `BCAB`; returns `"_a"` if `pri_a >= pri_b`, else `"_b"`. Used to load `boot_{a,b}`, `md1img_{a,b}`, `md1dsp_{a,b}`, `spmfw_{a,b}`, `dpm_{a,b}`, `medmcu_{a,b}`, `connsys_gnss_{a,b}`. | LK never writes `p1` and never copies partitions. |
| `bootctrl` cmdline hook (`0xda20afdc..0xda20b068`) | If `_a`: appends `bootslot=a` and calls `kcmdline_subst("root=/dev/mmcblk0p24", "root=/dev/mmcblk0p26")`. If `_b`: appends `bootslot=b` and calls `kcmdline_subst("root=/dev/mmcblk0p24", "root=/dev/mmcblk0p39")`. | **Trap avoided:** V5's current DTS hardcodes `root=/dev/mmcblk0p26`, which LK will NOT rewrite on `_b`. Switching the DTS to `root=/dev/mmcblk0p24` makes one signed `boot.img` work identically on both slots. |
| `app_load_rootfs_sig` (`0xda200a6c`) | `movs r0, #0; bx lr` (`return 0`). | LK performs zero signature verification on `rootfs_a` (`p26`) or `rootfs_b` (`p39`). |
| Verified boot (`boot_a` / `boot_b`) | Live serial capture `recover3-20261109-230651.raw` confirms `[SEC] SBC_EN = 0, SEC_LEVEL: 0` and `[SEC] boot_b cert chain vfy pass`. | The independent `tools/build/mtk_sign.py` (`mt2737` RSA2048 test chain, [boot-image-signing.md](boot-image-signing.md)) signs boot images accepted on both `p25` and `p38`. |

---

## 2. Stage 1 (Phase 1): Dual-V5 static layout (Golden V5 in Slot B)

Goal: eliminate vendor overwrite and serial-only fallback immediately while
keeping Stage 1's diff small and 100% reusable for Stage 3.

### 2.1 Stock backup and `/vendor/etc/md` decoupling (amends ADR-0049)

1. **Off-device archive (one-time, read-only before any B-slot write):**
   - Pull full `p38` (33,554,432 B, expected SHA-256
     `50a0cea5de78a61c5aeb6bd6ae4e665fb820dd0e3d5d5e6931538492f7f02844`) and
     `p39` (full 128 MiB or squashfs extent 48,607,232 B + full-partition
     SHA-256 `f07559293a0d208c143ff0b3d418795b0ddc158ada13998c79479ad0feaa93e2`)
     to workstation `_local/backup/stock-slot-b/` and external backup.
   - Clean up stale `/data` scratch directories (`/data/archive`, `/data/gw`,
     `/data/build`, `/data/repro`) so `/data` recovers >1.2 GiB of free headroom
     (currently ~274 MiB free of 2.49 GiB).
2. **Pack `/vendor/etc/md` into a pinned read-only squashfs:**
   - Extract the 768 files (132 KB) from stock `p39` into a deterministic
     squashfs `/data/v5/firmware/vendor-md.sq` (~140 KB; not tracked in git,
     preserving AGENTS invariants 4 and 5).
   - Record its SHA-256 in [firmware.lock](../../firmware.lock) and register it
     under a pinned `v5disk` class (or `v5disk pin`).
   - Update [v5modem-up.sh](../../src/lg6151m-modem/lg6151m-modem-up.sh) to mount
     `${V5_MD_SQ:-/data/v5/firmware/vendor-md.sq}` read-only via loop
     (`CONFIG_BLK_DEV_LOOP=y` is already enabled in
     [base-6.18.44.config](../../configs/kernel/base-6.18.44.config)) onto
     `/vendor/etc/md`, falling back to `p39` only when the archive is absent.

### 2.2 Dual-slot kernel DTB (`root=/dev/mmcblk0p24`)

- Edit [mt6990-fiberhome-lg6151m.dts](../../board/lg6151m/mt6990-fiberhome-lg6151m.dts)
  `chosen/bootargs`: replace `root=/dev/mmcblk0p26` with `root=/dev/mmcblk0p24`.
- Update `board/lg6151m/dts.sha256` and the oracle hash in
  `tests/unit/test_board_dts.py`; cut a new kernel generation (`g26`), sign it
  once, and verify on slot A first that `/proc/cmdline` receives
  `root=/dev/mmcblk0p26` and `bootslot=a`.

### 2.3 Slot-aware V5 boot scripts and observability

1. **`S98v5boot` (amends ADR-0014):**
   - Parse `bootslot=a` or `bootslot=b` from `/proc/cmdline` (fail closed if
     neither is present).
   - Read all 10 bytes at `p1@2060..2069`.
   - Record fallback detection: if active slot is `a` and `try_b >= 4` (or active
     slot is `b` and `try_a >= 4`), write `/run/v5/slot.fallback` naming the
     failed peer and log `bootdone: fallback from slot <peer> (peer_try=0x...)`.
   - Clear **only the active slot's `TRY` byte** (`seek=2061` for `a`,
     `seek=2066` for `b`, 1 byte `\000`, `conv=notrunc`), leaving both
     priorities and the peer's `TRY` byte untouched; verify by reading back all
     10 bytes.
   - Check the trial flag (Stage 2, section 3.1): when `pending=trial` is active
     for this slot, do **not** clear `TRY` permanently until commit or let the
     trial timer govern confirmation (exact semantics in section 3.1).
2. **`v5modem-up.sh`:**
   - Detect `slot=a|b` from `/proc/cmdline` (default `a` for host tests without
     `bootslot=`) and create `/dev/block/md1img -> md1img_$slot`,
     `/dev/block/md1dsp -> md1dsp_$slot`, and mount `mcf1_$slot` / `mcf2_$slot`.
3. **Slot visibility (`v5state` / `v5ctl` / `v5webd`):**
   - Publish `system.slot` (`a` or `b`), `system.fallback_from` (`none`, `a`, or
     `b`), and `system.slot_pending` (`none` or `trial`) on the state bus and
     display them in `v5ctl status` and the Web GUI header.

### 2.4 Dual-slot governance, `v5slot` CLI, and `flash-state.tsv` (amends ADR-0015)

- **New on-device tool `/usr/sbin/v5slot`:**
  - `v5slot status`: prints active slot (`bootslot=`), raw 10-byte `bootctrl`,
    decoded priorities/retries/success, and SHA-256 of active and inactive
    boot/rootfs extents.
  - `v5slot write-inactive --boot <file> --rootfs <file> --boot-sha256 <hex> --rootfs-sha256 <hex> [--yes]`:
    1. Refuses if the active slot cannot be determined from `/proc/cmdline`.
    2. Maps target partitions strictly to the **inactive** slot (`a -> p38/p39`,
       `b -> p25/p26`) and refuses if either target appears in `/proc/mounts`.
    3. Verifies source hashes, MTK `cert1` presence in `boot`, and the four-fold
       rootfs gate by loop-mounting the source squashfs read-only.
    4. Writes rootfs first, boot second; `sync`s; verifies full read-back
       SHA-256 on both target partitions.
  - `v5slot switch <a|b> [--trial <sec>] [--yes]`:
    1. Verifies target slot's boot (`cert1` + size) and rootfs (four-fold gate
       via read-only mount) on the eMMC partition itself before touching `p1`.
    2. Writes `p1@2060..2069` with target `pri=0x0f, try=0x00, succ=0x01` and
       current `pri=0x0e, try=0x00, succ=0x01` (explicit switch clears peer
       `TRY` because the peer is known healthy).
    3. Reads back all 10 bytes and refuses reboot on mismatch.
- **`flash-state.tsv`:** extend to carry rows for `p25`, `p26`, `p38`, and
  `p39` (newest row per partition owns that partition's provenance).
- **Devkit tools (`lk_bootctrl.py`, `lk_flash.py`, `p26_gate.py`):**
  - Replace hardcoded "refuse `p39`" with "refuse active slot's rootfs and all
    B0 partitions; allow `p25/p26/p38/p39` behind read-back hash + four-fold
    gate (`rootfs_gate.py`)".
  - Retain `lk_bootctrl.py` / `lk_flash.py` strictly as disaster-recovery tools.

### 2.5 On-demand vendor forensics procedure (when ever needed)

If a future investigation requires running the stock `5.15.134` kernel and full
vendor userspace:
1. From V5 over SSH, flash the archived stock `p38` + `p39` into the inactive
   slot using `v5slot write-inactive --allow-vendor-forensics` (explicit flag
   bypassing the V5 four-fold gate).
2. Optionally mount `p45` (`fh_conf`) and touch `uart_conf` and `printk_ctl` to
   enable stock serial getty (`login.sh`) and FiberHome `printk` (`rcS`).
3. Switch `bootctrl` to that slot with peer `TRY = 0x00` and `SUCCESS = 0x01` so
   `zmtk_boot_done`'s `ab_image_sync` branch stays inert.
4. After collecting evidence, switch back to the V5 slot and re-flash Golden V5
   into the inactive slot.

---

## 3. Stage 2 (P0/P1): Serial-free management and self-healing guardrails

Changing A/B slots alone prevents vendor overwrites and gives a usable fallback,
but does **not** eliminate serial dependence if a bad build or runtime fault
locks out management while keeping `TRY = 0` or hanging before `S98v5boot`.
The table below maps every remaining obstacle to its concrete design.

**What "serial-free" means here** (Lead decision, 2026-12-02): no
day-to-day case needs the console on `COM6`. The mains socket on `COM9` is not
counted against it. It is a switch whose whole job - cutting and restoring
power - a person at the box can do by pulling the plug, so it stays what it is,
a development convenience: a case it carries is serial-free, and only a case
that needs `COM6` is not.

| Pri | Obstacle | Concrete mechanism & owning component | Acceptance proof |
|---|---|---|---|
| **P0** | **Soft brick** (kernel boots and reaches `S98v5boot`, clearing `TRY`, yet SSH/LAN/WiFi/USB is unreachable) | **Trial-or-Rollback (`v5slot` / `v5update` + `v5trial.svc`):** switching to an untested slot writes `/data/v5/update/trial` (`slot=<target>`, `peer=<old>`, `deadline_s=600`). On boot of a trial slot, `S98v5boot` does **not** treat the slot as committed and starts `v5trial` (countdown on monotonic uptime, immune to NTP jumps). Only an explicit `v5update commit` (or `v5slot commit`) over SSH/GUI removes the trial marker and clears `TRY`. If the deadline expires without commit, `v5trial` writes `bootctrl` back to `peer` (`pri=0f, try=00`) and calls `reboot -f`. | Host test of monotonic countdown + rollback write; on-box drill switching to a slot without committing and observing automatic return to peer slot after timeout. |
| **P0** | **Early-boot hang before `S98v5boot`** (system freezes in `rcS` without panicking, so `TRY` never reaches 4) | **Boot-stage hardware watchdog (`v5wdog --boot-stage`, started at the top of `rcS`):** the boot stage of the feeder opens `/dev/watchdog` (the hardware's 31 s maximum) before `/data` is mounted, kicks it every 5 s while `rcS` runs, and lets go when `rcS` returns - it is `rcS`'s child and follows its exit - or when a 180 s budget is spent, in both cases without the magic close so the dog stays armed and `v5wdog.svc` takes it next. If `rcS` hangs in `S16netd`/`S20wifi`/`S30modem`/`S35lan`, the SoC watchdog hard-resets the board 31 s after the budget; Preloader increments `TRY` each time and automatically switches to the peer slot on attempt 4. | Host test with the real binary (`tests/c/wdog_stage_test.c`); on-box fault injection (simulated hang in a test `rc.d` hook) proving hardware reset and automatic peer-slot boot. |
| **P0** | **LAN (`eth0`) TX stall & mid-run `NO-CARRIER` drop** ([hardware-driver-gaps.md](../archive/reference/hardware-driver-gaps.md) rows 18 & 21) | ① **Runtime carrier self-heal in `v5netd`:** poll `eth0` `operstate`/`carrier` + MDIO PHY link status (`BMSR` / `ethtool` ioctl) every 5 s; when PHY reports partner link or `carrier` stays `0` anomalously after a drop with `IFF_UP`, perform a rate-limited `eth0` down/up (max 1/60 s, 3/hour) and log `netd.eth0_carrier_heal`.<br>② **TX stall closure:** keep `g25`'s in-poll lost-completion reclaim (`0018`-`0020`), capture the first real-traffic orphan log to identify root cause, and pass a 24 h soak (checklist row 31). | Unit test for carrier-heal state machine & rate limit; on-box forced carrier/link drill + 24 h soak. |
| **P0** | **Single management interface & unsupervised `dropbear`** (late USB bring-up; `usb0` omitted from `IFACES`; `dropbear` unsupervised) | ① **Promote `usb0` (`169.254.9.1/16`) to first-class out-of-band link:** move gadget bring-up earlier ([`S18usb`](../../rootfs/etc/rc.d/S18usb), independent of `S30modem`/`S35lan`), bind `usb0` in `S40ssh` / `dropbear.svc`, and have `v5netd` enforce `usb0` UP + `169.254.9.1/16` continuously.<br>② **Supervise `dropbear` (`dropbear.svc`):** migrate `dropbear` to a `v5super` manifest with `service.dropbear` and `ssh.banner -> restart:dropbear` in `checks.tsv`. | Host tests for boot order & `dropbear.svc` manifest; on-box `kill -9 dropbear` respawn check + SSH over `usb0` with `eth0` unplugged. |
| **P1** | **Shared `/data` (`p46`) common-mode lockout** (corrupted `/data` ext4 or bad `/data/v5/etc/` breaks both slots) | ① **Fallback-safe defaults:** `S35lan`, `S18usb`, `v5nft`, and `dropbear` must fall back to read-only image configs whenever `/data` is unmounted or an operator overlay fails validation; `usb0` SSH 22 and read-only `/etc/dropbear/authorized_keys` are non-overridable invariants.<br>② **Safe `fsck`:** in `rcS`, if `mount /dev/mmcblk0p46 /data` fails, run `e2fsck -p` once and retry mount (never `mkfs`).<br>③ **Fallback safe-mode:** when `system.fallback_from != none`, skip `/data/v5/dev/` and experimental `modem.env` overrides. | Host tests with missing/unwritable `/data` and malformed operator JSONs; verify SSH + `usb0` + `br-lan` still come up cleanly. |
| **P1** | **Runtime non-D-state wedge & post-`S98` panic boot-loop** ([ADR-0042](../adr/0042-completed-boot-arms-reset.md) open items) | ① **Multi-signal runtime watchdog feeder (`v5wdog`):** takes `/dev/watchdog` from the boot stage once `rcS` has returned; feeds only while `v5super` responds, `v5netd` heartbeat advances, and `dropbear` is listening on the port `S40ssh` serves (`/run/v5/ssh.port`, 22 unless the operator moved it - a probe fixed to 22 reset a box on another port three minutes into every boot, audit 2026-12-02) (with a bounded grace to let `v5super` respawn a crashed daemon before starving the watchdog).<br>② **Panic Budget:** persist short-uptime panic timestamps (from `pstore` detection in `S05v5logd`); if >=3 panics occur within 10 min on the same slot, do not arm a blind reset loop — switch to the peer slot (if `peer_try < 4`) or stop arming and mark `health` down. | Host state-machine tests for feeder starvation and panic-budget trip; controlled on-box feeder test. |
| **P1** | **No-serial crash & early-boot forensics** (blindness after an automatic fallback) | ① **Uniform `ramoops` region across both slots** (and retire the legacy g17 `boot-update.img` that lacked the g18+ `ramoops` reservation).<br>② **Multi-boot log retention:** rotate `/data/v5/logs/boot.log` and `dmesg.early/late` with >=5 historical copies so a fallback boot never overwrites the failed slot's logs.<br>③ **Optional `netconsole`:** toggleable via `/data/v5/etc/netconsole.conf` for dev sessions that want live early kernel output over LAN without `COM6`. | Verify on-box that a controlled panic on slot A leaves `dmesg-ramoops-*` readable from slot B over SSH. |
| **P1** | **Physical escape hatches without a serial cable** ([ADR-0043](../adr/0043-reset-key.md) open item; unused WPS key) | ① **Early Reset-key hold at `S08v5reset`:** sample Reset GPIO (`pio 110`) during early `rcS`; if held continuously for >=5 s at power-on, trigger `v5reset` before any network/config service starts.<br>② **WPS-key (`pio 1`) force-slot-switch:** if WPS GPIO is held continuously for >=5 s during early `rcS` (before `S15netid`), invoke `v5slot switch <peer> --force-physical` and reboot, giving a last-resort physical slot toggle without `COM6`. | Host unit tests for GPIO hold classifier; on-box physical press verification. |
| **P2** | **Double-bad-slot prevention & SSH-only deploy** | ① **Commit-before-write lock:** `v5update apply` and `v5slot write-inactive` refuse to overwrite the inactive slot while `pending=trial` is active (must `commit` or `rollback` first).<br>② **Multi-transport `deploy.py`:** accept `--host 192.168.9.1` or `169.254.9.1` (`usb0`), drop all `COM6` requirements from the normal deploy path, and keep `drill.py`/`lk_*` strictly for disaster recovery. | Host unit tests asserting refusal on uncommitted trial state and SSH-only deploy dry-run. |

---

## 4. Stage 3 (Phase 2): Symmetric A/B OTA (supersedes ADR-0025 two-phase apply)

Once Stage 1 and Stage 2 are proven on hardware, `v5update` transitions from
single-slot two-phase initramfs rewriting to direct inactive-slot A/B updates:

1. **Bundle format `v5.update.v2`:**
   - Contains `manifest`, `manifest.sig` (ed25519 `usign`), `boot.img` (32 MiB,
     MTK-signed, `root=/dev/mmcblk0p24`), and `rootfs.squashfs`.
   - Drops `boot-update.img` (~32 MiB saved per bundle; total ~55 MB instead of
     ~89 MB).
2. **`v5update apply <bundle.v5u>` (single reboot, zero power-loss brick window):**
   - Verify ed25519 signature, member SHA-256 + sizes, anti-rollback floor, MTK
     `cert1`, and four-fold rootfs gate.
   - Refuse if `pending != none` (active slot must be committed so peer slot is
     a guaranteed known-good floor).
   - Identify inactive slot (`a -> p38/p39`, `b -> p25/p26`).
   - Skip writing any target partition whose current SHA-256 already matches the
     bundle; otherwise `dd` rootfs then boot, `sync`, and verify full read-back
     SHA-256.
   - Write `/data/v5/update/trial` (`target`, `peer`, `version`, `deadline_s`),
     update `p1@2060..2069` (`target pri=0f try=00`, `peer pri=0e try=00`),
     read back `bootctrl`, and perform **one** soft reboot.
3. **Commit & Rollback:**
   - On the booted trial slot, `deploy.py` / operator audits the health plane
     and runs `v5update commit`, which clears `TRY`, removes `trial`, and raises
     `floor` to the new version.
   - `v5update rollback` (or automatic `v5trial` timeout) verifies the peer slot
     and flips `bootctrl` back to `peer` in one reboot — no `dd` and no
     `/data/v5/rollback/` 55 MB copy required.
4. **Backward compatibility during cutover:**
   - The final Stage 1 release (`alpha.42` or similar) ships both the old
     two-phase updater (to receive itself on slot A) and `v5slot` + `v5.update.v2`
     support so the cutover to Stage 3 happens cleanly over SSH without a
     serial drill.

---

## 5. Ordered PR and verification roadmap

Each PR has one concern, host tests first (`python3 tools/test/v5t.py` +
`make check`), and incremental device proof:

| Order | Branch / PR | Scope | Device proof |
|---|---|---|---|
| 1 | `docs/dual-v5-ab-architecture` (this PR) | [ADR-0050](../adr/0050-dual-v5-ab-slots.md), this design doc, and the 2026-12-02 reboot incident report | Read-only only (Preloader disassembly + pstore analysis) |
| 2 | `feat/ab-phase1-prep` | Decouple `/vendor/etc/md` (`/data/v5/firmware/vendor-md.sq` + `v5modem-up.sh` loop mount); slot-aware `S98v5boot` & `v5modem-up.sh`; `system.slot` / `system.fallback_from` facts; `v5slot` CLI; host tests | Stage 1 prep image on slot A (`v5update` chain), verify `/vendor/etc/md` served from `vendor-md.sq` with `p39` unmounted |
| 3 | `feat/ab-phase1-dts-and-cutover` | DTS `root=/dev/mmcblk0p26 -> root=/dev/mmcblk0p24` (`g26`); archive stock `p38`/`p39` off-device; update `AGENTS.md` / `flash-state.tsv` / devkit gates; populate Golden V5 on slot B | Boot `g26` on slot A (`root=p26`), write Golden V5 to `p38`/`p39` via `v5slot`, switch to slot B (`root=p39`), verify full V5 + SSH switch back to slot A |
| 4 | `feat/serial-free-p0-trial-and-wdog` | `v5trial` commit-or-rollback timer + boot-stage `/dev/watchdog` + runtime multi-signal feeder + panic budget | Drill uncommitted slot switch (auto-rollback) + early-hang watchdog reset |
| 5 | `feat/serial-free-p0-net-and-usb` | `v5netd` `eth0` runtime carrier self-heal + early `usb0` + `dropbear.svc` supervision | Drill `kill -9 dropbear`, `usb0` SSH with `eth0` down, simulated carrier drop |
| 6 | `feat/serial-free-p1-resilience` | `/data` fallback immunity + safe `e2fsck -p` + early Reset/WPS physical keys + 5-boot log rotation | Host fault-injection tests + physical key probe |
| 7 | `feat/ab-phase2-symmetric-ota` | `v5.update.v2` symmetric A/B `v5update` + `deploy.py` SSH-only A/B flow; retire `boot-update.img` | End-to-end A->B and B->A signed deploys + instant rollback |
