# ADR-0068: V6 Lead rulings on stock round-trip, portal uplink permissions, and native OpenWrt scope

Status: **accepted 2026-12-12**

## Context

ADRs [0061](0061-v6-update-chain.md), [0062](0062-platform-layer-and-naming.md),
[0064](0064-v6-security-baseline.md), [0066](0066-base-tree-pin-and-declarative-overlay.md),
and [0067](0067-v6-uplink-auth-contract.md), together with
[V6_PARITY_MATRIX.md](../reference/V6_PARITY_MATRIX.md), left six scope and
policy points open for Lead decision after the V5 `5.0.1` release:

1. Whether V6 carries a direct V6-to-stock return path in its own right or
   requires stepping through V5 first.
2. Whether OpenWrt-native replacements for V5 service-plane mechanisms (such as
   `logd`, `procd` respawn, and `netifd` route-metric failover) require new V6
   ADRs up front.
3. Whether the V6 uplink authentication contract (`v3`) should permit broader
   helper capabilities (including session-only / captive-portal handling) to
   support future WiFi bridging.
4. Whether the pinned `openwrt-mt6990` base tree requires a legal review and a
   clean public mirror with proprietary signing material removed.
5. Whether the proposed naming table in ADR-0062 decision 6 is approved.
6. What HSTS `max-age` value forced HTTPS mode uses in ADR-0064 decision 3.

**Ruled by the Lead on 2026-12-12:** all six points are settled as recorded in
the Decision below.

## Decision

1. **Direct bidirectional V6 <-> stock round-trip (`stocktrip`).**
   V6 implements direct bidirectional switching between V6 and stock firmware,
   functionally aligned with V5's `v5trip` ([ADR-0051](0051-stock-v5-round-trip.md))
   and taking the `stocktrip` tool name proposed in
   [ADR-0062](0062-platform-layer-and-naming.md) decision 6. This amends
   [ADR-0061](0061-v6-update-chain.md) decision 11: V6-to-stock is not deferred
   to a V5 intermediate hop.

2. **OpenWrt-native replacements need no new ADRs unless they prove insufficient.**
   Capabilities owned by standard OpenWrt mechanisms (`logd`/`logread` for
   logging, `procd` respawn for supervision, `netifd` route metrics for basic
   multi-WAN failover) are accepted as-is without writing V6-specific ADRs. A
   new ADR is opened only if operational testing shows the native mechanism is
   insufficient (for example, if `netifd` metric failover proves inadequate and
   active probing is required).

3. **Broader uplink `v3` permissions for WiFi bridging and captive-portal auth.**
   The [ADR-0067](0067-v6-uplink-auth-contract.md) `v3` contract permits
   broader helper permissions and a session-only / captive-portal profile so
   future WiFi bridging and web-portal authentication workflows can be built on
   top of it. The exact capability boundary and safety invariants are specified
   in `docs/reference/uplink-contract.md` when that contract document lands.

4. **Clean public base-tree mirror and legal review (closed 2026-12-13).**
   Superseded by pinning official `openwrt/openwrt` (`openwrt-upstream` @
   `8ecfbbe00290` in `sources.lock`) and hosting only the clean GPL-2.0 MT6990
   target overlay in-repo under `openwrt/target/mt6990/` (per
   [ADR-0066](0066-base-tree-pin-and-declarative-overlay.md) 2026-12-13
   amendment). No third-party fork mirror is needed or redistributed.

5. **ADR-0062 naming table approved.**
   The proposed naming table in [ADR-0062](0062-platform-layer-and-naming.md)
   decision 6 (`LG_`/`lg_`, `lg6151m-*`, `lgt`, `repocheck`, `stocktrip`) is
   accepted as the authoritative mapping for the two-phase rename.

6. **HSTS `max-age` confirmed at `600` seconds.**
   The proposed `600`-second HSTS `max-age` in
   [ADR-0064](0064-v6-security-baseline.md) decision 3 is accepted for forced
   HTTPS mode.

## Consequences

- `tools/devkit/` will port/extend `v5trip` to `stocktrip` for direct V6 <->
  stock round-trips as part of the V6 devkit and second-phase rename.
- No speculative ADRs are written for V6 logging, health, or multi-WAN probing
  unless device testing exposes concrete gaps.
- `docs/reference/uplink-contract.md` and `v5-uplink-authd` (`dot1x-md5-authd`)
  can accommodate session-only and portal-style uplink authentication without
  an artificial L2-only restriction.
- A legal review and clean mirror task is tracked on the V6 release path.

## Alternatives

- **Defer V6-to-stock return to a V5 hop (original ADR-0061 decision 11).**
  Overruled by the Lead so V6 users can return directly to stock without
  re-flashing V5 first.
- **Write upfront V6 ADRs for log/health/multi-WAN parity before testing
  OpenWrt defaults.** Overruled by the Lead to avoid premature abstraction over
  working OpenWrt primitives.
