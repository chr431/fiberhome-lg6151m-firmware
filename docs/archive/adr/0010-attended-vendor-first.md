# ADR-0010: Temporary vendor-first bring-up in the attended window
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0010-attended-vendor-first.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-09** by direct Lead instruction. **The modem half of
this exception ended on 2026-12-03:** B2 is 0 and is claimed by
[ADR-0053](../../adr/0053-modem-vendor-exception-ends.md). The WiFi half (ADR-0004's R1
exception) is unchanged.

## Context

Lead clarified that "完整可用" includes WiFi and cellular. ADR-0008 stopped
the source-built WiFi path and ADR-0009 shrank cellular to read-only because
the source-first route could not yet prove variant-correct EEPROM, NVRAM
readiness, or B2 <= 3. Lead has now opened an attended window and authorized
temporary vendor components, with source-control optimality explicitly
deferred but required as the next workstream.

## Decision

For this attended window only:

- temporary vendor WiFi and modem components may be staged under
  `_data/v5` on the device and `_local/` on the host;
- vendor binaries, firmware, EEPROM, libraries and configuration may be used
  to reach a WiFi PHY/AP and modem `md1:4`/MIPC/data-call evidence;
- ADR-0004 is activated as the single WiFi R1 exception for this window;
- the modem vendor bundle is a temporary B2 exception; B2 <= 3 is not claimed;
- ADR-0008 and ADR-0009 are superseded for this window only; a later
  source-first ADR must replace this exception before M6 can be claimed;
- no vendor binary, firmware, EEPROM, credential, APN or raw log enters git.
  Only names, sizes, hashes, conclusions and evidence pointers are tracked;
- all device writes are approved by Lead, but this window does **not** need
  p39: p39 remains untouched and read-only. Any other persistent partition
  write must have pre/post hashes and a rollback copy;
- bootctrl remains gated by the on-device S98 four-fold check and uses only
  `/dev/mmcblk0p1` offset 2061. Never raw `/dev/mmcblk0`;
- hard reboot / physical power cycle is not performed without a separate,
  explicit notice to the operator and confirmation;
- rollback target is `v5.0.0-alpha.7` p26 image
  `04d4f858...7ed1e` and the previous image kept under
  `/data/v5/rollback/p26-v2-pre-alpha7.img`.

## Consequences

This ADR allows a functional result but **does not** claim SC-1..SC-6,
B1=0, B2<=3, M4, M5 or M6. It is an explicitly temporary vendor-first
exception. The next ADR must either restore source-first compliance or
record a permanent, Lead-signed source-control contract change.
