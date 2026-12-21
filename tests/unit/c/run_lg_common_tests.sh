#!/bin/sh
# Build and run host unit tests for src/common/{lg_util,lg_json,lg_sink_v6}.
# Usage: tests/unit/c/run_lg_common_tests.sh [cc]
set -eu

ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -DLG_SINK_V6 \
    "$ROOT/tests/unit/c/test_lg_common.c" \
    "$ROOT/src/common/lg_util.c" \
    "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/common/lg_sink_v6.c" \
    -o "$OUT/test_lg_common"
"$OUT/test_lg_common"
