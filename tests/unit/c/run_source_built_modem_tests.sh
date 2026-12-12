#!/bin/sh
# Build and run source-built modem C host tests.
# Usage: tests/unit/c/run_source_built_modem_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/source-built-modem-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/libmipc -I$ROOT/src/lg6151m-modemd"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/lg6151m-modemd/nvram_ready.c" \
    "$ROOT/tests/unit/c/test_nvram_ready.c" \
    -o "$OUT/test_nvram_ready"
"$OUT/test_nvram_ready"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/libmipc/mipc_frame.c" \
    "$ROOT/src/libmipc/mipc_datacall.c" \
    "$ROOT/tests/unit/c/test_mipc_datacall.c" \
    -o "$OUT/test_mipc_datacall"
"$OUT/test_mipc_datacall"

# Test-only CLI compile path. The default command writes nothing and the
# explicit emitter requires both a caller-selected path and --allow-write.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC \
    "$ROOT/src/lg6151m-modemd/nvram_ready.c" \
    "$ROOT/src/lg6151m-modemd/nvram_ready_main.c" \
    -o "$OUT/nvram_ready"
if "$OUT/nvram_ready" --check >/dev/null 2>&1; then
    echo "nvram_ready default unexpectedly allowed"
    exit 1
fi
"$OUT/nvram_ready" --nvram-view-present --protect-view-present \
    --ccci-device-present --image-evidence --rpcd-ready --md1-state 3 \
    --check >/dev/null
echo "nvram_ready CLI: read-only default verified"
