#!/bin/sh
# Build the GUI daemon and the uplink runner, and drive the engine's `uplink`
# domain over real sockets (tests/unit/webd_uplink_test.py): the document and
# its secrets, the owner's refusals, the address path, the verify, and the
# confirm window of ADR-0055 - on what lands on the disk.
#
# The daemon's sources are the ones every socket suite builds
# (tests/unit/_c_suite.py's WebdBuild); the runner links OpenSSL for its
# broker, so a venue with none cannot build it (need: openssl) and the suite
# says so instead of passing.
#
# The run ends with ADR-0034's contract for a trial's jobs, which needs the
# address path to take longer than the 15 s web.serve allows: UPLINK_TEST_SLOW_S
# is those seconds, 16 unless the caller says otherwise (0: the section is
# skipped, for a quick look at the rest).
# Usage: tests/unit/c/run_webd_uplink_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
UPLINK_TEST_SLOW_S=${UPLINK_TEST_SLOW_S-16}
export UPLINK_TEST_SLOW_S
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}

. "$ROOT/tests/unit/c/openssl_flags.sh"
if ! openssl_flags; then
    printf 'test_webd_uplink: SKIP the venue has no OpenSSL for the broker in v5uplink (need: openssl)\n'
    printf 'test_webd_uplink: 0 checks, 0 failures\n'
    exit 0
fi

mkdir -p "$OUT"
WEBD_SOURCES=$(cd "$ROOT" && python3 -c 'import sys; sys.path.insert(0, "tests/unit"); from _c_suite import WebdBuild; print(" ".join(WebdBuild.SOURCES))')
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" -I"$ROOT/src/v5webd" -I"$ROOT/src/v5cfg" \
    -o "$OUT/v5webd-uplink" $WEBD_SOURCES -lssl -lcrypto &
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$ROOT/src/common" -I"$ROOT/src/v5netd" -I"$ROOT/src/v5uplink" \
    "$ROOT/src/v5uplink/v5uplink.c" "$ROOT/src/v5uplink/uplinkdoc.c" \
    "$ROOT/src/v5uplink/uplinkplan.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginsandbox.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" "$ROOT/src/v5uplink/pluginredact.c" \
    "$ROOT/src/v5uplink/pluginbroker.c" "$ROOT/src/common/lg_codec.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_ipc.c" \
    "$ROOT/src/common/lg_json.c" $SSL_CFLAGS $SSL_LIBS -o "$OUT/v5uplink-uplink" &
wait
python3 "$ROOT/tests/unit/webd_uplink_test.py" "$OUT/v5webd-uplink" "$OUT/v5uplink-uplink"
