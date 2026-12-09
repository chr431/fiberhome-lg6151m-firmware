#!/bin/sh
# v5wifi-apply - apply /data/v5/etc/wifi.env to the running APs (ADR-0030).
#
# What it does: re-render the keys this box manages in each AP config that
# already exists (wifi-runtime-conf.sh --update), then restart every hostapd
# that is running, with the exact argv it was started with. It never creates an
# interface, never moves a bridge member and never decides which mode the box
# is in (MLO or dual-BSS): that is S35lan's. This file is only the part a
# control has to change while the APs are up, and it is the reason a WiFi
# control does not have to re-run the boot script.
#
# Exit: 0 every render and restart succeeded; 1 one of them did not (the log
# says which). A failed render leaves the config untouched (the generator
# writes through a temp file), so a refusal is not a half-written AP config.
set -u

RUN=${V5_WIFI_RUN:-/data/v5/run}
DATA=${V5_WIFI_ROOT:-/data/v5}
TEMPLATES=${V5_WIFI_TEMPLATES:-/etc/v5/wifi}
GEN=${V5_WIFI_CONFGEN:-/usr/sbin/wifi-runtime-conf.sh}
ENV_FILE=${V5_WIFI_ENV:-$DATA/etc/wifi.env}
LOG=${V5_LOG:-/tmp/v5-boot.log}

log() { printf '%s %s\n' "$(date -u +%H:%M:%S 2>/dev/null || echo -)" "$*" >> "$LOG" 2>/dev/null || true; }

if [ ! -r "$ENV_FILE" ]; then
    log "wifi-apply: no $ENV_FILE; nothing to apply"
    exit 1
fi
# shellcheck disable=SC1090
. "$ENV_FILE" || { log "wifi-apply: FAIL cannot source $ENV_FILE"; exit 1; }
ssid=${WIFI_SSID:-}
gssid=${WIFI_GUEST_SSID:-}
sec=${WIFI_SECURITY:-wpa2}
if [ -z "$ssid" ]; then
    log "wifi-apply: $ENV_FILE carries no WIFI_SSID"
    exit 1
fi

# render <band> <secret> <iface> [bridge]
render() {
    V5_WIFI_ROOT="$DATA" V5_WIFI_TEMPLATES="$TEMPLATES" \
    V5_WIFI_SECRET="$2" V5_WIFI_IFACE="$3" V5_WIFI_SECURITY="$sec" \
    V5_WIFI_BRIDGE="${4:-}" V5_WIFI_SSID="$ssid" V5_WIFI_GUEST_SSID="$gssid" \
    "$GEN" "$1" --update >> "$LOG" 2>&1
}

# restart_one <pidfile>: kill the daemon, then run the argv it had.
restart_one() {
    pf=$1
    [ -r "$pf" ] || return 0
    pid=$(cat "$pf" 2>/dev/null)
    case "$pid" in
        ''|*[!0-9]*) return 0 ;;
    esac
    if [ ! -d "/proc/$pid" ]; then
        rm -f "$pf"
        return 0
    fi
    argvfile=$RUN/.v5wifi-argv.$$
    if ! tr '\0' '\n' < "/proc/$pid/cmdline" > "$argvfile" 2>/dev/null; then
        rm -f "$argvfile"
        log "wifi-apply: cannot read the argv of pid $pid"
        return 1
    fi
    kill "$pid" 2>/dev/null
    i=0
    while [ -d "/proc/$pid" ] && [ "$i" -lt 5 ]; do
        sleep 1
        i=$((i + 1))
    done
    if [ -d "/proc/$pid" ]; then
        kill -9 "$pid" 2>/dev/null
        sleep 1
    fi
    set --
    while IFS= read -r a; do
        set -- "$@" "$a"
    done < "$argvfile"
    rm -f "$argvfile"
    # The current pidfile belongs to v5hostapd.sh, which stays in the
    # foreground. Replaying it must therefore run in the background and wait
    # for it to publish the pidfile again; an older -B hostapd also lands here
    # and simply writes the pidfile itself.
    "$@" >> "$LOG" 2>&1 &
    rp=$!
    rc=1
    i=0
    while [ "$i" -lt 50 ]; do
        if [ -s "$pf" ] && kill -0 "$(cat "$pf")" 2>/dev/null; then
            rc=0
            break
        fi
        sleep 0.1
        i=$((i + 1))
    done
    if [ "$rc" -ne 0 ]; then
        kill "$rp" 2>/dev/null || true
        log "wifi-apply: FAIL restart rc=$rc ($*)"
        return 1
    fi
    return 0
}

fail=0

for b in 2g 5g; do
    conf=$RUN/hostapd-$b.conf
    [ -r "$conf" ] || continue
    iface=$(sed -n 's/^interface=//p' "$conf" 2>/dev/null | tail -1)
    [ -n "$iface" ] || continue
    render "$b" "$DATA/secrets/wifi_psk" "$iface" || fail=$((fail + 1))
done

if [ -r "$RUN/hostapd-guest.conf" ] && [ -r "$DATA/secrets/wifi_guest_psk" ]; then
    iface=$(sed -n 's/^interface=//p' "$RUN/hostapd-guest.conf" 2>/dev/null | tail -1)
    [ -n "$iface" ] || iface=ap-guest
    render guest "$DATA/secrets/wifi_guest_psk" "$iface" br-guest || fail=$((fail + 1))
fi

if [ "$fail" -gt 0 ]; then
    log "wifi-apply: FAIL $fail config(s) did not render; the APs were left running"
    exit 1
fi

# The radio's topology (ADR-0032): which bands are up and whether the two are
# one MLD. S35lan owns that bring-up - it kills and recreates the AP netdevs
# and starts hostapd on them - so a change here re-runs the boot script rather
# than growing a second implementation of it. An identity change (SSID,
# passphrase, channel) is the cheap path below: re-render and restart in place.
topo_want() {
    if [ "${WIFI_MLO:-1}" = 1 ] && [ "${WIFI_2G:-1}" = 1 ] && [ "${WIFI_5G:-1}" = 1 ]; then
        echo "mlo"
    elif [ "${WIFI_2G:-1}" = 1 ] && [ "${WIFI_5G:-1}" = 1 ]; then
        echo "dual"
    elif [ "${WIFI_2G:-1}" = 1 ]; then
        echo "2g"
    elif [ "${WIFI_5G:-1}" = 1 ]; then
        echo "5g"
    else
        echo "none"
    fi
}

topo_have() {
    if [ -d /sys/class/net/ap-mld0 ]; then
        echo "mlo"
    elif [ -d /sys/class/net/wlan0 ] && [ -d /sys/class/net/wlan1 ]; then
        echo "dual"
    elif [ -d /sys/class/net/wlan0 ]; then
        echo "2g"
    elif [ -d /sys/class/net/wlan1 ]; then
        echo "5g"
    else
        echo "none"
    fi
}

want=$(topo_want)
have=$(topo_have)
if [ "$want" != "$have" ]; then
    log "wifi-apply: topology $have -> $want; re-running the WiFi bring-up (ADR-0035)"
    if timeout 120 "${V5_WIFI_BRINGUP:-/usr/sbin/v5wifi-bringup.sh}" >> "$LOG" 2>&1; then
        log "wifi-apply: topology applied ($(topo_have))"
        exit 0
    fi
    log "wifi-apply: FAIL S35lan rc=$? for topology $want (have $(topo_have))"
    exit 1
fi

for pf in "$RUN/hostapd-mld.pid" "$RUN/hostapd-2g.pid" "$RUN/hostapd-5g.pid" \
          "$RUN/hostapd-guest.pid"; do
    restart_one "$pf" || fail=$((fail + 1))
done

if [ "$fail" -gt 0 ]; then
    log "wifi-apply: FAIL $fail AP(s) did not come back"
    exit 1
fi

# Wait, bounded, for the interfaces to exist again: a restart that returns 0 and
# leaves no netdev is not an AP.
i=0
while [ "$i" -lt 10 ]; do
    n=0
    for d in ap-mld0 wlan0 ap-guest; do
        [ -d "/sys/class/net/$d" ] && n=$((n + 1))
    done
    [ "$n" -gt 0 ] && break
    sleep 1
    i=$((i + 1))
done
if [ "$n" -eq 0 ]; then
    log "wifi-apply: FAIL no AP interface after the restart"
    exit 1
fi
log "wifi-apply: applied (ssid=$ssid guest=$gssid security=$sec)"
exit 0
