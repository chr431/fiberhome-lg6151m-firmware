# ADR-0007: One kernel writer with declarative network renderers
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0007-network-single-writer.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-09** (Lead).

## Context

[Architecture](../../architecture.md) names `v5netd` as the network owner;
the skeleton also ships `v5nft`, `v5dhcp` and `v5wan`.
The roadmap M3 gate requires all network writes to come from one path.

## Decision

`v5netd` is the only component allowed to call rtnetlink or write kernel
network state. `v5nft`, `v5dhcp` and `v5wan` are pure
renderers/ planners: they emit declarative JSON plans and never open netlink
or shell out. A future `v5webd` reads state and submits plans through the
service API; it never executes `ip`, `nft` or `uci`.

The uplink socket (`uplink.conf`, `AUTHD_CMD`, `uplink_*`,
`plugins.js`) is frozen as an external plugin contract; no private
client code or credential enters this repository. TTL and MAC rewriting are
represented only in the nft declarative model until a device test proves the
rules.

## Consequences

> **Note (2026-11-21, ADR-0035):** the "one kernel writer" sentence above is
> the rtnetlink half of a rule ADR-0031 had already extended by object type
> and ADR-0035 now states as one-applier-per-kernel-subsystem with a lock, a
> governance gate and a phased landing. This ADR stays as the historical
> statement; the renderer half ("they emit declarative JSON plans and never
> open netlink") was right all along.

nftables/dnsmasq source packaging, real two-WAN failover, NAT throughput,
24 h R3 and DSA cold-boot verification remain exceptions for this alpha.
No M3 full-function claim is made.
