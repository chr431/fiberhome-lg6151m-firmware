# src/v5wifi - WiFi scripts (P4)

Owner: p4-wifi. Status: the AP runs from the image since alpha.13-dev - `S35lan`
loads `mt7996e` and starts `/usr/sbin/wifi-ap.sh up 2g`; the probe/conf
helpers below are the same scripts, now with image-path overrides.

| File | Role |
|---|---|
| `wifi-probe.sh` | load cfg80211 -> mac80211 -> mt76 -> mt76-connac-lib -> mt7996e, point `firmware_class.path` at `V5_WIFI_FIRMWARE_ROOT` (default `/data/v5/firmware`), optionally use `V5_WIFI_MOD_ROOT` (default `/lib/modules/$(uname -r)`) for the patched module, then dump PCI ids, `/sys/class/ieee80211`, net devices and the relevant dmesg |
| `wifi-runtime-conf.sh` | build `/data/v5/run/hostapd-<band>.conf` (0600) from `configs/wifi` templates plus the device-only secret |
| `wifi-ap.sh` | start/stop/status one hostapd BSS by pidfile (no `pgrep -f`) |
| `v5hostapd.sh` | run one hostapd in the foreground, forward its stdout/stderr to `v5logd` as `src=hostapd-*`, and own the pidfile |

They write nothing outside `/data/v5` and `/run/v5` and never touch a
partition, bootctrl, or the read-only rootfs. `wifi-probe.sh` checks
`regulatory.db`/`.p7s`, sets `firmware_class.path` before `cfg80211` is
loaded, and exits 3 if the driver reports `eeprom load fail, use default bin`.

The image ships the source-built hostapd 2.12, which accepts a plaintext WPA2
passphrase; the runtime generator emits `wpa_passphrase=` for an 8..63
character secret and `wpa_psk=` for a 64-hex one (the P4 vendor hostapd
accepted only the latter - that restriction is gone), and WPA3 takes
`sae_password=`. The image path is `/usr/sbin/hostapd` plus
`/usr/sbin/wifi-runtime-conf.sh`; `S35lan` passes both through
`V5_WIFI_HOSTAPD` and `V5_WIFI_CONFGEN`.

Tests: `tests/unit/test_v5wifi_conf.py` covers the secret contract (fail-closed,
0600 runtime config, no secret in tracked templates, wpa2/wpa3 profile switch,
PSK vs passphrase handling) and the probe's root overrides, signed-regdb,
firmware-path and eeprom-override STOP gates.

Open (not claimed as done): a source-built hostapd service, a v5wifi daemon with
status/led/recovery, and the guest-BSS isolation path are P4.3/P4.6 work and are
blocked on the mt7996e probe result.
