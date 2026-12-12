#!/bin/sh
# Build and run the v5qos tests: the core's decisions, then the daemon's wiring
# against a fake tc.
# Usage: tests/unit/c/run_v5qos_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/v5qos -I$ROOT/src/common"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5qos/qos_core.c" -o "$OUT/qos_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_json.c" -o "$OUT/v5json_qos.o"
# qos_parse_file reads a file: v5util is the one reader in this tree.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_util.c" -o "$OUT/v5util_qos.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_v5qos.c" "$OUT/qos_core.o" \
    "$OUT/v5json_qos.o" "$OUT/v5util_qos.o" -o "$OUT/test_v5qos"
"$OUT/test_v5qos"

# The daemon leg: v5qos against a fake tc, so argv wiring, the read-back and the
# exit codes are proved on the host, not first on a device whose LAN someone
# may be reading this page through. (The verdicts are test_v5qos's business;
# this proves plumbing.)
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_ipc.c" -o "$OUT/v5ipc_qos.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5qos/v5qos.c" -o "$OUT/v5qos_main.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$OUT/v5qos_main.o" "$OUT/qos_core.o" "$OUT/v5ipc_qos.o" \
    "$OUT/v5util_qos.o" "$OUT/v5json_qos.o" -o "$OUT/v5qos"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM
FAKE="$OUT/fake-tc"
cat > "$FAKE" <<'EOS'
#!/bin/sh
# A stand-in for /sbin/tc: reads canned answers from $FAKE_TC_DIR and records
# every write argv in $FAKE_TC_DIR/applied.
case "$1" in
    -o)
        # -o KIND show dev DEV [parent ffff:] ; a per-device answer file wins,
        # so one venue can hold a shaped uplink and an unshaped port at once.
        if [ -f "$FAKE_TC_DIR/$5.$2" ]; then
            cat "$FAKE_TC_DIR/$5.$2"
            exit 0
        fi
        case "$2" in
            qdisc) cat "$FAKE_TC_DIR/qdisc.json" ;;
            class) cat "$FAKE_TC_DIR/class.json" ;;
            filter) : ;;
            *) exit 2 ;;
        esac
        exit 0 ;;
    qdisc|class|filter)
        printf '%s\n' "$*" >> "$FAKE_TC_DIR/applied"
        exit 0 ;;
esac
echo "fake-tc: unknown argv $*" >&2
exit 2
EOS
chmod +x "$FAKE"
export FAKE_TC_DIR="$WORK"

printf '%s' 'qdisc noqueue 0: root refcnt 2 ' > "$WORK/qdisc.json"
printf '%s' '' > "$WORK/class.json"

# "lo" exists on every host that runs this test, so the daemon's presence check
# is exercised for real; the shape itself never touches the kernel.
cat > "$WORK/enabled.json" <<'EOS'
{"schema":"v5.qos.v1","enabled":true,"upload_kbit":50000,"wan_devices":["lo"]}
EOS
cat > "$WORK/off.json" <<'EOS'
{"schema":"v5.qos.v1","enabled":false,"wan_devices":["lo"]}
EOS

# 1. A missing shape is repaired: the rendered commands reach tc.
if "$OUT/v5qos" apply --config "$WORK/enabled.json" --tc "$FAKE" \
        --state-socket "$WORK/state.sock" >"$WORK/apply.out" 2>&1; then
    echo "FAIL: apply must exit non-zero while the fake kernel still says absent"
    cat "$WORK/apply.out"
    exit 1
fi
grep -q 'qdisc replace dev lo root handle 1: htb default 1' "$WORK/applied" || {
    echo "FAIL: apply did not render the root htb"
    cat "$WORK/applied" 2>/dev/null || true
    exit 1
}
grep -q 'class replace dev lo parent 1: classid 1:1 htb rate 50000kbit' "$WORK/applied" || {
    echo "FAIL: apply did not render the class rate"
    cat "$WORK/applied" 2>/dev/null || true
    exit 1
}
grep -q 'fq_codel' "$WORK/applied" || {
    echo "FAIL: apply did not render the fq_codel leaf"
    exit 1
}
# Whole lines, not prefixes: the daemon used to split a rendered command into a
# fixed number of words and silently send the first eleven, which for a class is
# "htb rate 50000kbit" without its ceil/burst/quantum and for a filter is a
# matchall with no action. Both are accepted by the kernel and neither does what
# the document says (measured on the box 2026-11-20).
grep -qE 'class replace dev lo parent 1: classid 1:1 htb rate 50000kbit ceil 50000kbit burst [0-9]+ cburst [0-9]+ quantum 1514' \
    "$WORK/applied" || {
    echo "FAIL: the class line did not reach tc whole"
    cat "$WORK/applied" 2>/dev/null || true
    exit 1
}
grep -q 'fq_codel limit 1024 target 5ms interval 100ms' "$WORK/applied" || {
    echo "FAIL: the fq_codel line did not reach tc whole"
    cat "$WORK/applied" 2>/dev/null || true
    exit 1
}

# 2. Once the kernel agrees, both verbs exit 0 and the answer says shaped.
printf 'qdisc htb 1: root refcnt 2 r2q 10 default 0x1\rqdisc fq_codel 10: parent 1:1 limit 1024p\r' \
    > "$WORK/qdisc.json"
printf 'class htb 1:1 root leaf 10: prio 0 rate 50Mbit ceil 50Mbit\r' > "$WORK/class.json"
"$OUT/v5qos" status --config "$WORK/enabled.json" --tc "$FAKE" >"$WORK/status.out" 2>&1 || {
    echo "FAIL: a shaped device must read converged"
    cat "$WORK/status.out"
    exit 1
}
grep -q '"state":"shaped"' "$WORK/status.out" || {
    echo "FAIL: status did not report shaped"
    cat "$WORK/status.out"
    exit 1
}
"$OUT/v5qos" apply --config "$WORK/enabled.json" --tc "$FAKE" \
    --state-socket "$WORK/state.sock" >/dev/null 2>&1 || {
    echo "FAIL: apply on a converged device must exit 0"
    exit 1
}

# 3. Turning the limit off removes what the limit installed.
: > "$WORK/applied"
if "$OUT/v5qos" apply --config "$WORK/off.json" --tc "$FAKE" \
        --state-socket "$WORK/state.sock" >"$WORK/off.out" 2>&1; then
    echo "FAIL: a leftover shape must read not-converged before it is removed"
    exit 1
fi
grep -q 'qdisc del dev lo root' "$WORK/applied" || {
    echo "FAIL: disabling the limit did not render the removal"
    cat "$WORK/applied" 2>/dev/null || true
    exit 1
}
printf '%s' 'qdisc noqueue 0: root refcnt 2 ' > "$WORK/qdisc.json"
printf '%s' '' > "$WORK/class.json"
"$OUT/v5qos" status --config "$WORK/off.json" --tc "$FAKE" >"$WORK/absent.out" 2>&1 || {
    echo "FAIL: an unshaped device with the limit off must read converged"
    cat "$WORK/absent.out"
    exit 1
}
grep -q '"state":"absent"' "$WORK/absent.out" || {
    echo "FAIL: status did not report absent"
    cat "$WORK/absent.out"
    exit 1
}

# 4. An invalid document is refused with its reason, and check says so.
printf '%s' '{"schema":"v5.qos.v1","enabled":true,"upload_kbit":10}' > "$WORK/bad.json"
if "$OUT/v5qos" check --config "$WORK/bad.json" --tc "$FAKE" >"$WORK/bad.out" 2>&1; then
    echo "FAIL: an upload limit with no wan device must be refused"
    exit 1
fi
grep -q '"ok":false' "$WORK/bad.out" || {
    echo "FAIL: the refusal did not say ok:false"
    cat "$WORK/bad.out"
    exit 1
}

# 5. check renders the commands without running any of them.
: > "$WORK/applied"
"$OUT/v5qos" check --config "$WORK/enabled.json" --tc "$FAKE" >"$WORK/check.out" 2>&1 || {
    echo "FAIL: a valid document must pass check"
    exit 1
}
grep -q 'htb rate 50000kbit' "$WORK/check.out" || {
    echo "FAIL: check did not print the rendered command"
    cat "$WORK/check.out"
    exit 1
}
[ -s "$WORK/applied" ] && { echo "FAIL: check ran a command"; cat "$WORK/applied"; exit 1; }

# 6. The operator's copy under /data wins when it exists, and a broken one is
#    refused rather than silently ignored: a box that shaped by the image's
#    default while an operator's limit sat unread is the worst of both.
cat > "$WORK/user-off.json" <<'EOS'
{"schema":"v5.qos.v1","enabled":false,"wan_devices":["lo"]}
EOS
"$OUT/v5qos" status --config "$WORK/enabled.json" --user-config "$WORK/user-off.json" \
    --tc "$FAKE" >"$WORK/user.out" 2>&1 || {
    echo "FAIL: an operator document that turns the limit off must read converged"
    cat "$WORK/user.out"
    exit 1
}
grep -q '"config":"'"$WORK"'/user-off.json"' "$WORK/user.out" || {
    echo "FAIL: status did not report the operator's document as the one read"
    cat "$WORK/user.out"
    exit 1
}
grep -q '"enabled":false' "$WORK/user.out" || {
    echo "FAIL: the operator's document did not win over the image default"
    cat "$WORK/user.out"
    exit 1
}
printf '%s' '{"schema":"v5.qos.v2"}' > "$WORK/user-bad.json"
if "$OUT/v5qos" check --config "$WORK/enabled.json" --user-config "$WORK/user-bad.json" \
        --tc "$FAKE" >"$WORK/userbad.out" 2>&1; then
    echo "FAIL: a broken operator document must be refused, not ignored"
    exit 1
fi
grep -q '"ok":false' "$WORK/userbad.out" || {
    echo "FAIL: the refusal did not say ok:false"
    cat "$WORK/userbad.out"
    exit 1
}

# 7. Aggregate mode. The document names the devices the uplink may be on and the
#    stage the download queue lives on; the table says which device carries it
#    now. check proves the whole chain (route text -> plan -> argv) without
#    touching the kernel.
printf 'Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\nlo\t00000000\t0100A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n' \
    > "$WORK/routes.txt"
cat > "$WORK/agg.json" <<'EOS'
{"schema":"v5.qos.v1","enabled":true,"mode":"aggregate","uplink":"auto","stage":"ifb9","upload_kbit":20000,"download_kbit":100000,"wan_devices":["lo"]}
EOS
: > "$WORK/applied"
"$OUT/v5qos" check --config "$WORK/agg.json" --route-file "$WORK/routes.txt" \
    --tc "$FAKE" >"$WORK/aggcheck.out" 2>&1 || {
    echo "FAIL: an aggregate document must pass check"
    cat "$WORK/aggcheck.out"
    exit 1
}
grep -q '"path":"lo"' "$WORK/aggcheck.out" || {
    echo "FAIL: check did not resolve the default route to its device"
    cat "$WORK/aggcheck.out"
    exit 1
}
grep -q 'qdisc replace dev lo handle ffff: ingress' "$WORK/aggcheck.out" || {
    echo "FAIL: the download half did not render the ingress qdisc"
    cat "$WORK/aggcheck.out"
    exit 1
}
grep -q 'matchall action mirred egress redirect dev ifb9' "$WORK/aggcheck.out" || {
    echo "FAIL: the download half did not render the redirect to the stage"
    cat "$WORK/aggcheck.out"
    exit 1
}
grep -q 'qdisc replace dev ifb9 root handle 1: htb default 1' "$WORK/aggcheck.out" || {
    echo "FAIL: the stage did not render its own htb root"
    cat "$WORK/aggcheck.out"
    exit 1
}
# The redirect is the longest line the renderer produces, and every word of it
# matters: a command cut at "matchall" installs a filter with no action, which
# the kernel accepts and which redirects nothing (measured on the box
# 2026-11-20 with a 12-word cap).
grep -q 'filter add dev lo parent ffff: protocol all prio 1 matchall action mirred egress redirect dev ifb9' \
    "$WORK/aggcheck.out" || {
    echo "FAIL: the redirect did not render whole"
    cat "$WORK/aggcheck.out"
    exit 1
}
grep -q 'class replace dev ifb9 parent 1: classid 1:1 htb rate 100000kbit ceil 100000kbit burst' \
    "$WORK/aggcheck.out" || {
    echo "FAIL: the stage class did not render whole"
    cat "$WORK/aggcheck.out"
    exit 1
}
[ -s "$WORK/applied" ] && { echo "FAIL: check ran a command"; cat "$WORK/applied"; exit 1; }

# 8. Judged: an uplink that is shaped and a stage that is not there is a fault,
#    and it is named as one - a queue nothing passes through is not a limit.
printf 'qdisc htb 1: root refcnt 2 default 0x1\rqdisc fq_codel 10: parent 1:1 limit 1024p\r' \
    > "$WORK/lo.qdisc"
printf 'class htb 1:1 root leaf 10: prio 0 rate 20Mbit ceil 20Mbit\r' > "$WORK/lo.class"
if "$OUT/v5qos" status --config "$WORK/agg.json" --route-file "$WORK/routes.txt" \
        --tc "$FAKE" >"$WORK/aggstatus.out" 2>&1; then
    echo "FAIL: a missing stage must not read converged"
    cat "$WORK/aggstatus.out"
    exit 1
fi
grep -q '"mode":"aggregate"' "$WORK/aggstatus.out" || {
    echo "FAIL: status did not report the shape it judged"
    cat "$WORK/aggstatus.out"
    exit 1
}
grep -q '"uplink":"lo"' "$WORK/aggstatus.out" || {
    echo "FAIL: status did not report the path it judged"
    cat "$WORK/aggstatus.out"
    exit 1
}
grep -q '"code":"stage-down"' "$WORK/aggstatus.out" || {
    echo "FAIL: the missing stage was not named"
    cat "$WORK/aggstatus.out"
    exit 1
}

# 9. A default route through a device the document does not list cannot be
#    limited, and that is a verdict about the path - not a silent pass.
printf 'Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\nzz9none\t00000000\t0100A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n' \
    > "$WORK/routes-foreign.txt"
if "$OUT/v5qos" status --config "$WORK/agg.json" --route-file "$WORK/routes-foreign.txt" \
        --tc "$FAKE" >"$WORK/foreign.out" 2>&1; then
    echo "FAIL: an unlisted uplink must not read converged"
    cat "$WORK/foreign.out"
    exit 1
fi
grep -q '"state":"no-uplink"' "$WORK/foreign.out" || {
    echo "FAIL: the unlisted path was not named"
    cat "$WORK/foreign.out"
    exit 1
}
grep -q '"code":"path-unlisted"' "$WORK/foreign.out" || {
    echo "FAIL: the unlisted path did not say why"
    cat "$WORK/foreign.out"
    exit 1
}

# 10. The whole answer lands in --state-file, because a fact value is 192 bytes
#     and a per-device verdict is not: net.qos was rejected by v5state on every
#     tick and the GUI would have had nothing to read (measured on dev.10).
cat > "$WORK/twenty.json" <<'EOS'
{"schema":"v5.qos.v1","enabled":true,"upload_kbit":20000,"wan_devices":["lo"]}
EOS
rm -f "$WORK/qos.state"
"$OUT/v5qos" apply --config "$WORK/twenty.json" --tc "$FAKE" \
    --state-socket "$WORK/state.sock" --state-file "$WORK/qos.state" >/dev/null 2>&1 || {
    echo "FAIL: a converged apply must exit 0 and write its answer"
    exit 1
}
grep -q '"schema":"v5.qos.status.v1"' "$WORK/qos.state" || {
    echo "FAIL: the state file is not the status document"
    cat "$WORK/qos.state" 2>/dev/null || true
    exit 1
}
grep -q '"state":"shaped"' "$WORK/qos.state" || {
    echo "FAIL: the state file does not carry the device's verdict"
    cat "$WORK/qos.state" 2>/dev/null || true
    exit 1
}
[ "$(stat -c %a "$WORK/qos.state")" = "644" ] || {
    echo "FAIL: the state file is not 0644"
    exit 1
}
rm -f "$WORK/qos.state"
"$OUT/v5qos" apply --config "$WORK/twenty.json" --tc "$FAKE" \
    --state-socket "$WORK/state.sock" --state-file "" >/dev/null 2>&1 || {
    echo "FAIL: --state-file \"\" must still apply"
    exit 1
}
[ -e "$WORK/qos.state" ] && {
    echo "FAIL: --state-file \"\" wrote a file"
    exit 1
}

echo "test_v5qos_cli: 28 checks, 0 failures"
