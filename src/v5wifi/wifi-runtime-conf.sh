#!/bin/sh
# V5 WiFi - build a runtime hostapd config from the tracked skeleton and the
# device-only secret. Never prints, logs or copies the secret anywhere except
# the 0600 runtime config.
#
# usage: wifi-runtime-conf.sh <2g|5g|guest>
# env:   V5_WIFI_ROOT        data root (default /data/v5)
#        V5_WIFI_TEMPLATES   directory with hostapd-common.conf/hostapd-<band>.conf
#                            (default $V5_WIFI_ROOT/stage/etc)
#        V5_WIFI_SECRET      secret file (default $V5_WIFI_ROOT/secrets/wifi_psk)
#        V5_WIFI_SECURITY    wpa2 (default) | wpa3
#        V5_WIFI_IFACE       interface name hostapd binds (required)
#        V5_WIFI_BRIDGE      bridge this BSS belongs to (default: the value in
#                            hostapd-common.conf, br-lan). When set, the common
#                            bridge= line is dropped and this one is emitted
#                            instead, so a rendered config never carries two.
#
# <guest> is the isolated BSS of ADR-0022: hostapd-guest.conf plus its own
# secret, bridged to br-guest rather than br-lan.
#
# Secret file forms
#   64 hex characters        -> WPA2 pre-derived PSK, emitted as wpa_psk=
#   8..63 printable chars     -> passphrase: wpa_passphrase= for WPA2,
#                                sae_password= for WPA3
#
# History: the vendor hostapd staged in P4 rejected a plaintext wpa_passphrase
# ("invalid WPA passphrase length", verified with hostapd -t), so WPA2 needed
# the PBKDF2 PSK derived out of band. The image ships the source-built hostapd
# 2.12 (static-pie, CONFIG_TLS=openssl), which accepts wpa_passphrase, so a
# human-typeable WPA2 key is allowed; a 64-hex value still wins as wpa_psk.
set -eu

usage() {
    echo "usage: $0 <2g|5g|guest> [--update]" >&2
    exit 2
}

[ $# -ge 1 ] && [ $# -le 2 ] || usage
band=$1
update=no
if [ $# -eq 2 ]; then
    [ "$2" = "--update" ] || usage
    update=yes
fi
case $band in
    2g|5g|guest) ;;
    *) usage ;;
esac

root=${V5_WIFI_ROOT:-/data/v5}
tpl_dir=${V5_WIFI_TEMPLATES:-$root/stage/etc}
key_file=${V5_WIFI_SECRET:-$root/secrets/wifi_psk}
security=${V5_WIFI_SECURITY:-wpa2}
iface=${V5_WIFI_IFACE:-}
run_dir=$root/run

# The SSID a control may set (ADR-0030). Unset means "keep the template's own
# ssid=": this file only overrides what it is told to, so a boot with no
# document renders exactly what it rendered before the control existed.
want_ssid=${V5_WIFI_SSID:-}
if [ "$band" = guest ]; then
    want_ssid=${V5_WIFI_GUEST_SSID:-}
fi
if [ -n "$want_ssid" ]; then
    n=$(printf '%s' "$want_ssid" | wc -c | tr -d ' ')
    if [ "$n" -lt 1 ] || [ "$n" -gt 32 ]; then
        echo "wifi: SSID override must be 1..32 bytes (got $n)" >&2
        exit 1
    fi
    if printf '%s' "$want_ssid" | grep -q '[[:cntrl:]]'; then
        echo "wifi: SSID override carries a control character" >&2
        exit 1
    fi
fi

common=$tpl_dir/hostapd-common.conf
band_conf=$tpl_dir/hostapd-$band.conf
out=$run_dir/hostapd-$band.conf

for f in "$common" "$band_conf"; do
    if [ ! -r "$f" ]; then
        echo "wifi: missing template $f" >&2
        exit 1
    fi
done

if [ -z "$iface" ]; then
    echo "wifi: V5_WIFI_IFACE is required (no default: guessing an interface is how APs land on the wrong radio)" >&2
    exit 1
fi

# The guest band is the one that must not inherit the common bridge: a guest
# BSS rendered without an explicit bridge would land on br-lan, which is the
# opposite of what it exists for. Fail closed instead.
if [ "$band" = guest ] && [ -z "${V5_WIFI_BRIDGE:-}" ]; then
    echo "wifi: band guest needs V5_WIFI_BRIDGE (a guest BSS never joins br-lan)" >&2
    exit 1
fi

if [ ! -r "$key_file" ]; then
    echo "wifi: refusing to start: no secret at $key_file" >&2
    exit 1
fi

umask 077
mkdir -p "$run_dir"

# First line only; strip CR and trailing blanks. Never echo this value.
key=$(head -n 1 "$key_file" | tr -d '\r' | sed 's/[[:space:]]*$//')
if [ -z "$key" ]; then
    echo "wifi: refusing to start: empty secret in $key_file" >&2
    exit 1
fi

is_psk_hex=no
case $key in
    *[!0-9a-fA-F]*) ;;
    *) if [ ${#key} -eq 64 ]; then is_psk_hex=yes; fi ;;
esac

if [ "$is_psk_hex" = no ]; then
    if [ ${#key} -lt 8 ] || [ ${#key} -gt 63 ]; then
        echo "wifi: refusing to start: secret must be a 64-hex PSK or an 8..63 character passphrase" >&2
        exit 1
    fi
fi

tmp=$out.tmp.$$
trap 'rm -f "$tmp"' EXIT HUP INT TERM

# One bridge= line, whoever asks: the common file names br-lan, and the guest
# BSS must not be on it. Dropping the line here rather than appending a second
# one keeps the result independent of hostapd's key-overwrite order.
emit_common() {
    if [ -n "${V5_WIFI_BRIDGE:-}" ]; then
        grep -v '^[[:space:]]*bridge=' "$common" || true
    else
        cat "$common"
    fi
}

# The managed block: every key this file owns. '--update' rewrites exactly
# these and leaves the rest of a running config alone, which is what lets a
# control change an SSID or a passphrase without knowing how S35lan built the
# file (MLO's extra lines, the guest bridge, the template's own keys).
emit_runtime() {
    echo "# --- runtime, generated $(date -u +%Y-%m-%dT%H:%M:%SZ) ---"
    echo "interface=$iface"
    if [ -n "${V5_WIFI_BRIDGE:-}" ]; then
        echo "bridge=$V5_WIFI_BRIDGE"
    fi
    if [ -n "$want_ssid" ]; then
        echo "ssid=$want_ssid"
    fi
    if [ "$band" != guest ]; then
        emit_band_keys
    fi
    case $security in
        wpa2)
            echo "wpa=2"
            echo "wpa_key_mgmt=WPA-PSK"
            if [ "$is_psk_hex" = yes ]; then
                echo "wpa_psk=$key"
            else
                echo "wpa_passphrase=$key"
            fi
            echo "rsn_pairwise=CCMP"
            echo "ieee80211w=1"
            ;;
        wpa3)
            echo "wpa=2"
            echo "wpa_key_mgmt=SAE"
            echo "sae_password=$key"
            echo "rsn_pairwise=CCMP"
            echo "group_mgmt_cipher=AES-128-CMAC"
            echo "ieee80211w=2"
            echo "sae_pwe=2"
            ;;
        *)
            echo "wifi: unknown V5_WIFI_SECURITY '$security' (wpa2|wpa3)" >&2
            exit 2
            ;;
    esac
}

# The band's keys: channel and width from the document (ADR-0032). An absent
# key falls back to the template's shipped value, so an image with no wifi.json
# renders exactly what it rendered before this existed (6/20 and 36/160).
# (The template itself is emitted by emit_band below; this one writes the keys
# the document owns, and both exist so an --update can replace them.)
emit_band_keys() {
    band_override || return 0
    case $band in
        2g)
            ch=${WIFI_2G_CHANNEL:-${V5_WIFI_2G_CHANNEL:-6}}
            w=${WIFI_2G_WIDTH:-${V5_WIFI_2G_WIDTH:-20}}
            echo "hw_mode=g"
            echo "channel=$ch"
            echo "ieee80211n=1"
            echo "ieee80211ax=1"
            if [ "$w" = 40 ]; then
                echo "ht_capab=[HT40+][SHORT-GI-20][SHORT-GI-40]"
            else
                echo "ht_capab=[SHORT-GI-20][SHORT-GI-40]"
            fi
            ;;
        5g)
            ch=${WIFI_5G_CHANNEL:-${V5_WIFI_5G_CHANNEL:-36}}
            w=${WIFI_5G_WIDTH:-${V5_WIFI_5G_WIDTH:-160}}
            echo "hw_mode=a"
            echo "channel=$ch"
            echo "ieee80211n=1"
            echo "ht_capab=[HT40+][SHORT-GI-20][SHORT-GI-40]"
            echo "ieee80211ac=1"
            echo "ieee80211ax=1"
            echo "ieee80211be=1"
            case $w in
                20) cw=0; cf=0 ;;
                40) cw=1; cf=$((ch + 2)) ;;
                80) cw=1; if [ "$ch" -ge 149 ]; then cf=155; else cf=42; fi ;;
                *)
                    # 160 MHz spans 36-64 with center ch50; 52-64 are DFS, so
                    # ieee80211h makes hostapd run the 60 s CAC before beaconing
                    # (measured 2026-11-13: DFS-CAC-COMPLETED success=1).
                    cw=2; cf=50
                    echo "ieee80211h=1"
                    ;;
            esac
            echo "vht_oper_chwidth=$cw"
            echo "he_oper_chwidth=$cw"
            echo "eht_oper_chwidth=$cw"
            if [ "$cw" != 0 ]; then
                echo "vht_oper_centr_freq_seg0_idx=$cf"
                echo "he_oper_centr_freq_seg0_idx=$cf"
                echo "eht_oper_centr_freq_seg0_idx=$cf"
            fi
            ;;
    esac
}

# Whether the document overrides this band's channel or width. Without one the
# template is emitted untouched - an image with no wifi.json renders byte for
# byte what it rendered before ADR-0032 - and with one its own band keys go,
# exactly once, the way the bridge and the SSID are handled above.
band_override() {
    case $band in
        2g) [ -n "${WIFI_2G_CHANNEL:-${V5_WIFI_2G_CHANNEL:-}}" ] ||
            [ -n "${WIFI_2G_WIDTH:-${V5_WIFI_2G_WIDTH:-}}" ] ;;
        5g) [ -n "${WIFI_5G_CHANNEL:-${V5_WIFI_5G_CHANNEL:-}}" ] ||
            [ -n "${WIFI_5G_WIDTH:-${V5_WIFI_5G_WIDTH:-}}" ] ;;
        *) return 1 ;;
    esac
}

# The band file's own ssid= and band keys go when an override is set: exactly
# one line each, like the bridge rule above, rather than two that depend on
# hostapd's last-wins order.
emit_band() {
    if [ -n "$want_ssid" ] || band_override; then
        grep -v -E '^[[:space:]]*(ssid|hw_mode|channel|ht_capab|ieee80211ac|ieee80211ax|ieee80211be|ieee80211n|ieee80211h|vht_oper_chwidth|vht_oper_centr_freq_seg0_idx|he_oper_chwidth|he_oper_centr_freq_seg0_idx|eht_oper_chwidth|eht_oper_centr_freq_seg0_idx)=' "$band_conf" || true
    else
        cat "$band_conf"
    fi
}

if [ "$update" = yes ]; then
    # Rewrite in place: drop the managed keys from the file that is there, keep
    # everything else byte for byte (the MLO tail included), append a fresh block.
    if [ ! -r "$out" ]; then
        echo "wifi: --update needs an existing $out" >&2
        exit 1
    fi
    # Identity/runtime keys are always rewritten. Band keys are rewritten only
    # when the operator document actually overrides one; otherwise the
    # template's hw_mode/channel/HT/HE/EHT block must stay, or --update strips
    # the band and hostapd cannot start (measured 2026-11-22: no channel in
    # wifi.env, every band key gone, "Cannot set ieee80211be without
    # ieee80211ax" and the AP down after a config re-render).
    runtime_drop='^[[:space:]]*(interface|bridge|ssid|wpa|wpa_key_mgmt|wpa_pairwise|rsn_pairwise|wpa_psk|wpa_passphrase|sae_password|ieee80211w|group_mgmt_cipher|sae_pwe)=|^# --- runtime, generated '
    band_drop='^[[:space:]]*(hw_mode|channel|ht_capab|ieee80211ac|ieee80211ax|ieee80211be|ieee80211n|ieee80211h|vht_oper_chwidth|vht_oper_centr_freq_seg0_idx|he_oper_chwidth|he_oper_centr_freq_seg0_idx|eht_oper_chwidth|eht_oper_centr_freq_seg0_idx)='
    {
        if band_override; then
            grep -v -E "$runtime_drop|$band_drop" "$out" || true
        else
            grep -v -E "$runtime_drop" "$out" || true
        fi
        emit_runtime
    } > "$tmp"
    # The MLO tail S35lan appends is kept above, but the filter also removes
    # its ieee80211be=1 line (a managed band key). hostapd refuses mld_ap=1
    # without EHT, so put the prerequisite back when the tail is present.
    if grep -q '^mld_ap=1' "$out" 2>/dev/null && \
       ! grep -q '^ieee80211be=1' "$tmp" 2>/dev/null; then
        echo "ieee80211be=1" >> "$tmp"
    fi
else
    {
        emit_common
        echo
        emit_band
        echo
        emit_runtime
    } > "$tmp"
fi

chmod 600 "$tmp"
mv "$tmp" "$out"
echo "wifi: wrote $out (band=$band security=$security iface=$iface; secret not printed)"
