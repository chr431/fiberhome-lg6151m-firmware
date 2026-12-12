#!/bin/sh
# Build and run the v5fw judgement test: every answer v5nft can give.
# Usage: tests/unit/c/run_v5fw_tests.sh [cc]
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${1:-${CC:-cc}}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
CFLAGS=${CFLAGS:--std=c11 -O1 -g -Wall -Wextra -Werror}
INC="-I$ROOT/src/v5fw -I$ROOT/src/common"

mkdir -p "$OUT"

# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5fw/fw_core.c" -o "$OUT/fw_core.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_json.c" -o "$OUT/v5json_fw.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$ROOT/tests/unit/c/test_v5fw.c" "$OUT/fw_core.o" \
    "$OUT/v5json_fw.o" -o "$OUT/test_v5fw"
"$OUT/test_v5fw"
# The daemon leg: v5fw --once against a fake v5nft, so the argv wiring, the
# judgement and the exit code are proved on the host, not first on a device.
# (The verdicts themselves are test_v5fw's business; this proves plumbing.)
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_ipc.c" -o "$OUT/v5ipc_fw.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/common/lg_util.c" -o "$OUT/v5util_fw.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC -c "$ROOT/src/v5fw/v5fw.c" -o "$OUT/v5fw_main.o"
# shellcheck disable=SC2086
"$CC" $CFLAGS $INC "$OUT/v5fw_main.o" "$OUT/fw_core.o" "$OUT/v5ipc_fw.o" \
    "$OUT/v5util_fw.o" "$OUT/v5json_fw.o" -o "$OUT/v5fw"

FAKE="$OUT/fake-v5nft"
cat > "$FAKE" <<'EOS'
#!/bin/sh
# A stand-in for /usr/sbin/v5nft: $FAKE_STATUS holds the JSON body to answer,
# $FAKE_STATUS_RC its exit code (the real status maps converged ? 0 : 1), and
# $FAKE_APPLIED is touched by the apply verb.
case "$1" in
    status) cat "${FAKE_STATUS:?}"; exit "${FAKE_STATUS_RC:-0}" ;;
    apply)  : > "${FAKE_APPLIED:?}"; exit 0 ;;
esac
echo "fake-v5nft: unknown verb $1" >&2
exit 2
EOS
chmod +x "$FAKE"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM
printf '%s' '{"nft_present":true,"table_present":true,"applied":false,"diff":{"converged":true}}' \
    > "$WORK/ok.json"
printf '%s' '{"nft_present":true,"table_present":true,"applied":false,"diff":{"converged":false}}' \
    > "$WORK/drift.json"
printf '%s' '{"nft_present":false,"table_present":false,"applied":false,"diff":{"converged":false}}' \
    > "$WORK/nonft.json"

run_once() {
    # $1 = status body, $2 = applied marker (may be empty)
    FAKE_STATUS="$1" FAKE_APPLIED="$2" "$OUT/v5fw" --once \
        --v5nft "$FAKE" --config "$WORK/nft.json" --nft "$WORK/nft" \
        --state-socket "$WORK/state.sock" --interval-ms 2000
}

if run_once "$WORK/ok.json" "$WORK/never" >"$WORK/ok.out" 2>&1; then :; else
    echo "FAIL: a converged set must exit 0"
    cat "$WORK/ok.out"
    exit 1
fi
grep -q 'ruleset ok' "$WORK/ok.out" || {
    echo "FAIL: a converged set did not say 'ruleset ok'"
    cat "$WORK/ok.out"
    exit 1
}
[ -e "$WORK/never" ] && { echo "FAIL: a converged set was re-applied"; exit 1; }

if run_once "$WORK/drift.json" "$WORK/applied" >"$WORK/drift.out" 2>&1; then
    echo "FAIL: a drifted set must exit non-zero"
    cat "$WORK/drift.out"
    exit 1
fi
[ -e "$WORK/applied" ] || { echo "FAIL: drift did not trigger an apply"; exit 1; }

# The leg this file owed (measured on the box 2026-11-19): the real v5nft
# status exits 1 to SAY "not converged", and the old spawn wrapper mapped any
# non-zero exit to "cannot run" - the daemon went blind exactly when drift
# existed, and every host fixture here exited 0, so only the box caught it.
# The body must be judged; the exit code must not become a spawn failure.
if FAKE_STATUS_RC=1 run_once "$WORK/drift.json" "$WORK/applied3" \
        >"$WORK/drift1.out" 2>&1; then
    echo "FAIL: a drifted set must exit non-zero even when status exits 1"
    cat "$WORK/drift1.out"
    exit 1
fi
[ -e "$WORK/applied3" ] || { echo "FAIL: exit-1 drift did not trigger an apply"; exit 1; }
if grep -q 'cannot run' "$WORK/drift1.out"; then
    echo "FAIL: an exit-1 status body was treated as a spawn failure"
    cat "$WORK/drift1.out"
    exit 1
fi

if run_once "$WORK/nonft.json" "$WORK/applied2" >"$WORK/nonft.out" 2>&1; then
    echo "FAIL: a missing nft binary must exit non-zero"
    exit 1
fi
[ -e "$WORK/applied2" ] && { echo "FAIL: no nft is not repairable"; exit 1; }
echo "test_v5fw_cli: 9 checks, 0 failures"