# ADR-0012: Source-built WiFi and modem implementation boundary

Status: **accepted 2026-11-09**

> V6 applicability: revised for V6 by ADR-0060 - the WiFi boundary becomes the OpenWrt base's hostapd/mac80211 (decision 3), while the modem stack carries over as a feed (decision 2).

## Context

ADR-0010 authorized a temporary attended vendor-first bring-up window.
ADR-0011 requires the observed vendor behavior to be converted into reusable,
source-controlled V5 work. WiFi reached a live AP with a source-built 6.18.44
`mt7996e` module and vendor `hostapd`; cellular did not reach `md1:4` or
a data call. The modem interface, NVRAM readiness contract, CCCI ioctl order
and MIPC data-call schema were recovered as evidence. User direction now asks
to continue source-built WiFi/Modem research and development without new
hard-reboot requests.

## Decision

V5 will advance source-first implementation with these boundaries:

1. **Tracked source, not vendor artifacts.** Kernel/module fixes, source
   package pins, build scripts, shims, protocol codecs, configuration stubs and
   tests are tracked. Vendor binaries, firmware, EEPROM/calibration blobs,
   libraries, credentials, APNs, PSKs, raw logs and runtime captures stay in
   ignored `_local/` or on the device. No such artifact enters git.
2. **WiFi.** The exact Linux 6.18.44 E13 correction is the two-line deletion
   of `.beacon_int_min_gcd = 100` from `if_comb_global` and
   `if_comb_global_7992` in the MT7996/MT7992 driver. ADHOC limits and the
   per-radio AP/MESH/STA-only combination remain unchanged. A reproducible,
   source-only build script applies the tracked patch to the pinned kernel
   source and builds the module stack. Source pins for `hostapd`,
   `dnsmasq` and `nftables` are hash-verified before being recorded in
   `sources.lock`.
3. **WiFi parity gap.** Upstream `hostapd` 2.12 does not implement the MTK
   MLO/EHT vendor-event contract observed in the vendor daemon. Source-built
   AP control is a replacement path, not a parity claim. Vendor-event support
   needs a separate decision and runtime evidence.
4. **Modem readiness.** A V5-owned readiness shim may represent the observed
   one-byte `/tmp/nvram_init` contract only after explicit configuration and
   successful checks of real NVRAM/protect data views, CCCI device presence,
   image-existence evidence and `ccci_rpcd_com` readiness. It must never
   fabricate readiness, perform a device write by default, bypass observed
   gates, or claim `md1:4`. The shim is host-testable and fail-closed.
5. **MIPC data call.** The recovered request msgid `0x0201`, inferred
   response msgid `0x0202`, TLV tags and response fields are implemented as a
   V5-owned codec with synthetic and redacted vectors only. Builders reject
   missing or oversized values, never log APN/username/password/SIM identity,
   and do not dial automatically. Live data-call use requires a later runtime
   capture and a separate acceptance record.
6. **Security and device gates.** CI remains read-only. p39 remains read-only.
   bootctrl remains constrained to `/dev/mmcblk0p1` offset 2061 with the
   on-device four-fold S98 gate. No new hard reboot or physical power-cycle
   request is made in this work. No p25/p26 flash or release tag is implied.
7. **Claim discipline.** This ADR authorizes source implementation and host
   tests. It does not declare B1=0, B2<=3, SC-1..SC-6, parity, M4, M5 or M6.
   Runtime validation, long-duration tests and permanent exception removal are
   separate gates.

## Consequences

The repository gains reproducible source-controlled WiFi and modem building
blocks and host regressions. The remaining vendor runtime dependencies stay
explicit. Cellular data plane and vendor WiFi MLO/EHT parity remain unresolved
until a later attended runtime window and an ADR cover them. All device and
release gates from ADR-0010 remain in force.

## Alternatives

- Reuse vendor binaries as the implementation: rejected because it does not
  satisfy source-first goals and would require permanent vendor exceptions.
- Fake `/tmp/nvram_init` or auto-dial a data call: rejected because it can
  reproduce the observed `md1:3 -> 5` MDEE and would expose credentials.
- Claim upstream hostapd has MLO/EHT parity: rejected because the vendor event
  contract is private and statically observed only.
