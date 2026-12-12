#!/bin/sh
# v5hostapd.sh - run one hostapd in the foreground and put its lines in the
# V5 log plane.
#
# usage: v5hostapd.sh --pidfile FILE [--src NAME] -- /usr/sbin/hostapd [args...]
#
# hostapd normally daemonizes with -B and closes stdio, so its runtime
# association/deauth lines never reach v5logd. This wrapper keeps the daemon
# attached to a pipe, forwards every line through v5ctl logline (src=NAME),
# and owns the pidfile: the pidfile holds this wrapper, so v5wifi-apply can
# replay its exact argv and a kill is forwarded to the hostapd child.
#
# stdout is the record stream; diagnostics from this wrapper go to the caller's
# log (the boot log / wifi-apply log). The line limit is lg_log_line's 800-byte
# cap; hostapd lines are far shorter.
set -u

pidfile=
src=hostapd
while [ $# -gt 0 ]; do
    case "$1" in
        --pidfile)
            [ $# -ge 2 ] || { echo "v5hostapd: --pidfile needs a path" >&2; exit 2; }
            pidfile=$2
            shift 2
            ;;
        --src)
            [ $# -ge 2 ] || { echo "v5hostapd: --src needs a name" >&2; exit 2; }
            src=$2
            shift 2
            ;;
        --)
            shift
            break
            ;;
        *)
            break
            ;;
    esac
done

[ -n "$pidfile" ] || { echo "v5hostapd: --pidfile is required" >&2; exit 2; }
[ $# -gt 0 ] || { echo "v5hostapd: no hostapd command" >&2; exit 2; }

rundir=${V5_HOSTAPD_RUNDIR:-/run/v5}
mkdir -p "$rundir" 2>/dev/null || true
fifo=$rundir/hostapd.$$.fifo
rm -f "$fifo"
if ! mkfifo "$fifo"; then
    echo "v5hostapd: cannot create $fifo" >&2
    exit 1
fi

# The reader starts first: hostapd's open of the FIFO would block until a
# reader exists, and this is the only reader.
(
    while IFS= read -r line; do
        # A line that starts with '-' would be parsed as a v5ctl option.
        case "$line" in
            -*) line=" $line" ;;
        esac
        level=info
        case "$line" in
            *Failed*|*failed*|*error*|*ERROR*|*"Could not"*) level=warn ;;
        esac
        "${V5CTL:-/usr/sbin/v5ctl}" logline "$line" --src "$src" --level "$level" >/dev/null 2>&1 || true
    done <"$fifo"
) &
reader=$!

"$@" >"$fifo" 2>&1 &
child=$!

printf '%s
' "$$" >"$pidfile" || {
    kill "$child" "$reader" 2>/dev/null || true
    rm -f "$fifo"
    exit 1
}

# One visible start line; hostapd's own lines follow. The argv is paths, not
# a passphrase (the key is read from V5_WIFI_SECRET by the config generator).
"${V5CTL:-/usr/sbin/v5ctl}" logline "v5hostapd: started $src pid=$$ child=$child"     --src "$src" --level info >/dev/null 2>&1 || true

cleanup() {
    kill "$child" 2>/dev/null || true
    kill "$reader" 2>/dev/null || true
    # hostapd exits on TERM; bound the wait so a stuck child cannot keep the
    # pidfile (or the netdev) occupied for the next restart.
    _n=0
    while kill -0 "$child" 2>/dev/null && [ "$_n" -lt 30 ]; do
        sleep 0.1
        _n=$((_n + 1))
    done
    kill -9 "$child" 2>/dev/null || true
    wait "$child" 2>/dev/null || true
    wait "$reader" 2>/dev/null || true
    rm -f "$fifo" "$pidfile"
}

trap 'cleanup; exit 0' TERM INT
wait "$child"
rc=$?
cleanup
exit "$rc"
