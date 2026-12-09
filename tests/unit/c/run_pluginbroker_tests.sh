#!/bin/sh
# Build and run the plugin broker's pure tests (ADR-0054, the design's section
# 9): every rule that is judged before a socket is made - the URL, the
# destination, the resolver's answer, the request the plugin wrote, the answer
# the far end sent - each refusal with the reason it is refused by; and, for
# eap (section 9.3), the frame the runner builds around a plugin's body and
# the frame from the wire that it judges before the plugin sees any of it.
#
# The half that speaks - a socket bound to the link's device, the link's own
# resolvers, TLS through the image's trust store, and the wire for EAPOL -
# needs a privileged venue, and is the network suite's
# (run_pluginbroker_net_tests.sh).
#
# The broker links OpenSSL for its TLS, as v5uplink does; a venue without it
# cannot build it, and says so (the ledger names the need: openssl).
# Usage: tests/unit/c/run_pluginbroker_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink"

. "$ROOT/tests/unit/c/openssl_flags.sh"
if ! openssl_flags; then
    printf 'test_pluginbroker: SKIP the venue has no OpenSSL for the broker (need: openssl)\n'
    printf 'test_pluginbroker: 0 checks, 0 failures\n'
    exit 0
fi

mkdir -p "$OUT"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_pluginbroker.c" "$ROOT/src/v5uplink/pluginbroker.c" \
    "$ROOT/src/v5netd/netjson.c" $SSL_CFLAGS $SSL_LIBS -o "$OUT/test_pluginbroker"
"$OUT/test_pluginbroker"
