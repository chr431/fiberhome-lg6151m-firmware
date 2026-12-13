# V6 Drill and Acceptance Runbook (DR-1 to DR-10)

## Scope

This runbook defines the V6 device acceptance drills (**DR-1** through **DR-10**)
and the asymmetric generation migration paths on `main`:

- **V5 -> V6**: serial `drill.py` only (one-way bootstrap into the inactive slot;
  no bridge OTA release exists per [ADR-0061](../adr/0061-v6-update-chain.md)).
- **V6 <-> Stock (RP0103)**: direct bidirectional switching via `stocktrip.py`
  without a V5 intermediate hop ([ADR-0068](../adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)),
  gated by mandatory full-slot backups.
- **V6 -> V6**: signed sysupgrade bundle via `deploy.py --v6 --sysupgrade ...`
  and `lg6151m-upgrade` ([ADR-0061](../adr/0061-v6-update-chain.md)).

## Preconditions

1. A V6 sysupgrade tarball (`sysupgrade.tar`) and matching `boot.img` / `rootfs`
   built cleanly from `main` via `openwrt/scripts/v6_build_fast.sh`
   ([openwrt/README.md](../../openwrt/README.md)).
2. Device lock acquired by `deploy.py` / `drill.py` / `stocktrip.py`
   ([access.md](../access.md)).
3. Pre-state captured: active slot, `bootctrl` (`p1[2060..2069]`), and partition
   SHA-256 prefixes recorded in `_local/flash-state.tsv`.
4. Any physical power-cycle or hard reboot is explicitly announced to the operator.

## Procedure

### Asymmetric migration commands

```bash
# V6 -> V6 OTA deploy + boot audit + commit
python3 tools/devkit/deploy.py --v6 --sysupgrade <path/to/sysupgrade.tar>

# V6 -> V6 OTA trial only (leave pending for rollback verification)
python3 tools/devkit/deploy.py --v6 --sysupgrade <path/to/sysupgrade.tar> --no-commit

# V5 -> V6 serial drill into inactive slot (requires UART console)
python3 tools/devkit/drill.py --boot <boot.img> --rootfs <rootfs.squashfs> --slot <a|b>

# V6 <-> Stock RP0103 round-trip (no serial required on healthy SSH)
python3 tools/devkit/stocktrip.py status
python3 tools/devkit/stocktrip.py to-stock --backup <dir>
```

### Drill acceptance matrix (DR-1 to DR-10)

| # | Drill | Method / Command | Pass criteria |
|---|---|---|---|
| **DR-1** | V6 -> V6 upgrade & commit | `deploy.py --v6 --sysupgrade <tar>` | Inactive slot written, 1 soft reboot, `boot_audit --v6` passes (`release.version`, `procd.lg6151m`, `lg6151m-upgrade status`, LEDs, LuCI), `TRY` cleared, floor updated |
| **DR-2** | Bad / uncommitted image trial rollback | `deploy.py --v6 --sysupgrade <tar> --no-commit` + wait 600 s (or `lg6151m-upgrade rollback`) | Box returns to original slot automatically on trial expiry or explicit rollback; original slot hashes unchanged |
| **DR-3** | Power loss during inactive-slot write | Cut controllable outlet mid-write to inactive slot, restore power | Box boots back into original active slot; original slot hashes unchanged |
| **DR-4** | Cross-slot config restore | Modify UCI config, run DR-1 upgrade, then run DR-2 rollback | `99-lg6151m-restore` restores bounded config onto new slot; rollback leaves old slot's config unpolluted |
| **DR-5** | Factory reset | Hold `RESET` key or trigger factory reset per [ADR-0043](../adr/0043-reset-key.md) | Box returns to first-boot state (HTTP 80, forced root password prompt, no stale SSH/operator keys) |
| **DR-6** | V5 -> V6 serial `drill.py` | `drill.py` from V5 host into inactive slot | V6 boots in target slot, `boot_audit --v6` passes, peer V5 slot hashes remain unchanged |
| **DR-7** | V6 -> V5 / stock return without serial | `stocktrip.py to-stock` (or `v5slot` switch to peer V5 slot) | Target firmware boots cleanly without UART; its own update chain remains functional |
| **DR-8** | 10 cold starts | 10 sequential power-off/on cycles via controllable outlet | 10/10 cold boots reach committed state with zero procd `lg6151m*` failures |
| **DR-9** | 30 fault injections | Controlled daemon kills / link drops per [reliability.md](../reference/reliability.md) | `procd` respawns within budget; no uncommanded reboot or slot corruption |
| **DR-10** | Long-run soak & throughput | 24 h stability (`soak_poll.py`), 20-client WiFi 24 h, modem 24 h, NAT throughput, 30-day soak | Aligns with [V6_PARITY_MATRIX.md](../reference/V6_PARITY_MATRIX.md) measurement rows (`2, 31, 32, 42, 43, 55, 69, 70, 71`) |

## Abort conditions

- Pre-state partition hashes disagree with `_local/flash-state.tsv`.
- Active slot rootfs or any B0 partition would be written.
- `bootctrl` readback fails to match the requested write.
- Any drill fails verification: stop, capture serial/SSH logs and `bootctrl` state,
  and do not proceed to the next drill until root-caused.

## Evidence

Store each drill session under `_local/evidence/<YYYY-MM-DD>-v6-drill/` with:

- `pre-state.txt` (`bootctrl`, `lg6151m-upgrade status`, `/proc/cmdline`, slot hashes)
- `deploy.log` / `drill.log` / `stocktrip.log`
- `boot-audit.json` (`boot_audit.py --v6 --json ...`)
- `post-state.txt` and `SHA256SUMS`

Promote sanitized conclusions and verified row updates into
[V6_PARITY_MATRIX.md](../reference/V6_PARITY_MATRIX.md) and
[checklist-state.tsv](../reference/checklist-state.tsv) (never commit `_local/`).
