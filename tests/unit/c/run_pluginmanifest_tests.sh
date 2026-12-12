#!/bin/sh
# Build and run the plugin manifest's unit test: every rule of the plugin
# design's section 2, the settings judged by a manifest, a secret's text, and
# a Lua file's name.
# Usage: tests/unit/c/run_pluginmanifest_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink"

mkdir -p "$OUT"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_pluginmanifest.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" "$ROOT/src/v5netd/netjson.c" \
    "$ROOT/src/common/lg_util.c" -o "$OUT/test_pluginmanifest"
"$OUT/test_pluginmanifest"
