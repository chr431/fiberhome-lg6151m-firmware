#!/bin/sh
# Build and run the uplinkdoc host test: the link document's rules, no kernel.
# Usage: tests/unit/c/run_uplinkdoc_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/v5uplink -I$ROOT/src/v5netd"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5uplink/uplinkplan.c" -o "$OUT/uplinkplan.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5uplink/uplinkdoc.c" -o "$OUT/uplinkdoc.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5netd/netjson.c" -o "$OUT/netjson.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_uplinkdoc.c" "$OUT/uplinkdoc.o" \
    "$OUT/uplinkplan.o" "$OUT/netjson.o" -o "$OUT/test_uplinkdoc"
"$OUT/test_uplinkdoc"
