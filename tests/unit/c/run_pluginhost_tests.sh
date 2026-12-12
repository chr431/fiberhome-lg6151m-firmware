#!/bin/sh
# Build and run the plugin host's tests, bare (ADR-0054, the design's sections
# 3, 6 and 11): the Lua surface, the two budgets that are the host's own, the
# v5 table and the protocol's client side. The host is started on a channel
# the way the runner starts it, but without the sandbox - that has its own
# suite (run_plugin_sandbox_tests.sh).
#
# test_pluginhost.c plays the runner: it answers each call as its case says
# and judges what the host said, in what order, and how it ended. The scripts
# are packages under tests/unit/c/plugin_cases/, a directory to a case.
#
# The budget cases pass small limits in the start record and assert the name
# each one ends with; no case asserts a time.
# Usage: tests/unit/c/run_pluginhost_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink -I$ROOT/src/v5plugin"

# A venue without a Lua for the host cannot judge it, and says so instead of
# passing (the ledger names the need: lua).
. "$ROOT/tests/unit/c/lua_flags.sh"
if ! lua_flags; then
    printf 'test_pluginhost: SKIP the venue has no Lua 5.4 for the host (need: lua)\n'
    printf 'test_pluginhost: 0 checks, 0 failures\n'
    exit 0
fi

mkdir -p "$OUT"
stage=$(mktemp -d "${TMPDIR:-/tmp}/plugin-host.XXXXXX")
trap 'rm -rf "$stage"' EXIT
lua_stage "$stage"
# The host as the image builds it, for this workstation.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/src/v5plugin/pluginhost.c" "$ROOT/src/v5plugin/pluginv5.c" \
    "$ROOT/src/v5uplink/pluginproto.c" "$ROOT/src/v5uplink/pluginseccomp.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" "$ROOT/src/v5netd/netjson.c" \
    "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_hash.c" "$ROOT/src/common/lg_codec.c" \
    $LUA_CFLAGS $LUA_LIBS -lm -o "$OUT/v5plugin-bare" &
host_pid=$!
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_pluginhost.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5netd/netjson.c" -o "$OUT/test_pluginhost" &
test_pid=$!
for pid in $host_pid $test_pid; do
    if ! wait "$pid"; then
        printf 'test_pluginhost: the build failed\n' >&2
        exit 1
    fi
done

"$OUT/test_pluginhost" "$OUT/v5plugin-bare" "$ROOT/tests/unit/c/plugin_cases"
