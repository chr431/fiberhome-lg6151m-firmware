# configs/wifi - hostapd skeletons (P4)

Owner: p4-wifi. Status: skeleton, pending the device probe (no AP has been
started on hardware yet).

| File | Purpose |
|---|---|
| `hostapd-common.conf` | band-independent hostapd settings; no secrets |
| `hostapd-2g.conf` | 2.4 GHz BSS on band 0 (primary probe target) |
| `hostapd-5g.conf` | 5 GHz BSS on band 1 (blocked by the world regdomain today) |

## Secret contract

These files never contain a passphrase. At runtime
`src/v5wifi/wifi-runtime-conf.sh <band>` builds
`/data/v5/run/hostapd-<band>.conf` with `umask 077` by concatenating
`hostapd-common.conf` + `hostapd-<band>.conf` and appending the secret lines
read from `/data/v5/secrets/wifi_psk`. The generator fails closed when the
secret file is missing, and it never writes the secret to stdout, to the log, or
to a file other than the 0600 runtime conf.

Two secret forms, because the staged hostapd rejects a plaintext WPA2 passphrase
(see `docs/investigations/p4-wifi.md` E6b):

| secret file content | security profile | emitted key |
|---|---|---|
| 64 hex characters (pre-derived PSK) | `wpa2` (default) | `wpa_psk=` |
| 8..63 character passphrase | `wpa3` | `sae_password=` |

A passphrase with `wpa2` is refused on purpose: the resulting config would make
hostapd exit instead of starting an AP.

## Device paths used

- `/data/v5/secrets/wifi_psk` - passphrase, mode 0600, device-only, never in git
- `/data/v5/run/` - control sockets, dumps, generated confs
- `/data/v5/firmware/` - firmware root used by `wifi-probe.sh`; overridable with
  `V5_WIFI_FIRMWARE_ROOT`
- `/data/v5/modules/` - optional patched `mt7996e.ko`; set `V5_WIFI_MOD_ROOT`
  to select it instead of `/lib/modules/$(uname -r)`
- `/data/v5/stage/` - hostapd + libraries staged by the attended P4 bundle
  (vendor-built, host-only, never git)

## Not decided here

Channel plan, guest BSS isolation, WPA3 rollout and the 5 GHz regulatory fix are
recorded as rows in `docs/investigations/p4-wifi.md`; this directory only holds
the config skeleton those decisions will edit.
