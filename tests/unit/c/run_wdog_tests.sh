#!/bin/sh
# Compile and run wdog_selftest with a host C compiler.
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)"
CC="${CC:-cc}"
OUT_DIR="${OUT:-/tmp}"
mkdir -p "$OUT_DIR"
BIN="$OUT_DIR/wdog_selftest"

$CC -std=c11 -Wall -Wextra -Werror -O2 \
    -Isrc/v5wdog \
    tests/c/wdog_selftest.c \
    src/v5wdog/wdog_core.c \
    -o "$BIN"

"$BIN"
