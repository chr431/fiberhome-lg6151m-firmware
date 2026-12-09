# WiFi Capability Matrix (alpha.7 snapshot, superseded)

> **Superseded 2026-11-16.** This table records what the WiFi surface looked
> like at alpha.7, when the source stack registered no phy. Its availability
> rows have since inverted and it is kept only as the P4.7 exception record;
> the current answer is in
> [the dual-band/MLO investigation](../../investigations/wifi-dual-band-mlo.md)
> and in checklist rows 34-41. What is still open is a short list, not this
> table: on-air MLO aggregation (a client using both links at once), the
> 20-client soak, throughput against a V4 baseline, the guest BSS (present but
> commented out of `hostapd-2g.conf`) and WPA3-SAE, which the ap-mld hostapd
> build cannot offer until a crypto backend with EC exists.

| capability | alpha.7 status | evidence / exception |
|---|---|---|
| mt76/mt7996e source modules | source-built | P1/P4 investigations; module stack loads |
| _23 firmware mapping | solved | hashes in P4 stage and firmware inventory |
| wiphy registration | unavailable | cfg80211 iface-combination `-EINVAL` |
| EEPROM/calibration | unknown | default-bin fallback; efuse readback required |
| 2.4G/5G AP | unavailable | no phy |
| WPA2/WPA3, guest BSS | unavailable | no AP |
| 160 MHz / MLO | unavailable / exception | mt76 lacks vendor MLO events |
| 20 clients / 24 h / throughput | not tested | M4 long-duration exception |
| vendor WiFi R1 bundle | not enabled | ADR-0004 not activated |

See ADR-0008 for the P4.7 stop decision and retry preconditions.
