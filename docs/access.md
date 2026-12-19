# Access to a V6 development device

> **Status: V6 pointer.** This page used to carry the V5 serial, SSH, depot and
> ADB contract. `main` builds V6; V5's complete access contract is frozen on
> `release/5.0` and retained in git history. Do not apply V5 service names or
> `/data/v5` defaults to a V6 image.

For V6, the device-access boundary is [ADR-0064](adr/0064-v6-security-baseline.md)
and the operating procedures are [dev-loop.md](runbooks/dev-loop.md),
[v6-drill.md](runbooks/v6-drill.md), [drill.md](runbooks/drill.md), and
[vendor-slot-operations.md](runbooks/vendor-slot-operations.md). The
production interface is `wwan0` or the image's wired LAN, managed by OpenWrt
`netifd`; first-boot operator keys may be imported from
`/data/v5/etc/authorized_keys` only through the registered interop row in
[interop-surface.tsv](../openwrt/interop-surface.tsv).

## V6 non-negotiables

1. Read [AGENTS.md](../AGENTS.md) and the linked runbook before the first
   device write. Active rootfs, B0 and the raw eMMC device are never written
   by routine development.
2. Dashboard and control-plane operations use the OpenWrt V6 services and
   `/run/lg6151m`; daemon state and logs use `lg_sink`, not legacy sockets.
3. Slot status, trial boot and rollback use `lg6151m-slot` and
   `lg6151m-upgrade`; the signed V6 bundle is described by
   [ADR-0061](adr/0061-v6-update-chain.md).
4. Evidence stays in `_local/evidence/`; sanitised conclusions and reproducible
   commands belong in the owning doc. No credential or private key enters git.

This pointer intentionally contains no copied V5 credentials, paths or commands.
Fetch `release/5.0` (or git history) when the task is explicitly V5 recovery or
stock-round-trip work.
