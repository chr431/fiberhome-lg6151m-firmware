# LK Bootctrl Tool

> **Dual-V5 context ([ADR-0050](../adr/0050-dual-v5-ab-slots.md)):** For normal
> runtime slot switching on a booted V5 box, use [`v5slot`](../../rootfs/usr/sbin/v5slot)
> (`v5slot switch a|b` / `v5update`) over SSH. `tools/devkit/lk_bootctrl.py` is
> retained for LK raw-shell recovery when neither slot boots cleanly over SSH.
> It writes only `p1` offset `2060..2069` and refuses raw `/dev/mmcblk0` and `p39`.

## 1. Why

The P0.2 drill needed three ad-hoc serial scripts. The reusable tool captures the proven sequence and the raw-shell traps:

- LK Ctrl-C trap;
- `kcmdline append init=/bin/sh`;
- `repeat 2000 heap alloc 65536`;
- raw shell with no `/dev/null`;
- p1 node creation;
- exact 10-byte write and readback;
- no reboot on mismatch.

## 2. Safety invariants

- Default is **dry-run**; a write needs `--yes`.
- `--slot a` writes `0f 00 01 00 00 0e 00 01 00 00`.
- `--slot b` writes `00 00 01 00 00 0e 00 01 00 00` (A priority 0, B 14).
- The tool refuses raw `/dev/mmcblk0` and p39 writes.
- A readback mismatch stops before reboot.
- The tool does not log in to Linux and holds no credentials.
- A slot-A write is refused unless each of p25 and p26 has a newest
  `_local/flash-state.tsv` row carrying an md5 over N bytes,
  and the partition hashes to it on the device. The ledger is chronological:
  the older rows that carry a sha256-16 prefix instead (2026-11-19 to
  11-22) are named and not used, and a newest row without an md5 leaves its
  partition without an expectation, so the write is refused rather than
  checked against an older image (fixed 2026-11-30; until then the tool
  stopped at the first such row).

## 3. Usage

Dry-run:

```bash
python tools/devkit/lk_bootctrl.py --slot a
```

Full restore to A (power-cycle when prompted):

```bash
python tools/devkit/lk_bootctrl.py --slot a --yes
```

Verify from a live raw shell (no trap):

```bash
python tools/devkit/lk_bootctrl.py --verify --resume --yes
```

Select B for a drill, then restore A:

```bash
python tools/devkit/lk_bootctrl.py --slot b --yes
python tools/devkit/lk_bootctrl.py --slot a --yes
```

Self-test (no device):

```bash
python tools/devkit/lk_bootctrl.py --selftest
```

## 4. Raw-shell traps encoded in the tool

- No `2>/dev/null`: raw rootfs has no `/dev/null`.
- Mount `/proc` first, then silence printk.
- If `/dev/mmcblk0p1` is absent, mount tmpfs on `/mnt` and `mknod /mnt/p1 b 179 1`.
- Use `sync` before reboot.
- Readback with `dd ... | hexdump -C`; parse the 10 bytes, not the line text.

## 5. P0.2 evidence

The drill proved:

- B slot boots with only bootctrl changed; p39 hash unchanged.
- p26 backup/restore hash matches; four-fold mount gate passes.
- A slot returns with `0f 00 01 00 00 0e 00 01 00 00`.
- The first ad-hoc readback failed because it used `2>/dev/null` in raw shell; the corrected readback passed. The reusable tool encodes the correction.

## 6. Status

Unit tests: 7 LK-specific tests plus the governance suite. `--selftest` passes.

The tool has not yet been used as the sole writer in a live drill; it is experimental. After one independent night drill with this exact tool, promote it to active and update `TOOLS.tsv`.
