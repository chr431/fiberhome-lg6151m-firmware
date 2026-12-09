#!/bin/sh
# V5 WiFi - share one uplink interface with the AP clients.
#
# usage: wifi-uplink.sh <up|down> <uplink-iface> [ap-iface]
# env:   V5_NFT        nft binary (default /data/v5/bin/nft)
#        V5_NFT_TABLE  table name (default v5nat)
#
# The script owns exactly one nft table and one sysctl. It never flushes a
# ruleset it did not create, and it refuses to run when the uplink interface is
# missing, so a typo cannot silently NAT onto the wrong link.
set -eu

NFT=${V5_NFT:-/data/v5/bin/nft}
TABLE=${V5_NFT_TABLE:-v5nat}
SYSCTL_FWD=/proc/sys/net/ipv4/ip_forward

usage() {
    echo "usage: $0 <up|down> <uplink-iface> [ap-iface]" >&2
    exit 2
}

[ $# -ge 2 ] || usage
action=$1
uplink=$2
ap=${3:-wlan0}

[ -x "$NFT" ] || { echo "wifi-uplink: $NFT missing" >&2; exit 1; }

case $action in
    up)
        [ -e "/sys/class/net/$uplink" ] || { echo "wifi-uplink: no such interface $uplink" >&2; exit 1; }
        [ -e "/sys/class/net/$ap" ] || { echo "wifi-uplink: no such interface $ap" >&2; exit 1; }
        echo 1 > "$SYSCTL_FWD"
        # Replace only our own table.
        "$NFT" delete table inet "$TABLE" 2>/dev/null || true
        "$NFT" add table inet "$TABLE"
        "$NFT" add chain inet "$TABLE" forward '{ type filter hook forward priority filter; policy accept; }'
        "$NFT" add rule inet "$TABLE" forward iifname "$ap" oifname "$uplink" accept
        "$NFT" add rule inet "$TABLE" forward iifname "$uplink" oifname "$ap" ct state established,related accept
        "$NFT" add chain inet "$TABLE" post '{ type nat hook postrouting priority srcnat; policy accept; }'
        "$NFT" add rule inet "$TABLE" post oifname "$uplink" masquerade
        echo "wifi-uplink: $ap -> $uplink masquerade on"
        ;;
    down)
        "$NFT" delete table inet "$TABLE" 2>/dev/null || true
        echo 0 > "$SYSCTL_FWD"
        echo "wifi-uplink: rules removed"
        ;;
    *)
        usage
        ;;
esac
"$NFT" list table inet "$TABLE" 2>/dev/null || true
