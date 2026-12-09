#!/bin/sh
# Build and check v5sha256, the update chain's hasher (ADR-0025).
#
# The tool is judged against sha256sum on the same bytes at every size where a
# buffer boundary can land (0, 1, 63/65, 4095/4097, 65535/65537 and a whole
# file), because the AF_ALG protocol is where the first version went wrong: a
# write() without MSG_MORE starts a NEW request in algif_hash, so a multi-chunk
# hash silently became "the digest of the last chunk" (caught here 2026-11-20,
# not on the box). Two fixed vectors are checked against their published
# digests as well, so a broken reference cannot agree with a broken tool.
#
# Usage: tests/unit/c/run_v5sha_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}

mkdir -p "$OUT"
BIN=$OUT/v5sha256
# shellcheck disable=SC2086
"$CC" $CFLAGS -o "$BIN" "$ROOT/src/v5sha/v5sha.c"

W=$OUT/v5sha-work
rm -rf "$W"
mkdir -p "$W"

checks=0
fails=0
ok() { checks=$((checks + 1)); }
bad() { checks=$((checks + 1)); fails=$((fails + 1)); printf 'FAIL %s\n' "$*"; }

# A kernel without CONFIG_CRYPTO_USER_API_HASH makes the tool exit 3; this
# venue then cannot judge it at all, and says so instead of passing.
rc=0
"$BIN" "$ROOT/VERSION" >/dev/null 2>"$W/err" || rc=$?
case "$rc" in
    0) ;;
    3) printf 'test_v5sha: SKIP no AF_ALG here\n'; exit 0 ;;
    *) printf 'test_v5sha: FAIL tool exited %s: %s\n' "$rc" "$(cat "$W/err")"; exit 1 ;;
esac

: > "$W/empty"
printf 'abc' > "$W/abc"
dd if=/dev/urandom of="$W/rand" bs=1024 count=200 2>/dev/null

ref() { head -c "$2" "$1" | sha256sum | awk '{print $1}'; }

check_extent() { # file size
    want=$(ref "$1" "$2")
    got=$("$BIN" "$1" "$2") || got="exit $?"
    if [ "$got" = "$want" ]; then ok; else bad "extent $2 of $(basename "$1"): got $got want $want"; fi
}

check_whole() { # file
    want=$(sha256sum "$1" | awk '{print $1}')
    got=$("$BIN" "$1") || got="exit $?"
    if [ "$got" = "$want" ]; then ok; else bad "whole $(basename "$1"): got $got want $want"; fi
}

check_digest() { # file size expected label
    got=$("$BIN" "$1" "$2") || got="exit $?"
    if [ "$got" = "$3" ]; then ok; else bad "$4: got $got want $3"; fi
}

EMPTY=e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
ABC=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad

check_digest "$W/empty" 0 "$EMPTY" "known digest of no bytes"
check_digest "$W/abc" 3 "$ABC" "known digest of abc"
check_whole "$W/empty"
check_whole "$W/abc"
check_whole "$W/rand"

for size in 1 63 64 65 4095 4096 4097 65535 65536 65537 131072; do
    check_extent "$W/rand" "$size"
done
check_extent "$W/rand" 0
check_extent "$W/abc" 2

# A short extent is an error with no digest on stdout: a hash over less data
# than asked for is a wrong answer dressed as a right one.
rc=0
out=$("$BIN" "$W/abc" 4 2>"$W/err") || rc=$?
if [ "$rc" = 1 ] && [ -z "$out" ] && grep -q "short extent" "$W/err"; then ok
else bad "short extent: rc=$rc out='$out' err=$(cat "$W/err")"; fi

# Usage and I/O errors keep their own exit codes.
for want_rc in 1 2 2; do :; done
rc=0; "$BIN" >/dev/null 2>&1 || rc=$?
[ "$rc" = 2 ] && ok || bad "no arguments: rc=$rc (want 2)"
rc=0; "$BIN" "$W/abc" 3 4 >/dev/null 2>&1 || rc=$?
[ "$rc" = 2 ] && ok || bad "too many arguments: rc=$rc (want 2)"
rc=0; "$BIN" "$W/abc" twelve >/dev/null 2>&1 || rc=$?
[ "$rc" = 2 ] && ok || bad "bad count: rc=$rc (want 2)"
rc=0; "$BIN" "$W/no-such-file" >/dev/null 2>&1 || rc=$?
[ "$rc" = 1 ] && ok || bad "missing file: rc=$rc (want 1)"
rc=0; "$BIN" "$W" >/dev/null 2>&1 || rc=$?
[ "$rc" = 1 ] && ok || bad "directory: rc=$rc (want 1)"

rm -rf "$W"
printf 'test_v5sha: %d checks, %d failures\n' "$checks" "$fails"
[ "$fails" -eq 0 ]
