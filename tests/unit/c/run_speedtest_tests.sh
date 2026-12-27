#!/bin/sh
# Build and run lg6151m-speedtestd host unit tests (test_speedtest_core) and
# link the full daemon binary with -Werror for integration testing.
# Usage: tests/unit/c/run_speedtest_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror -Wformat=2 -Wformat-security -Wstrict-prototypes -Wundef}
INC="-I$ROOT/src/lg6151m-speedtestd"

mkdir -p "$OUT"
trap 'rm -f "$OUT/speedtest_core.o.tmp.$$" "$OUT/test_speedtest_core.tmp.$$" "$OUT/lg6151m-speedtestd.tmp.$$"' EXIT

SAN_FLAGS=""
if printf 'int main(void){return 0;}\n' | "$CC" -fsanitize=address,undefined -x c - -o "$OUT/.asan_probe.$$" >/dev/null 2>&1; then
    rm -f "$OUT/.asan_probe.$$"
    SAN_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
fi

# shellcheck disable=SC2086
"$CC" $CFLAGS $SAN_FLAGS $INC -c "$ROOT/src/lg6151m-speedtestd/speedtest_core.c" -o "$OUT/speedtest_core.o.tmp.$$"
# shellcheck disable=SC2086
"$CC" $CFLAGS $SAN_FLAGS $INC "$ROOT/tests/unit/c/test_speedtest_core.c" "$OUT/speedtest_core.o.tmp.$$" -lm -o "$OUT/test_speedtest_core.tmp.$$"
"$OUT/test_speedtest_core.tmp.$$"
mv -f "$OUT/speedtest_core.o.tmp.$$" "$OUT/speedtest_core.o"
mv -f "$OUT/test_speedtest_core.tmp.$$" "$OUT/test_speedtest_core"

# Build the full daemon binary with strict warnings and OpenSSL linking.
# Swap atomically so parallel pytest workers never hit ETXTBSY or partial writes.
# shellcheck disable=SC2086
"$CC" $CFLAGS $SAN_FLAGS -pthread $INC \
    "$ROOT/src/lg6151m-speedtestd/speedtest_core.c" \
    "$ROOT/src/lg6151m-speedtestd/lg6151m-speedtestd.c" \
    -o "$OUT/lg6151m-speedtestd.tmp.$$" -lssl -lcrypto
mv -f "$OUT/lg6151m-speedtestd.tmp.$$" "$OUT/lg6151m-speedtestd"
