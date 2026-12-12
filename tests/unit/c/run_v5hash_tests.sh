#!/bin/sh
# Build and run the v5hash unit test: MD5, SHA-1, SHA-256 and HMAC against
# their published vectors.
# Usage: tests/unit/c/run_v5hash_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}

mkdir -p "$OUT"
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" "$ROOT/tests/unit/c/test_v5hash.c" \
    "$ROOT/src/common/lg_hash.c" -o "$OUT/test_v5hash"
"$OUT/test_v5hash"
