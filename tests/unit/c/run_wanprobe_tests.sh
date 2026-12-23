#!/bin/sh
# Build and run the wanprobe pure logic host tests (test_wanprobe).
# Usage: tests/unit/c/run_wanprobe_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/lg6151m-wanprobe"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-wanprobe/wanprobe_core.c" -o "$OUT/wanprobe_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_wanprobe_core.c" "$OUT/wanprobe_core.o" -o "$OUT/test_wanprobe"
"$OUT/test_wanprobe"
