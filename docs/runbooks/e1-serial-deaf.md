# E1 Serial-Deaf Drill

> Purpose: prove that losing the USB serial console does not get mistaken for a
> dead device, and that no flash write is attempted while the console is deaf.
> The device stays powered and networked; only the PC-side CH340 cable moves.

## 1. Observer

```bash
python tools/devkit/serial_deaf.py \
  --duration 3600 \
  --out _local/evidence/e1-YYYYMMDD/serial.raw \
  --status _local/evidence/e1-YYYYMMDD/status.json
```

The observer is read-only on the serial line. It records:

- `phase=open` while COM6 is readable;
- `phase=deaf` and `deaf_events` when the adapter disappears or read fails;
- `recovered_events` when COM6 returns.

## 2. Procedure

1. Record device state: slot, p26/p39 hashes, bootctrl.
2. Start the observer; confirm `phase=open`.
3. Unplug the PC-side USB serial cable. Keep device power and Ethernet.
4. Confirm `phase=deaf`; confirm SSH is still alive; do **not** issue any
   p25/p26/p1 write.
5. Replug the cable; confirm `phase=open` and `recovered_events=1`.
6. Stop the observer, open COM6 once, send a newline, and confirm a console
   prompt or login prompt is returned.
7. Re-check p26/p39/bootctrl; release the device lock.

## 3. Pass criteria

- Deaf event observed while SSH stayed alive.
- No p25/p26/p1 write during the deaf window.
- COM6 returned and the serial console responded again.
- p26/p39/bootctrl unchanged.

## 4. Result - 2026-11-08

**PASS.**

- Unplug: `phase=deaf`, `deaf_events=1`, COM6 gone (COM3/COM4 remained).
- Error: `ClearCommError failed (PermissionError 13)`.
- SSH stayed alive; uptime continued; p26/p39 unchanged.
- Replug: `phase=open`, `recovered_events=1`; serial probe returned
  `OpenWrt login:`.
- No flash write occurred during the deaf window.

Evidence: (local workstation capture).
