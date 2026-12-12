#!/bin/sh
# Build and run the v5probe core self-test, then the daemon's failure leg.
# Usage: tests/unit/c/run_probe_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/v5probe -I$ROOT/src/common"

mkdir -p "$OUT"

# The pure pieces and the loopback exchange.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/c/probe_selftest.c" "$ROOT/src/v5probe/probe_core.c" \
    -o "$OUT/probe_selftest"
"$OUT/probe_selftest"

# The daemon leg: argv, notes and exit code, with nothing listening. The
# success path needs a real resolver and a real sshd and is proved on the box
# (its two health rows) - this leg proves a failed probe is data, not a crash.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_ipc.c" -o "$OUT/v5ipc_probe.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_util.c" -o "$OUT/v5util_probe.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_json.c" -o "$OUT/v5json_probe.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/src/v5probe/v5probe.c" "$ROOT/src/v5probe/probe_core.c" \
    "$OUT/v5ipc_probe.o" "$OUT/v5util_probe.o" "$OUT/v5json_probe.o" -o "$OUT/v5probe"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM

run_once() {
    "$OUT/v5probe" --once --dns-host 127.0.0.1 --dns-port 65531 \
        --ssh-host 127.0.0.1 --ssh-port 65531 --timeout-ms 300 \
        --interval-ms 5000 --dns-name "${1:-v5-lg6151m}" \
        --state-socket "$WORK/never.sock" --log-socket "$WORK/never.log"
}

if run_once >"$WORK/none.out" 2>&1; then :; else
    echo "FAIL: a failed probe must exit 0 (it is data, not an error)"
    cat "$WORK/none.out"
    exit 1
fi
grep -q 'svc.dns_answers=0' "$WORK/none.out" || {
    echo "FAIL: a closed DNS port did not read 0"
    cat "$WORK/none.out"
    exit 1
}
grep -q 'svc.ssh_banner=0' "$WORK/none.out" || {
    echo "FAIL: a closed SSH port did not read 0"
    cat "$WORK/none.out"
    exit 1
}

# A name the encoder refuses is its own note, and it must not look like a
# listener failure that never sent anything.
if run_once "not a name" >"$WORK/name.out" 2>&1; then :; else
    echo "FAIL: an unencodable name must not change the exit code"
    cat "$WORK/name.out"
    exit 1
fi
grep -q 'svc.dns_answers=0 (name)' "$WORK/name.out" || {
    echo "FAIL: an unencodable name was not reported as 'name'"
    cat "$WORK/name.out"
    exit 1
}

# The SSH port is S40ssh's to move (ssh.conf), and it publishes the port it
# serves in /run/v5/ssh.port. Without --ssh-port the probe follows that file,
# so a box on another port is not read as down and restarted for it.
printf '65531\n' > "$WORK/ssh.port"
"$OUT/v5probe" --once --dns-host 127.0.0.1 --dns-port 65531 --ssh-host 127.0.0.1 \
    --ssh-port-file "$WORK/ssh.port" --timeout-ms 300 --interval-ms 5000 \
    --dns-name v5-lg6151m --state-socket "$WORK/never.sock" \
    --log-socket "$WORK/never.log" >"$WORK/port.out" 2>&1 || {
    echo "FAIL: a moved SSH port must not fail the daemon"
    cat "$WORK/port.out"
    exit 1
}
grep -q 'ssh port 65531' "$WORK/port.out" || {
    echo "FAIL: the probe did not follow the published SSH port"
    cat "$WORK/port.out"
    exit 1
}
grep -q 'svc.ssh_banner=0' "$WORK/port.out" || {
    echo "FAIL: a closed, published SSH port did not read 0"
    cat "$WORK/port.out"
    exit 1
}

echo "test_v5probe_cli: 8 checks, 0 failures"

# --- the access and gadget legs (2026-11-25) -------------------------------
# The wifi reader talks hostapd's control protocol and the gadget reader walks
# configfs; both are proved here against a socket and a fake tree, so a broken
# client fails on the workstation instead of as a red row on the box.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/c/probe_fake_hostapd.c" -o "$OUT/probe_fake_hostapd"

mkdir -p "$WORK/hostapd" "$WORK/net/wlan0" "$WORK/net/usb0" "$WORK/net/usb1" \
    "$WORK/gadget/g1/functions/ncm.usb0" "$WORK/gadget/g1/functions/ecm.usb0" \
    "$WORK/udc/11201000.usb"
printf '11201000.usb\n' > "$WORK/gadget/g1/UDC"
printf 'usb0\n' > "$WORK/gadget/g1/functions/ncm.usb0/ifname"
printf 'usb1\n' > "$WORK/gadget/g1/functions/ecm.usb0/ifname"
printf 'configured\n' > "$WORK/udc/11201000.usb/state"

"$OUT/probe_fake_hostapd" "$WORK/hostapd/wlan0" 3 1 &
srv=$!
i=0
while [ ! -S "$WORK/hostapd/wlan0" ] && [ "$i" -lt 50 ]; do
    sleep 0.1
    i=$((i + 1))
done

access_once() {
    "$OUT/v5probe" --once --dns-host 127.0.0.1 --dns-port 65531 \
        --ssh-host 127.0.0.1 --ssh-port 65531 --timeout-ms 300 \
        --interval-ms 5000 --state-socket "$WORK/never.sock" \
        --log-socket "$WORK/never.log" "$@"
}

if ! access_once --hostapd-dir "$WORK/hostapd" --sys-net "$WORK/net" \
    --gadget-dir "$WORK/gadget" --udc-dir "$WORK/udc" >"$WORK/access.out" 2>&1; then
    echo "FAIL: the access leg must not fail the daemon"
    cat "$WORK/access.out"
    kill "$srv" 2>/dev/null || true
    exit 1
fi
kill "$srv" 2>/dev/null || true
wait "$srv" 2>/dev/null || true

grep -q 'wifi bss=1 enabled=1 clients=1 mlo=0 ap=1 (none)' "$WORK/access.out" || {
    echo "FAIL: an answering BSS did not read ap=1 with one client"
    cat "$WORK/access.out"
    exit 1
}
grep -q 'usb gadgets=1 bound=1 functions=2 wired=2 link=1 gadget=1' "$WORK/access.out" || {
    echo "FAIL: a bound gadget with two wired functions did not read gadget=1"
    cat "$WORK/access.out"
    exit 1
}

# Nothing there: the claims say why they are down, and MLO reads 0 because the
# MLD netdev does not exist.
access_once --hostapd-dir "$WORK/absent" --sys-net "$WORK/net" \
    --gadget-dir "$WORK/absent" --udc-dir "$WORK/absent" >"$WORK/absent.out" 2>&1 || true
grep -q 'ap=0 (no-bss)' "$WORK/absent.out" || {
    echo "FAIL: no BSS must read ap=0 (no-bss)"
    cat "$WORK/absent.out"
    exit 1
}
grep -q 'gadget=0 (no-gadget)' "$WORK/absent.out" || {
    echo "FAIL: no gadget must read gadget=0 (no-gadget)"
    cat "$WORK/absent.out"
    exit 1
}

# A UDC that no host has enumerated is link=0, and that is not a failure: no
# cable is the normal state of this box.
printf 'not attached\n' > "$WORK/udc/11201000.usb/state"
access_once --hostapd-dir "$WORK/absent" --sys-net "$WORK/net" \
    --gadget-dir "$WORK/gadget" --udc-dir "$WORK/udc" >"$WORK/unplugged.out" 2>&1 || true
grep -q 'link=0 gadget=1' "$WORK/unplugged.out" || {
    echo "FAIL: an unplugged gadget must be link=0 gadget=1"
    cat "$WORK/unplugged.out"
    exit 1
}

echo "test_v5probe_access: 4 checks, 0 failures"

