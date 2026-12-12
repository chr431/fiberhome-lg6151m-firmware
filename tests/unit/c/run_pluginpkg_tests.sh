#!/bin/sh
# Build the package check with the address sanitizer and run its unit test
# (tests/unit/c/test_pluginpkg.c): every refusal of the plugin design's
# section 1, named by its rule, under a libc that reads freed memory as the
# fault it is. Two of those refusals name an entry of the directory's walk,
# and an entry's name is the stream's to free: glibc keeps a freed page
# mapped, the box's musl does not (measured 2026-12-05), so the suite is
# worth what the sanitizer makes it.
# The need is measured first, by a program of no content (asan, in the
# ledger): a venue whose compiler cannot link the sanitizer says so instead
# of passing. A failure to build the suite itself is a failure.
# Usage: tests/unit/c/run_pluginpkg_tests.sh [cc]
set -eu

ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)}
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5uplink"

mkdir -p "$OUT"
# shellcheck disable=SC2086
if ! "$CC" $CFLAGS -fsanitize=address -x c -o "$OUT/test-pluginpkg.probe" - <<'EOF' 2>"$OUT/test-pluginpkg.need"
int main(void) { return 0; }
EOF
then
    printf 'test_pluginpkg: SKIP the venue cannot build with the address sanitizer (need: asan)\n'
    printf 'test_pluginpkg: 0 checks, 0 failures\n'
    exit 0
fi
rm -f "$OUT/test-pluginpkg.probe" "$OUT/test-pluginpkg.need"
# shellcheck disable=SC2086
"$CC" $CFLAGS -fsanitize=address $INC -o "$OUT/test-pluginpkg" \
    "$ROOT/tests/unit/c/test_pluginpkg.c" "$ROOT/src/v5uplink/pluginsandbox.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5netd/netjson.c" \
    "$ROOT/src/common/lg_util.c"
venue=$(mktemp -d "${TMPDIR:-/tmp}/pluginpkg.XXXXXX")
trap 'rm -rf "$venue"' EXIT
"$OUT/test-pluginpkg" "$venue"
