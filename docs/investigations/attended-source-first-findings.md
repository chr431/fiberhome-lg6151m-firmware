# Source-first exit findings - attended vendor-first window

## Conclusion

The vendor-first window produced reusable technical facts, not just runtime
artifacts. The WiFi path is now source-built mt76 with an upstream-backed
6.18.44 E13 two-line correction; the modem path is blocked by vendor runtime
resources and private runtime data, but its protocol surface is now largely
mapped.

## WiFi

- The exact 6.18.44 `wiphy_verify_iface_combinations` defect is
  ADHOC in `if_limits_global` combined with
  `beacon_int_min_gcd=100` in `if_comb_global` and
  `if_comb_global_7992`. Current Linux master removes those two
  assignments. This correction was validated on-device with `phy0` and
  a live AP.
- Vendor 5.15.134 .ko are unusable on 6.18.44-v5 without FORCE_LOAD/rebuild;
  their vermagic is `5.15.134 SMP mod_unload aarch64`.
- Vendor MLO/EHT uses MTK vendor nl80211 events in `hostapd`,
  `wifimgr` and `mt_wifi.ko`; upstream hostapd will not preserve
  that behavior without a source-equivalent event contract.
- EEPROM/`.dat` variant selection is board-data dependent. Public
  mapping from BE7200/BE6500 marketing names is not authoritative; live
  efuse/`/fhdata/wlan/e2p` identity is required.

## Modem

- `nvram_daemon` writes `/tmp/nvram_init` as one byte `'1'`.
  `ccci_mdinit` reads that byte and requires mode 1.
- `ccci_mdinit` issues `0x4004431d` (SET_MD_IMG_EXIST candidate)
  before the NVRAM gate and `0x430d` after it. It has no matching log
  string, so dmesg grep alone is insufficient.
- `ccci_rpcd_com` owns `/dev/ccci_rpc`, DRDI/RPC requests and
  `/dev/block/md1img`; it is likely required before MD_READY.
- `Open ipc port 2 fail` is a misleading errno for
  `/dev/ccci_ipc_5` timezone helper, not the MDEE root cause.
- MIPC data-call request msgid `0x0201` uses TLVs for APN type, IP
  type, roaming, auth, APN, username/password, IPv4v6 fallback and bearer
  bitmask; response fields include ccmni interface name, IPv4/IPv6 address,
  gateway, DNS and MTU.

## Next implementation work

- Pin source packages: hostapd 2.12/OpenWrt recipe, dnsmasq 2.93, nftables
  1.1.7, and evaluate source-equivalent MTK vendor-event support.
- Track the corrected E13 kernel patch as a source-controlled kernel patch
  with a reproducible module build.
- Build a V5-owned NVRAM readiness shim that waits for real mounts, RPC and
  image-exist evidence before writing `'1'`.
- Extend `src/libmipc`/`v5modemd` with the captured data-call
  TLV schema and redacted runtime captures.
- Do not claim B2 <=3, SC-1..SC-6, M4, M5 or M6 until the vendor runtime
  dependencies are replaced or permanently signed as exceptions.
