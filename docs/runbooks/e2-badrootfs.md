# E2 Bad-Rootfs Injection Drill

> **Night window only.** This drill deliberately makes p26 unbootable. The
> operator must be at the device, the serial console must be captured, and a
> p26 backup must already exist. It never writes p39 or bootctrl directly.

## 1. Purpose

Close P0 exception E2: prove that a corrupt p26 does not silently produce a
false boot, that bootctrl is not cleared by a failed boot, and that the LK raw
shell can restore p26 to the baseline hash.

## 2. Preconditions

- Night window open; operator present; device lock held.
- Raw serial log running; COM6 at 921600 8N1; ring mtime fresh.
- Device on the **V5 A slot** with the update chain current
  (`v5update status`: `pending=none`). The 2026-11-08 text said "V4 A slot";
  the box has run V5 on slot A since the P1 bring-up, and the drill is about
  p26 and LK, not the vendor slot.
- A p26 backup exists and its hash equals the current p26 hash. The
  2026-11-08 file `rootfs_a.pre-p0.2.20261108.bin` is gone (recovery hygiene,
  2026-11-21); the current lever is the chain's rollback pair
  `/data/v5/rollback/{p25,p26}.bin`, written by the last apply, so record its
  hashes and use that pair for the restore. Measured 2026-11-22: p26 partition
  `8e546b72...`, pair written 2026-11-21 17:26 (see
  (local workstation capture)).
- p39 baseline hash recorded: `f07559293a0d208c143ff0b3d418795b0ddc158ada13998c79479ad0feaa93e2`.
- `/data` free space >= p26 size + 256 MiB.
- Abort rule acknowledged: any hash mismatch, gate failure, p39 change, or
  console deafness stops the drill.

Read-only preflight:

```sh
sha256sum /dev/mmcblk0p26 /data/v5/rollback/p26.bin
sha256sum /dev/mmcblk0p39
dd if=/dev/mmcblk0p1 bs=1 skip=2060 count=10 | hexdump -C
df -h /data/
```

## 3. Injection

The helper only accepts p26 and never changes bootctrl.

1. Trap LK and verify the p26 hash from the raw shell:

   ```bash
   python tools/devkit/lk_rootfs.py --action verify \
     --expect-sha256 ba6da0b4f43dd1919240b83def2b833b24417d7e5640c410eb93b9a6e69b0c5b \
     --yes
   ```

2. With the raw shell still alive, inject 1 MiB of zeros at the start of p26:

   ```bash
   python tools/devkit/lk_rootfs.py --action corrupt --resume --yes
   ```

3. Leave the raw shell with a power cycle. Capture the serial log. The kernel
   must fail to mount/execute p26; LK may increment TRY_A. The A slot must not
   present a working V4 userspace.

4. After the failure, power-cycle again and trap LK. Read bootctrl and p39
   from the raw shell. Do not clear TRY_A yet.

## 4. Restore

```bash
python tools/devkit/lk_rootfs.py --action restore --resume \
  --expect-sha256 ba6da0b4f43dd1919240b83def2b833b24417d7e5640c410eb93b9a6e69b0c5b \
  --yes
python tools/devkit/lk_rootfs.py --action gate --resume --yes
```

The restore command mounts p46, writes the backup to p26, and verifies the
p26 hash. The gate command mounts p26 read-only and runs the four-fold gate.

Only after the gate is all PASS:

```bash
python tools/devkit/lk_bootctrl.py --slot a --resume --yes
```

This writes the 10-byte A bootctrl block and reboots. Then verify:

```bash
python tools/devkit/lk_bootctrl.py --slot a --verify --resume --yes
```

## 5. Pass criteria

| Item | Criterion |
|---|---|
| Bad p26 | A slot does not reach a working userspace |
| p39 | unchanged before/after every step |
| bootctrl after failure | not cleared as if boot succeeded; TRY_A increment is expected |
| p26 restore | SHA-256 equals `ba6da0b4...e69b0c5b` |
| four-fold gate after restore | all five checks PASS |
| final state | A slot boots V4; SSH/HTTP reachable |
| evidence | raw serial, p26/p39 hashes, bootctrl readback, gate output |

## 6. Abort and escalation

- If p39 hash changes: stop all writes, preserve the console, open an incident.
- If the console is deaf: do not blind-flash; check LAN first, then recover the
  console with the operator.
- If the p26 restore hash does not match: do not clear bootctrl and do not
  reboot; keep the raw shell open.
- If both slots are unbootable: full-disk restore is a separate disaster
  exception, not part of this drill. See [ADR-0003](../adr/0003-p39-disaster-restore.md).

## 7. Evidence

Store under `_local/evidence/e2-YYYYMMDD/`:

```text
serial.raw
hashes.before.txt
hashes.after.txt
bootctrl.before.txt
bootctrl.after.txt
gate.txt
restore.txt
notes.md
```

The drill is not complete until the p26 baseline is restored and the device is
back on the A slot.

## 8. Result - 2026-11-08

**PASS.** The drill was executed with the operator present.

| Step | Observed |
|---|---|
| Injection | p26 `ba6da0b4...e69b0c5b` -> `6da44f70...0c5101b4` |
| Bad boot | `Kernel panic - not syncing: VFS: Unable to mount root fs on unknown-block(179,26)` |
| Filesystems tried | `ext3`, `ext2`, `ext4`, `squashfs`, `vfat`; none mounted |
| Userspace | V4 SSH/HTTP did not come up |
| p39 | `f0755929...0feaa93e2`, unchanged |
| bootctrl after repeated panic reboots | `0e 00 01 00 00 0f 00 01 00 00` (LK fell back to B, not a success clear) |
| p26 restore | `ba6da0b4...e69b0c5b` |
| Four-fold gate | rcs / toor-passwd / toor-shadow / S98 / S99-absent all PASS |
| Final bootctrl | `0f 00 01 00 00 0e 00 01 00 00` |
| Final slot | A; V4 SSH and HTTP up |

### Findings

1. A corrupt p26 **panics the kernel**, it does not fail into a nice recovery
   prompt. With `panic=10`, the board rebooted repeatedly until LK selected B.
   The B fallback is the real recovery path; p39 remained untouched.
2. The first automated restore attempt exposed two helper bugs:
   `[ -d ... ] && echo DATA_OK` matched the command echo, and a later tmpfs
   mount over `/mnt` wiped the p26/p39 nodes. The final restore used the
   verified `/mnt/data` backup and direct `dd`; `lk_rootfs` was corrected.
3. `lk_bootctrl` readback was sensitive to stale serial output; the helper now
   clears the input buffer before the p1 read. The final A restore used the
   explicit write/readback path.

Evidence: (local workstation capture) (raw serial, preflight, p39/p26
hashes, gate, bootctrl write, final state).

### Since then

The drill has not been re-run. The 2026-11-22 read-only preflight is in
(local workstation capture): p39 still matches the baseline,
bootctrl still reads slot A / `TRY_A=0`, the chain is current on
`5.0.0-alpha.36.dev.7`, and the precondition above was corrected to the
chain's rollback pair after the 2026-11-08 backup file was retired. The drill
still needs the operator at the device: it ends with a power cycle.
