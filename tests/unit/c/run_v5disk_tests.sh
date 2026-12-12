#!/bin/sh
# Build and run the v5disk policy test: caps, keep_newest, pins, reserve, claims.
# Usage: tests/unit/c/run_v5disk_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/v5disk -I$ROOT/src/common"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5disk/storage_core.c" -o "$OUT/storage_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_util.c" -o "$OUT/v5util_store.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_v5disk.c" "$OUT/storage_core.o" \
    "$OUT/v5util_store.o" -o "$OUT/test_v5disk"

# The open-handle scan has its own venue (a fake /proc tree under mkdtemp).
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5disk/open_files.c" -o "$OUT/open_files.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_open_files.c" "$OUT/open_files.o" \
    "$OUT/v5util_store.o" -o "$OUT/test_open_files"
"$OUT/test_open_files"
# The policy test reads the real budget table.
"$OUT/test_v5disk" "$ROOT/configs/storage/classes.tsv"

# The journal is what makes a deletion reviewable after the fact.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5disk/journal.c" -o "$OUT/journal.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_journal.c" "$OUT/journal.o" \
    "$OUT/v5util_store.o" -o "$OUT/test_journal"
"$OUT/test_journal"

# A pin is a promise: it is written, fsynced, and read back.
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5disk/pin_file.c" -o "$OUT/pin_file.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_pin_file.c" "$OUT/pin_file.o" \
    "$OUT/storage_core.o" "$OUT/v5util_store.o" -o "$OUT/test_pin_file"
"$OUT/test_pin_file"