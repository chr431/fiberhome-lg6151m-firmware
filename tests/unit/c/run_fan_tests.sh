#!/bin/sh
# Build and run the fan ladder's decision test (test_fan): every level, the
# hysteresis, no reading, silent, the duties and the read-back rule, with no
# hardware. The daemon itself is run_fan_stage_tests.sh's.
# Usage: tests/unit/c/run_fan_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/lg6151m-fan -I$ROOT/src/common"

mkdir -p "$OUT"

"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-fan/fan_core.c" -o "$OUT/fan_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_fan.c" "$OUT/fan_core.o" -o "$OUT/test_fan"
"$OUT/test_fan"
