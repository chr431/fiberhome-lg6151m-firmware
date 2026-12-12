#!/bin/sh
# Build and run the hardware-surface core tests: LED policy (the Reset key's
# panel included, ADR-0043), the key's own gesture, fan/thermal judgement,
# SNTP decision.
# Usage: tests/unit/c/run_hw_surface_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/lg6151m-led -I$ROOT/src/lg6151m-hwmon -I$ROOT/src/v5timed -I$ROOT/src/lg6151m-keyd"

mkdir -p "$OUT"

"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-led/lg6151m-led_core.c" -o "$OUT/v5led_core.o"
"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-hwmon/hwmon_core.c" -o "$OUT/hwmon_core.o"
"$CC" $CFLAGS $INC -c "$ROOT/src/v5timed/time_core.c" -o "$OUT/time_core.o"
"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-keyd/key_core.c" -o "$OUT/key_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_hw_surface.c" \
    "$OUT/v5led_core.o" "$OUT/hwmon_core.o" "$OUT/time_core.o" \
    -o "$OUT/test_hw_surface"
# The Reset key's gesture (ADR-0043): every shape of a press, as pure logic.
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_key.c" "$OUT/key_core.o" -o "$OUT/test_key"
"$OUT/test_hw_surface"
"$OUT/test_key"
