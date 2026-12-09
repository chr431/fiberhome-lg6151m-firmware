#!/bin/sh
# v5usb-apply - bridge usb0 onto br-lan (default) or hold it as an OOB link.
#
# Reads /data/v5/etc/usb.conf (key=value: lan_bridge=1|0; default 1 when absent).
# Under ADR-0016 (2026-12-07 amendment), S18usb brings up usb0 early at
# 169.254.9.1/16 for recovery; once S35lan establishes br-lan, this script
# either bridges usb0 into br-lan (flushing the OOB address so clients get LAN
# DHCP, GUI and 5G egress) or keeps it in OOB mode (169.254.9.1/16, zone usb).
# If br-lan is absent while lan_bridge=1, usb0 stays in OOB mode automatically.
set -u

ARG=${1:-}
CONF=${ARG:-${V5_USB_CONF:-/data/v5/etc/usb.conf}}
IF=${V5_USB_IF:-usb0}
BR=${V5_USB_BR:-br-lan}
ADDR=${V5_USB_ADDR:-169.254.9.1/16}
NETLOCK=${V5_NET_LOCK:-/run/v5/net.lock}
SYS_NET=${V5_SYS_NET:-/sys/class/net}
LOG=${V5_LOG:-/tmp/v5-boot.log}

log() { printf '%s %s\n' "$(date -u +%H:%M:%S 2>/dev/null || echo '-')" "$*" >> "$LOG" 2>/dev/null || true; }

die() { printf '{"ok":false,"error":"%s"}\n' "$1"; log "usb-apply: FAIL $1"; exit 1; }

lan_bridge=1
if [ -n "$ARG" ] && [ ! -r "$ARG" ]; then
    die "no document at $ARG"
fi
if [ -r "$CONF" ]; then
    seen=0
    cr=$(printf '\r')
    while IFS= read -r line || [ -n "$line" ]; do
        line=${line%"$cr"}
        case "$line" in
            ''|'#'*) continue ;;
            lan_bridge=0) lan_bridge=0; seen=1 ;;
            lan_bridge=1) lan_bridge=1; seen=1 ;;
            lan_bridge=*) die "lan_bridge must be 0 or 1" ;;
            *) die "lan_bridge must be 0 or 1" ;;
        esac
    done < "$CONF"
    [ "$seen" = 1 ] || die "lan_bridge must be 0 or 1"
fi

if [ "$lan_bridge" = 1 ]; then
    want_bool=true
else
    want_bool=false
fi

if [ ! -d "$SYS_NET/$IF" ]; then
    log "usb-apply: $IF absent"
    printf '{"ok":true,"lan_bridge":%s,"present":false,"bridged":false}\n' "$want_bool"
    exit 0
fi

mkdir -p "${NETLOCK%/*}" 2>/dev/null || true

if [ "$lan_bridge" = 1 ]; then
    if [ ! -d "$SYS_NET/$BR" ]; then
        log "usb-apply: $BR absent, keeping $IF in OOB mode"
        printf '{"ok":true,"lan_bridge":true,"present":true,"bridged":false,"reason":"bridge_missing"}\n'
        exit 0
    fi
    # shellcheck disable=SC2016
    flock "$NETLOCK" sh -c '
        ip addr flush dev "$1" 2>/dev/null || true
        if [ ! -e "$3/$2/brif/$1" ]; then
            brctl addif "$2" "$1" 2>/dev/null || exit 1
        fi
        ip link set "$1" up 2>/dev/null || exit 1
    ' sh "$IF" "$BR" "$SYS_NET" || die "cannot bridge $IF to $BR"
    log "usb-apply: $IF bridged to $BR"
    printf '{"ok":true,"lan_bridge":true,"present":true,"bridged":true}\n'
    exit 0
fi

# shellcheck disable=SC2016
flock "$NETLOCK" sh -c '
    if [ -e "$3/$2/brif/$1" ]; then
        brctl delif "$2" "$1" 2>/dev/null || exit 1
    fi
    ip link set "$1" up 2>/dev/null || exit 1
    ip addr replace "$4" dev "$1" 2>/dev/null || exit 1
' sh "$IF" "$BR" "$SYS_NET" "$ADDR" || die "cannot set $IF to OOB mode"
log "usb-apply: $IF in OOB mode ($ADDR)"
printf '{"ok":true,"lan_bridge":false,"present":true,"bridged":false,"addr":"%s"}\n' "$ADDR"
exit 0
