#!/bin/sh
# Build and run the plugin redaction tests (ADR-0054, the design's sections 10
# and 15): a secret and the forms a portal asks for never reach a text the
# runner writes - a log line, a failure's reason, a plan's note - and a cut
# falls only after the redaction. The three encodings the forms are made with
# (v5codec) are checked here by themselves.
# Usage: tests/unit/c/run_pluginredact_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink"

mkdir -p "$OUT"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_pluginredact.c" "$ROOT/src/v5uplink/pluginredact.c" \
    "$ROOT/src/common/lg_codec.c" -o "$OUT/test_pluginredact"

"$OUT/test_pluginredact"
