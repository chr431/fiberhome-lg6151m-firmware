# Recovery Runbook: Dual-V5 A/B and Disaster Serial Fallback

> Since **2026-12-02 ([ADR-0050](../adr/0050-dual-v5-ab-slots.md))**, both slots
> (`A = p25/p26` and `B = p38/p39`) run symmetric V5 images with `v5trial`,
> `v5wdog`, early `S18usb` (`usb0` `169.254.9.1/16`), and early physical boot-key
> escapes. **Always try the serial-free paths (Sections 1–3) before touching
> `COM6` or power-cycling.**

## 1. Serial-free recovery paths (normal recovery)

| Scenario | Mechanism | Recovery Action |
|---|---|---|
| Uncommitted update breaks LAN/SSH (`soft brick`) | **`v5trial` 600 s monotonic timer** | Wait up to 10 minutes: `v5trial` automatically restores `bootctrl` to the peer slot and soft-reboots (or run `v5update rollback`). |
| Early boot hang, or three failed boots of a slot | **`mtk-wdt` + Preloader A/B fallback** | Preloader counts a slot's attempts in its `TRY` byte (1, 2, 3) and at the fourth attempt switches to the peer V5 slot (`system.fallback_from=<peer>`), leaving the slot's `TRY` at 4. A panic's record is kept under `/data/v5/crash/`; a reset by the dog leaves no pstore record - the trace is what `/data` holds (`boot.log`, `messages.log`). |
| Wired Ethernet (`eth0`) unreachable / DHCP lost | **OOB USB gadget (`usb0`, `S18usb`)** | Connect USB-C/A cable to host -> host binds `UsbNcm` (`169.254.x.x`) -> `ssh -i _local/keys/v5-agent-ed25519 root@169.254.9.1`. |
| Bad operator config on `/data` locks out access | **Physical Reset / WPS boot hold** | Hold **WPS key** (`>=5 s` at power-on, `S08v5reset`) to force switch to peer slot; hold **Reset key** (`>=5 s` at power-on) to wipe `/data/v5/etc` + `/data/v5/secrets` while keeping logs & slots intact. |
| Repairing a damaged inactive slot from live V5 | **`v5slot` CLI over SSH** | Inspect with `v5slot status --hashes`; restore inactive slot cleanly with `v5slot write-inactive --boot ... --rootfs ... --yes`. |

### 1.1 Drilling the early-boot net

The early-boot row is the boot-stage watchdog: `rcS` arms the dog at its top,
and a boot that hangs anywhere before the supervisor starts is reset about
31 s after the stage's 180 s budget ([health-plane](../archive/reference/health-plane.md)).
The rootfs is read-only, so a hang cannot be staged from outside the image;
`rcS` has one request it honours for exactly that drill. Under the device
lock, from SSH:

```sh
echo 3 > /data/v5/run/boot-hang     # the next 3 boots hang; 1..3
sync
reboot                              # a soft reboot is all it takes
```

What follows needs no hand and no console: each requested boot logs
`rcS: hanging on request` in `boot.log` (the line is synced before the
hang), spends one of the count (on `/data`, synced), and blocks for up to
five minutes; the dog resets it about 3.5 min in and Preloader counts the
attempt in the slot's `TRY` byte. A slot gets three attempts: `TRY` goes 1,
2, 3, and the fourth attempt boots the peer, with `system.fallback_from`
set and the slot's `TRY` left at 4. Drilled 2026-12-02: three hung boots of
about 228 s each, the fourth boot on the peer, 11.5 minutes from the
request to SSH ([the audit's follow-up](../investigations/ab-slot-serial-free-audit-2026-12-02.md)).
A slot whose own `TRY` already counts (an uncommitted trial) gets fewer.
From there:

```sh
v5slot status --hashes              # the fallback: TRY of the slot left
v5slot switch a --yes               # back, by a soft reboot (name the slot you left)
```

The request is bounded by construction: at most three boots, each ending
by itself if the dog does not reset it; and a boot that cannot prove the
peer slot is under its `TRY` limit (a fallback boot, a command line without
`bootslot=`, an unreadable bootctrl) drops the request instead, so the slot
Preloader falls back to always comes up. Both bounds were seen on the box
on 2026-12-02: asked for four on the earlier cap, the fourth boot was
already the peer's and logged `rcS: boot-hang dropped: the peer slot is at
its TRY limit or unknown; this boot must come up`. Remove the file to cancel
what is left of a request. The host test is
`tests/unit/test_rcs_boot_hang.py`.

A reset leaves nothing in pstore: `console-ramoops` records appear only
after a `kmsg_dump` - a panic or a soft reboot - so the trace of a boot the
dog reset is what `/data` held, and nothing from the kernel ring.

## 2. Verifying artifacts before any write (parity row 62)

Before writing any `p25/p26` or `p38/p39` partition in a recovery session:

1. **A signed bundle**: `python3 tools/build/update_bundle.py verify <bundle.v5u>`
   (from the repo, WSL) must print `verify ok` (checks ed25519 signature, member
   SHA-256 + sizes, and MTK `cert1` bytes).
2. **A bare image**: its SHA-256 must match a row in
   [VERSIONS.tsv](../../VERSIONS.tsv) or `_local/flash-state.tsv`.

## 3. Dual-slot inspection and live repair (SSH)

```sh
v5slot status --hashes
cat /proc/cmdline          # bootslot=a (root=p26) or bootslot=b (root=p39)
dd if=/dev/mmcblk0p1 bs=1 skip=2060 count=10 2>/dev/null | hexdump -C
```

Expected steady-state `bootctrl` bytes at `p1@2060..2069`:
- Slot A active, B standby: `0f 00 01 00 00 0e 00 01 00 00`
- Slot B active, A standby: `0e 00 01 00 00 0f 00 01 00 00`

Never write `/dev/mmcblk0` offset 2061 — always target `/dev/mmcblk0p1`.

## 4. Disaster serial LK recovery (`COM6`, when neither slot boots)

Only when both slots fail (for example Preloader halted with both `TRY_A >= 4`
and `TRY_B >= 4`) or an operator explicitly requires LK recovery:

1. Confirm device lock (`device_lock.py acquire`), raw serial logging (`COM6`,
   921600 8N1), and operator notice before any power cycle (power-cycle).
2. Use [`lk_flash.py`](../../tools/devkit/lk_flash.py) — it supports all four
   A/B OS partitions (`p25`/`p26` and `p38`/`p39`) while rejecting B0 and raw
   disk writes, enforces exact partition size on `p25`/`p38`, writes rootfs
   before boot, and verifies read-back SHA-256 before writing `--bootctrl a|b`:

```sh
# Restore Slot A from LK raw shell:
python tools/devkit/lk_flash.py --yes --reboot \
    --part p26=/data/v5/update/rootfs-<ver>.squashfs --sum p26=sha256:<hex> \
    --part p25=/data/v5/update/boot-g26.img --sum p25=sha256:<hex> \
    --bootctrl a COM6

# Or restore Slot B from LK raw shell:
python tools/devkit/lk_flash.py --yes --reboot \
    --part p39=/data/v5/update/rootfs-<ver>.squashfs --sum p39=sha256:<hex> \
    --part p38=/data/v5/update/boot-g26.img --sum p38=sha256:<hex> \
    --bootctrl b COM6
```

3. For `bootctrl`-only switching from LK raw shell (e.g. resetting `TRY` counters
   after fixing `/data`), use [`lk_bootctrl.py`](../../tools/devkit/lk_bootctrl.py)
   and check the four-fold gate ([`p26_gate.py`](../../tools/devkit/p26_gate.py)).
4. **Serial deafness:** stop writes immediately, check LAN/`usb0` SSH, and
   recover console via power-cycle or `--reset sysrq`.

## 5. Full-disk restore exception & archived stock vendor B baseline

- The V4 `mmcblk0.img.gz` full-disk restore writes across partitions and remains a
  last-resort disaster exception requiring written Lead authorization
  ([ADR-0003](../adr/0003-p39-disaster-restore.md)).
- The stock vendor Slot B baseline (`p38` `50a0cea5...`; `p39`'s squashfs
  extent `10bf6b6d...`, whose zero-padded partition is the baseline's
  `f0755929...`)
  was archived off-device on `2026-12-02` before dual-V5 cutover; if vendor
  forensics is ever needed, follow [vendor-slot-operations.md](vendor-slot-operations.md)
  via `v5slot write-inactive --allow-vendor-forensics`.
