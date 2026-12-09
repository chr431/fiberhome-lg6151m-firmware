#!/bin/sh
# V5 WiFi - start/stop/status one hostapd BSS for the P4 skeleton.
#
# usage: wifi-ap.sh <up|down|status> <2g|5g>
# env:   V5_WIFI_ROOT      data root (default /data/v5)
#        V5_WIFI_STAGE     staged binaries (default $V5_WIFI_ROOT/stage)
#        V5_WIFI_HOSTAPD   hostapd binary (default $stage/bin/hostapd)
#        V5_WIFI_CONFGEN   runtime-conf generator (default $stage/bin/wifi-runtime-conf.sh)
#        V5_WIFI_IFACE     interface for the band (required for up)
#        V5_WIFI_SECURITY  wpa2 (default) | wpa3
#        V5_WIFI_FIRMWARE_ROOT / V5_WIFI_MOD_ROOT are consumed by wifi-probe.sh
#
# The image ships hostapd in /usr/sbin and the generator in /usr/sbin too, so
# S35lan sets the two overrides instead of staging a tree under /data.
set -eu

usage() {
    echo "usage: $0 <up|down|status> <2g|5g>" >&2
    exit 2
}

[ $# -eq 2 ] || usage
action=$1
band=$2
case $action in up|down|status) ;; *) usage ;; esac
case $band in 2g|5g) ;; *) usage ;; esac

root=${V5_WIFI_ROOT:-/data/v5}
stage=${V5_WIFI_STAGE:-$root/stage}
hostapd=${V5_WIFI_HOSTAPD:-$stage/bin/hostapd}
confgen=${V5_WIFI_CONFGEN:-$stage/bin/wifi-runtime-conf.sh}
logwrap=${V5_WIFI_LOGWRAP:-/usr/sbin/v5hostapd.sh}
run_dir=$root/run
conf=$run_dir/hostapd-$band.conf
pidfile=$run_dir/hostapd-$band.pid

case $action in
    up)
        if [ ! -x "$hostapd" ]; then
            echo "wifi: $hostapd missing (stage not installed?)" >&2
            exit 1
        fi
        if [ ! -x "$confgen" ]; then
            echo "wifi: $confgen missing" >&2
            exit 1
        fi
        if [ -s "$pidfile" ] && kill -0 "$(cat "$pidfile")" 2>/dev/null; then
            echo "wifi: hostapd-$band already running (pid $(cat "$pidfile"))" >&2
            exit 1
        fi
        # Regenerate the runtime conf (secret never lands in git or in logs).
        "$confgen" "$band"
        # v5hostapd keeps hostapd in the foreground (no -B) so its runtime
        # lines go to v5logd, and owns the pidfile so a kill reaches hostapd.
        # A pre-log-plane venue may have no wrapper: fall back to -B there.
        launcher=
        if [ -x "$logwrap" ]; then
            LD_LIBRARY_PATH=$stage/lib "$logwrap" --pidfile "$pidfile" --src "hostapd-$band" \
                -- "$hostapd" "$conf" &
            launcher=$!
        else
            LD_LIBRARY_PATH=$stage/lib "$hostapd" -B -P "$pidfile" "$conf"
        fi
        i=0
        while [ ! -s "$pidfile" ] && [ "$i" -lt 50 ]; do
            sleep 0.1
            i=$((i + 1))
        done
        sleep 1
        if [ -s "$pidfile" ] && kill -0 "$(cat "$pidfile")" 2>/dev/null; then
            echo "wifi: hostapd-$band up (pid $(cat "$pidfile"))"
        else
            kill "$launcher" 2>/dev/null || true
            echo "wifi: hostapd-$band failed to stay up; see v5ctl logs src=hostapd-$band" >&2
            exit 1
        fi
        ;;
    down)
        if [ -s "$pidfile" ]; then
            pid=$(cat "$pidfile")
            if kill -0 "$pid" 2>/dev/null; then
                kill "$pid"
                i=0
                while kill -0 "$pid" 2>/dev/null && [ "$i" -lt 50 ]; do
                    sleep 0.1
                    i=$((i + 1))
                done
                if kill -0 "$pid" 2>/dev/null; then
                    echo "wifi: pid $pid did not exit on TERM" >&2
                    exit 1
                fi
            fi
            rm -f "$pidfile"
            echo "wifi: hostapd-$band down"
        else
            echo "wifi: hostapd-$band not running (no pidfile)"
        fi
        ;;
    status)
        if [ -s "$pidfile" ] && kill -0 "$(cat "$pidfile")" 2>/dev/null; then
            echo "wifi: hostapd-$band running (pid $(cat "$pidfile"), conf $conf)"
        else
            echo "wifi: hostapd-$band not running"
        fi
        ;;
esac
