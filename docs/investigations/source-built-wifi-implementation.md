# Source-built WiFi implementation status and remaining runtime gaps

## Conclusion

The source-controlled WiFi building blocks are now tracked: the Linux 6.18.44
MT7996/MT7992 E13 two-line correction, a fail-closed host module build driver,
and SHA-256-verified upstream source pins for hostapd, dnsmasq and nftables.
This is a reproducible source path, not a claim that the packages were built,
flown, or accepted as runtime replacements. ADR-0012 remains the governing
boundary: [ADR-0012](../adr/0012-source-built-implementation-boundary.md).

## Scope and method

- The exact E13 text patch is
  [0001-mt76-mt7996-drop-global-beacon-gcd.patch](../../patches/kernel/0001-mt76-mt7996-drop-global-beacon-gcd.patch).
  It removes only `.beacon_int_min_gcd = 100` from `if_comb_global` and
  `if_comb_global_7992`, preserves `BIT(NL80211_IFTYPE_ADHOC)` and the
  per-radio AP/MESH/STA-only `if_comb` assignment.
- The host build driver is
  [wifi_module_build.py](../../tools/build/wifi_module_build.py). It reads the
  Linux 6.18.44 SHA-256 from `sources.lock`, supports an optional archive hash
  check, requires a fresh disposable source root, applies the tracked patch to
  a source copy, and invokes kernel `M=drivers/net/wireless/mediatek/mt76
  modules` with configurable `ARCH`, `CROSS_COMPILE` and `JOBS`. Output is
  confined to ignored `_local/`. `--check`, `--dry-run`, `--help` and
  `--selftest` perform no kernel build and no device operation.
- Upstream source pins are recorded once in `sources.lock`. Their package
  status is recorded once in `packages/package-baseline.tsv` as
  `pinned-source`: none is marked built, packaged, or flown. Official release
  references are [w1.fi releases](https://w1.fi/releases/?C=M;O=D),
  [dnsmasq changelog](https://thekelleys.org.uk/dnsmasq/CHANGELOG) and
  [nftables downloads](https://www.netfilter.org/projects/nftables/downloads.html).
- Host regressions are in [test_source_wifi.py](../../tests/unit/test_source_wifi.py)
  and run through `mingw32-make PYTHON=python check` on Windows. The tests
  validate patch shape, idempotence, tool help/check/dry-run behavior, source
  hash helper behavior, and `sources.lock` row syntax without Linux, kernel
  build tools, network access, or device access.

## Verified status

| Building block | Status | Evidence |
|---|---|---|
| Linux 6.18.44 E13 patch | tracked; shape host-tested | patch header and unit tests |
| mt76/mt7996e module build driver | host-checked; real cross-build not run by `make check` | `--help`, `--check`, `--dry-run`, `--selftest` |
| hostapd 2.12, dnsmasq 2.93, nftables 1.1.7 pins | SHA-256 verified; `hostapd` 2.12 built from the pin and beaconing on hardware (2.4 GHz WPA2, 5 GHz 80 MHz WPA2 and WPA3-SAE), dnsmasq and nftables not built | `sources.lock`, `packages/package-baseline.tsv`, [p4-wifi E14](p4-wifi.md) |
| Vendor firmware, EEPROM/efuse, credentials, raw logs | not copied into git | repository boundary and hygiene check |

## Host build recipe (validated 2026-11-10)

`hostapd` 2.12 built to a static aarch64 binary against the pinned sources
only: libnl 3.7.0 and OpenSSL 3.0.16 cross-built with
`aarch64-linux-musl`, then `hostapd` with `CONFIG_DRIVER_NL80211`,
`CONFIG_LIBNL32`, `CONFIG_TLS=openssl`, `CONFIG_SAE` and
`CONFIG_IEEE80211N/AC/AX/BE`. The result is a 5,248,752 B static-pie binary
that runs on the device with no library staging. The AP beacons on 2.4 GHz ch6
(WPA2, 802.11ax) and 5 GHz ch36 at 80 MHz (WPA2 and WPA3-SAE), verified with an
external receiver; client association and throughput remain untested
([p4-wifi E14](p4-wifi.md)). The recipe is not yet a tracked build script.

## Explicit gaps

1. **Vendor MLO/EHT event parity.** Upstream hostapd source does not establish
   the MTK vendor nl80211 event contract observed in the vendor daemon. Pending
   upstream EHT/AP MLD work is not parity evidence. A source-equivalent event
   contract and a separate ADR/runtime decision are still required. The
   upstream LED discussion is
   [a separate mt76 single-wiphy MLO fix](https://lore.kernel.org/all/20260628095313.7790-1-petr.wozniak@gmail.com/T/);
   it is not implemented here.
2. **Live efuse/EEPROM identity.** The exact board calibration variant,
   `var.type`/`var.fem`, and default-bin choice must be read from the live
   hardware. Vendor marketing filenames and the extracted rootfs are not
   authoritative mapping evidence.
3. **LED `list_add` warning.** The attended run observed an LED list-corruption
   warning during WiFi bring-up. It remains an open single-wiphy/per-band LED
   lifetime issue; no runtime root-cause, fix, or clean-warning claim is made.
4. **Client association and throughput.** WPA2/WPA3 clients, 20-client
   behavior, association/DHCP/ping, and throughput against the documented
   baseline remain untested for the source-built replacement path.
5. **24 h and longer-duration tests.** 24 h R3/WiFi stability and 30-day Soak
   require an attended/long-duration window and are not claimed.

## Disposition

Parent integration may use these tracked building blocks for a later
parent-approved host build and runtime window. Do not infer M4, B1=0,
B2<=3, SC-1..SC-6, vendor MLO/EHT parity, permanent exception removal, or
release readiness from the host-only implementation and tests.
