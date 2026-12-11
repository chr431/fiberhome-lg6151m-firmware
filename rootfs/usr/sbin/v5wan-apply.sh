#!/bin/sh
# v5wan-apply - install an egress-mode document and prove the box took it.
# (ADR-0032; the document format and the five modes are owned by
# docs/archive/reference/wan-modes.md.)
#
# The document is /data/v5/etc/wan.policy, key=value, 0600. This script is what
# the control plane runs after it has saved one:
#
#   1. render the runtime policy the daemon watches (/run/v5/wan.policy) from
#      the document plus the two device facts the boot script owns;
#   2. when the mode wants a wired default and the port has none, re-run
#      S36wan - the only writer of that route - so leaving "cellular_only"
#      does not wait for a reboot;
#   3. SIGHUP v5netd (it re-reads its plans and reconciles), then poll its
#      status until the mode it reports is the mode the document asked for.
#
# Exit 0 and one JSON object on stdout when the box agrees; 1 and the reason
# when it does not. Nothing here writes a route directly: the daemon does.
set -u

DOC=${1:-/data/v5/etc/wan.policy}
RUN=${V5_RUN:-/run/v5}
DATA=${V5_DATA:-/data}
POLICY=$RUN/wan.policy
BOOT=$DATA/v5/etc/wan.env
NETD=${V5NETD:-/usr/sbin/v5netd}
S36=${V5_S36WAN:-/etc/rc.d/S36wan}
WIRE=eth1
BEARER=wwan0
LOG=${V5_LOG:-/tmp/v5-boot.log}

log() { printf '%s %s\n' "$(date -u +%H:%M:%S 2>/dev/null || echo -)" "$*" >> "$LOG" 2>/dev/null || true; }

die() { printf '{"ok":false,"error":"%s"}\n' "$1"; log "wan-apply: FAIL $1"; exit 1; }

[ -r "$DOC" ] || die "no document at $DOC"

# One key at a time. The file is another writer's; sourcing it would execute
# whatever a value says.
mode=; weight=
while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in
        mode=*)   mode=${line#mode=} ;;
        weight=*) weight=${line#weight=} ;;
    esac
done < "$DOC"
[ -n "$mode" ] || die "the document carries no mode"
case "$mode" in
    cellular_only|cellular_preferred|ethernet_only|ethernet_preferred|split) ;;
    *) die "mode '$mode' is not one of the five" ;;
esac
case "$weight" in
    ''|*[!0-9]*) weight=50 ;;
esac
[ "$weight" -ge 5 ] && [ "$weight" -le 95 ] || weight=50

# The device names are the boot script's facts; the document may override them.
while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in
        wire=*) case "${line#wire=}" in "") ;; *[!a-zA-Z0-9._-]*) die "wire name refused" ;; *) WIRE=${line#wire=} ;; esac ;;
        bearer=*) case "${line#bearer=}" in "") ;; *[!a-zA-Z0-9._-]*) die "bearer name refused" ;; *) BEARER=${line#bearer=} ;; esac ;;
    esac
done < "$DOC"

mkdir -p "$RUN" 2>/dev/null || true
umask 077
{
    printf 'mode=%s\n' "$mode"
    printf 'weight=%s\n' "$weight"
    printf 'wire=%s\n' "$WIRE"
    printf 'bearer=%s\n' "$BEARER"
    printf 'prefer=%s\n' "$([ "$mode" = ethernet_preferred ] && echo wire || echo bearer)"
} > "$POLICY.tmp.$$" || die "cannot write $POLICY"
mv -f "$POLICY.tmp.$$" "$POLICY" || die "cannot install $POLICY"

# Leaving "cellular_only": the wired default it removed is S36wan's to put back.
# Only when the port has an address and no default, so an unchanged document
# costs nothing.
wire_default=0
if [ -d "/sys/class/net/$WIRE" ]; then
    if ip -4 route show default dev "$WIRE" 2>/dev/null | grep -q .; then
        wire_default=1
    fi
fi
if [ "$mode" != cellular_only ] && [ "$wire_default" = 0 ] && [ -r "$BOOT" ] && [ -x "$S36" ]; then
    log "wan-apply: no wired default; re-running S36wan for mode=$mode"
    # A live apply, not a boot: the boot script must not put back an uplink
    # trial the operator has not confirmed yet (ADR-0055).
    timeout 40 "$S36" --no-boot-undo >>"$LOG" 2>&1 || log "wan-apply: S36wan rc=$?"
    if ip -4 route show default dev "$WIRE" 2>/dev/null | grep -q .; then
        wire_default=1
    fi
fi
if [ "$mode" = cellular_only ]; then
    wire_default=0
fi

# Tell the daemon, then wait for its own answer. The wait is bounded and the
# verify is the daemon's status, not this script's opinion.
pid=$(pidof v5netd 2>/dev/null | awk '{print $1}')
[ -n "$pid" ] && kill -HUP "$pid" 2>/dev/null
i=0
seen=
while [ "$i" -lt 12 ]; do
    sleep 1
    out=$("$NETD" status 2>/dev/null) || { i=$((i + 1)); continue; }
    seen=$(printf '%s' "$out" | tr ',' '\n' | sed -n 's/.*"mode":"\([a-z_]*\)".*/\1/p' | head -1)
    [ "$seen" = "$mode" ] && break
    i=$((i + 1))
done

if [ "$seen" != "$mode" ]; then
    printf '{"ok":false,"error":"the daemon reports mode '%s', the document asks for '%s'","wire_default":%s}\n' \
        "${seen:-unknown}" "$mode" "$wire_default"
    log "wan-apply: FAIL daemon mode=${seen:-unknown} document mode=$mode"
    exit 1
fi

log "wan-apply: mode=$mode weight=$weight wire_default=$wire_default"
printf '{"ok":true,"mode":"%s","weight":%s,"wire_default":%s,"wire":"%s","bearer":"%s"}\n' \
    "$mode" "$weight" "$wire_default" "$WIRE" "$BEARER"
exit 0
