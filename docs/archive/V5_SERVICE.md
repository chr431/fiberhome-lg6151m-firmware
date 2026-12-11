# V5 P2 Service Plane
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/V5_SERVICE.md`; see [what `docs/archive/` means](README.md).

**Conclusion:** alpha.7 ships one supervisor (`v5super`), one state
publisher (`v5state`), one log sink (`v5logd`), one health
observer (`v5health`), one config tool (`v5cfg`) and one CLI
(`v5ctl`). procd/ubus/hotplug are deferred.

## Start path

Exactly one start path is installed: the BusyBox `inittab` respawn of
`v5super`. The rc.d pair is an alternative, never both. All services
are described by `/etc/v5/services/*.svc`; a service without a manifest
is neither started nor judged.

## Contracts

| contract | source |
|---|---|
| state schema v1, atomic publish | `src/v5state` |
| JSON lines, important duplicate, producer spool, rotation, disk guard | `src/v5logd` ([logging](../reference/logging.md)) |
| L1 exact-argv judgment; L2 state; L3 sockets/disk | `src/v5health` |
| bounded backoff, SIGHUP reload, PDEATHSIG | `src/v5super` |
| versioned atomic config, backup/restore | `src/v5cfg` |
| status/restart/logs/config/diag | `src/v5ctl` |

## Judgment discipline

The judged set is the full /proc process set, matched by exact argv tokens.
The observer and its ancestors are normally excluded. For its own required
manifest, `v5health` attests itself as exactly one instance; this
prevents the 2026-11-09 self-restart loop without weakening duplicate
detection. `pgrep -f` is never a decision primitive.

## Verification and exceptions

Host regressions cover manifests, parser limits, exact argv, state publish,
supervised respawn/reload, health detect, ledger/budget, log guard/rotation,
config restore, CLI and observer attestation. Device-side 10 injections,
render p99, procd spike and 30-day Soak remain alpha.7 exceptions.
