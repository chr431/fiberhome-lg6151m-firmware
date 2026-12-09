#!/bin/sh
# Build and run the v5wifid host test: the nl80211 wire format, no kernel.
# Usage: tests/unit/c/run_v5wifid_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/v5wifi"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5wifi/wifi_nl.c" -o "$OUT/wifi_nl.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_v5wifid.c" "$OUT/wifi_nl.o" \
    -o "$OUT/test_v5wifid"
"$OUT/test_v5wifid"
