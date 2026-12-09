# ADR-0008: Stop the source-built MT7992 path for alpha.7

Status: **superseded by [ADR-0010](../../adr/0010-attended-vendor-first.md) for the attended vendor-first window; originally accepted 2026-11-09 (Lead-signed P4.7 exception)**.

## Context

The P4 probe solved firmware naming (_23 family) and loads all blobs in about
440 ms. Wiphy registration still fails with `-EINVAL` from
`wiphy_verify_iface_combinations`: the interface limits include ADHOC
while the global combination declares `beacon_int_min_gcd=100`. The EEPROM
path also fell back to a default bin, so board calibration state is unknown.
No `phy`, AP, client, WPA2/WPA3, 20-client, throughput or 24 h evidence
exists.

## Decision

For alpha.7 the mt76/MT7992 source path is **STOPPED**, not silently degraded:
- do not activate the vendor WiFi R1 bundle (it is not the default and would
  require a separate written exception and M6 source-control statement);
- do not retry the probe until a read-only efuse/EEPROM readback establishes
  the variant and calibration provenance;
- E13 iface-table correction remains a host-only dry-run input; a module-only
  rebuild, signed p25 image and attended cold-boot window are prerequisites;
- capability matrix records every unavailable feature and the exception.

## Consequences

M4/G2 are not passed. WiFi is explicitly unavailable in this release. The
retry decision belongs to a later attended window with an operator.
