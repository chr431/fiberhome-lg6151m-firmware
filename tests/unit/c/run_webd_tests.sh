#!/bin/sh
# Host unit tests for the v5web decision core, its credential record, its TLS
# unit and its waitpid() policy. No socket: the first two are pure, which is
# the whole point of splitting them out of v5webd.c. The files that do need a
# venue are exercised by tests/unit/test_v5webd.py; this script's own venue is
# a private mktemp directory (dev-loop.md section 1: a host test never writes a
# system path), removed on exit.
#
# It is run by tests/unit/test_webd_c.py, which is what puts it in the gate:
# until 2026-11-23 nothing called it.
set -eu
ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}"
CC="${CC:-cc}"
OUT="${OUT:-/tmp/v5web-core-test}"
OUT2="${OUT2:-/tmp/v5web-cred-test}"
OUT3="${OUT3:-/tmp/v5web-tls-test}"
INC="-I$ROOT/src/common -I$ROOT/src/v5webd"

case "$OUT" in
/tmp/*) VENUE=$(mktemp -d); trap 'rm -rf "$VENUE"' EXIT; OUT=$VENUE/core; OUT2=$VENUE/cred; OUT3=$VENUE/tls ;;
*) VENUE=$(dirname "$OUT") ;;
esac
OUT4=$VENUE/reap
OUT5=$VENUE/sshkeys
rm -f "$OUT" "$OUT2" "$OUT3" "$OUT4" "$OUT5"

# The four builds go in flight, and the binaries run in order: built one after
# another they were half of this suite's nine seconds (2026-11-28). A binary
# that did not appear is the build's failure, said by the compiler itself.
# web_core.c and cred.c link OpenSSL (-lcrypto) alongside the TLS unit (ADR-0028).
"$CC" -std=c11 -Wall -Wextra -Werror -O1 $INC -o "$OUT" \
    "$ROOT/tests/unit/c/test_web_core.c" "$ROOT/src/v5webd/web_core.c" \
    "$ROOT/src/v5webd/cred.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_json.c" \
    -lcrypto &

"$CC" -std=c11 -Wall -Wextra -Werror -O1 $INC -o "$OUT2" \
    "$ROOT/tests/unit/c/test_cred.c" "$ROOT/src/v5webd/cred.c" "$ROOT/src/common/lg_json.c" \
    -lcrypto &

# The TLS unit is not pure - it is OpenSSL's own shapes - so it links the host
# crypto stack. A venue without it says so instead of skipping silently.
"$CC" -std=c11 -Wall -Wextra -Werror -O1 $INC -o "$OUT3" \
    "$ROOT/tests/unit/c/test_tls.c" "$ROOT/src/v5webd/tls.c" "$ROOT/src/common/lg_util.c" \
    -lssl -lcrypto &

# The waitpid() policy runs against real children: a child that will not die
# must hold the caller for the grace and not for the boot (2026-11-23). That
# test waits out real grace periods, so it is the contracts tier's: REAP=1
# runs it (test_v5webd_contracts.py). The loop tier builds it and runs the
# three units that take no time to mean it.
"$CC" -std=c11 -Wall -Wextra -Werror -O1 $INC -o "$OUT4" \
    "$ROOT/tests/unit/c/test_reap.c" "$ROOT/src/v5webd/reap.c" &

# The authorized_keys line validator is pure: no socket, no venue.
"$CC" -std=c11 -Wall -Wextra -Werror -O1 $INC -o "$OUT5" \
    "$ROOT/tests/unit/c/test_sshkeys.c" "$ROOT/src/v5webd/sshkeys.c" &

wait
for binary in "$OUT" "$OUT2" "$OUT3" "$OUT4" "$OUT5"; do
    [ -x "$binary" ] || { echo "run_webd_tests: a build failed, $binary is missing" >&2; exit 1; }
done
"$OUT"
"$OUT2"
"$OUT3"
"$OUT5"
if [ "${REAP:-0}" = "1" ]; then
    "$OUT4"
fi
