#!/bin/sh
# Build and run the v5modemd policy test: the supervised-redial decision.
# Usage: tests/unit/c/run_v5modemd_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/lg6151m-modemd"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/lg6151m-modemd/modem_fsm.c" -o "$OUT/modem_fsm.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_modem_keep.c" "$OUT/modem_fsm.o" \
    -o "$OUT/test_modem_keep"
"$OUT/test_modem_keep"
