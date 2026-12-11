# Night Window Checklist (P0.1b + P0.2)
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/runbooks/night-window.md`; see [what `docs/archive/` means](../README.md).

> Trigger: the operator says the device is unattended and the night window is open. Until then, P0 remains read-only.

## 1. Open

- [ ] Operator present; device lock held.
- [ ] Raw serial logger running; COM6 responds; ring mtime is fresh.
- [ ] Device reachable on the known V4 A slot; `bootslot=a`.
- [ ] p1 bootctrl recorded: `0f 00 01 00 00 0e 00 01 00 00` expected.
- [ ] p25/p26/p39 SHA-256 recorded; p39 must equal the baseline.
- [ ] `/data` free space >= p26 size + 256 MiB.
- [ ] Rollback image and p26 backup path ready.
- [ ] Abort rule acknowledged: any gate failure, hash change, or console deafness stops writes.

## 2. Order

1. **P0.2 recovery drill** - [recovery.md](../../runbooks/recovery.md). Highest risk; do first.
2. **P0.1b performance baseline** - [performance-baseline.md](../../runbooks/performance-baseline.md). Only after the device is back on the known V4 A slot.
3. Archive evidence and update P0 status (pre-beta archive).

## 3. Abort

Stop immediately if:

- p39 hash differs from baseline;
- four-fold mount gate fails;
- bootctrl readback is not the expected shape;
- console is deaf or device state is unknown;
- a write would touch p39 or raw `/dev/mmcblk0` offset 2061.

## 4. Evidence

```text
_local/evidence/p0-night-YYYYMMDD/
  serial.raw
  bootctrl.before.txt
  bootctrl.after.txt
  hashes.before.txt
  hashes.after.txt
  mount-gate.txt
  recovery-notes.md
  perf/
```

## 5. Close

- [ ] p39 hash re-checked and equal to baseline.
- [ ] bootctrl and slot state recorded.
- [ ] Device is on the known V4 A slot, or the exact recovery state is documented.
- [ ] Device lock released.
- [ ] P0 status updated with pass/fail and evidence pointers.
