#!/bin/sh
# Compile the real v5wdog and wdog_stage_test with a host C compiler, and run
# the test against that binary.
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)"
CC="${CC:-cc}"
OUT_DIR="${OUT:-/tmp}"
mkdir -p "$OUT_DIR"
BIN="$OUT_DIR/v5wdog-under-test"
TEST="$OUT_DIR/wdog_stage_test"

$CC -std=c11 -Wall -Wextra -Werror -O2 -Isrc/v5wdog -Isrc/common \
    src/v5wdog/wdog_core.c \
    src/v5wdog/v5wdog.c \
    src/common/lg_util.c \
    -o "$BIN"

$CC -std=c11 -Wall -Wextra -Werror -O2 -Isrc/common \
    tests/c/wdog_stage_test.c \
    src/common/lg_util.c \
    -o "$TEST"

"$TEST" "$BIN"
