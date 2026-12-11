# ADR-0004: Vendor WiFi exception budget

Status: **draft 2026-11-08**

## Context

V5 defaults to mt76/mt7996e. If G2 cannot map the stock MT7992 firmware/EEPROM or cannot bring up a stable AP, the only fallback is the vendor WiFi stack. That stack is much larger than the B2 modem budget of three items.

## Proposed decision

- Vendor WiFi is one **R1 exception bundle**, not B2. It does not consume the B2 budget.
- At most one bundle; it must be listed in the R1 exception register and signed by the Lead.
- M6 must state that WiFi source is not controlled; it cannot claim full source control.
- Vendor WiFi is not the default and cannot be used to silently bypass B2.

## Status

Draft; only activated if G2 fails.
