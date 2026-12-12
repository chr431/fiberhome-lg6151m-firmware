#!/bin/sh
# Build v5fan and run the real binary against a fake sysfs tree, so the
# discovery, the write sequence and the stop are proved on the host, not first
# on a device: the fitted fan is found by its tachometer and the zone by its
# name, every duty is read back, the two measured levels are the ladder's
# top, a clean stop restores the boot speed, and a board without a tach fan is
# left alone.
# Usage: tests/unit/c/run_fan_stage_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/lg6151m-fan -I$ROOT/src/common"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-fan/fan_core.c" -o "$OUT/fan_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_ipc.c" -o "$OUT/v5ipc_fan.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_sink_v5.c" -o "$OUT/lg_sink_v5_fan.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_json.c" -o "$OUT/v5json_fan.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_util.c" -o "$OUT/v5util_fan.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-fan/lg6151m-fan.c" -o "$OUT/v5fan_main.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS "$OUT/v5fan_main.o" "$OUT/fan_core.o" "$OUT/v5ipc_fan.o" "$OUT/lg_sink_v5_fan.o" \
    "$OUT/v5json_fan.o" "$OUT/v5util_fan.o" -o "$OUT/v5fan"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM

# hwmon1 is the tach-less node and sorts first: the daemon must skip it.
mkdir -p "$WORK/hwmon/hwmon1" "$WORK/hwmon/hwmon0" "$WORK/thermal/thermal_zone1" \
    "$WORK/thermal/thermal_zone0" "$WORK/quiet"
printf 'pwmfan\n' > "$WORK/hwmon/hwmon1/name"
printf '100\n' > "$WORK/hwmon/hwmon1/pwm1"
printf 'pwmfan\n' > "$WORK/hwmon/hwmon0/name"
printf '100\n' > "$WORK/hwmon/hwmon0/pwm1"
printf '2592\n' > "$WORK/hwmon/hwmon0/fan1_input"
# A zone that is not soc_max, and hot: it must never be the input.
printf 'cpu_little0\n' > "$WORK/thermal/thermal_zone1/type"
printf '99000\n' > "$WORK/thermal/thermal_zone1/temp"
printf 'soc_max\n' > "$WORK/thermal/thermal_zone0/type"
# A board with only the tach-less fan.
mkdir -p "$WORK/quiet/hwmon0"
printf 'pwmfan\n' > "$WORK/quiet/hwmon0/name"
printf '100\n' > "$WORK/quiet/hwmon0/pwm1"

FAN="$WORK/hwmon/hwmon0"
ZONE="$WORK/thermal/thermal_zone0/temp"
# shellcheck disable=SC2086
COMMON="--thermal-root $WORK/thermal --hwmon-root $WORK/hwmon --conf $WORK/fan.conf \
--beat $WORK/fan.beat --state-socket $WORK/none.sock --log-socket $WORK/none.sock"

checks=0
fail() {
    echo "FAIL: $1"
    exit 1
}
expect() { # $1 = what, $2 = the value, $3 = what was read
    checks=$((checks + 1))
    [ "$2" = "$3" ] || fail "$1: want '$2', read '$3'"
}
# shellcheck disable=SC2086
run_once() { # $1 = soc_max temp (millidegrees)
    printf '%s\n' "$1" > "$ZONE"
    printf '100\n' > "$FAN/pwm1"
    "$OUT/v5fan" --once $COMMON > "$WORK/once.out" 2>&1
}

printf 'mode=performance\n' > "$WORK/fan.conf"

run_once 56000 || fail "a level-1 pass must exit 0"
expect "56 C is level 1" "60" "$(cat "$FAN/pwm1")"
grep -q 'temp=56000 level=1 pwm=60 read=60 write_ok=1 mode=performance' "$WORK/once.out" \
    || fail "the once line does not say what happened: $(cat "$WORK/once.out")"
grep -q "fan=$FAN/pwm1" "$WORK/once.out" || fail "the tach fan was not the one chosen"
grep -q "zone=$ZONE" "$WORK/once.out" || fail "soc_max was not the zone chosen"
checks=$((checks + 3))

# The boot duty (100) is no level of the ladder: a daemon that finds it writes
# the ladder's duty even when that is off.
run_once 54999
expect "54.999 C is off, from the boot duty" "0" "$(cat "$FAN/pwm1")"
run_once 79000
expect "79 C is level 5: the vendor's top" "140" "$(cat "$FAN/pwm1")"
run_once 85000
expect "85 C is level 6" "180" "$(cat "$FAN/pwm1")"
run_once 91000
expect "91 C is level 7" "230" "$(cat "$FAN/pwm1")"
run_once 67000
expect "67 C is level 3" "105" "$(cat "$FAN/pwm1")"

printf 'mode=silent\n' > "$WORK/fan.conf"
run_once 60000
expect "silent is off at 60 C" "0" "$(cat "$FAN/pwm1")"
run_once 61000
expect "silent level 1 at 61 C" "60" "$(cat "$FAN/pwm1")"

printf 'mode=turbo\n' > "$WORK/fan.conf"
run_once 61000
expect "an unknown mode is the default" "85" "$(cat "$FAN/pwm1")"
printf 'mode=performance\n' > "$WORK/fan.conf"

rm -f "$ZONE"
printf '100\n' > "$FAN/pwm1"
"$OUT/v5fan" --once $COMMON > "$WORK/once.out" 2>&1 || fail "no reading must not fail"
expect "no reading goes to the top level" "230" "$(cat "$FAN/pwm1")"
grep -q 'temp=-1 level=7' "$WORK/once.out" || fail "the once line does not show the missing reading"
checks=$((checks + 1))
printf 'soc_max\n' > "$WORK/thermal/thermal_zone0/type"
printf '56000\n' > "$ZONE"

# The loop and the clean stop: the daemon settles the fan, stamps its beat,
# and a SIGTERM puts the boot speed back.
printf '100\n' > "$FAN/pwm1"
rm -f "$WORK/fan.beat"
# shellcheck disable=SC2086
"$OUT/v5fan" --interval-ms 1000 $COMMON > "$WORK/loop.out" 2>&1 &
pid=$!
sleep 2
kill -0 "$pid" 2>/dev/null || fail "the daemon left the loop early: $(cat "$WORK/loop.out")"
expect "the loop settled the fan" "60" "$(cat "$FAN/pwm1")"
[ -e "$WORK/fan.beat" ] || fail "the beat file was never touched"
checks=$((checks + 1))
kill -TERM "$pid"
wait "$pid" || fail "a clean stop must exit 0"
expect "a clean stop restores the boot speed" "100" "$(cat "$FAN/pwm1")"

# A board with no tach fan: nothing is driven and the service row sees it.
if "$OUT/v5fan" --once --thermal-root "$WORK/thermal" --hwmon-root "$WORK/quiet" \
        --conf "$WORK/fan.conf" --beat "$WORK/fan.beat" --state-socket "$WORK/none.sock" \
        --log-socket "$WORK/none.sock" > "$WORK/quiet.out" 2>&1; then
    fail "a board without a tach fan must exit non-zero"
fi
expect "the tach-less fan is left alone" "100" "$(cat "$WORK/quiet/hwmon0/pwm1")"
checks=$((checks + 1))

echo "test_fan_stage: $checks checks, 0 failures"
