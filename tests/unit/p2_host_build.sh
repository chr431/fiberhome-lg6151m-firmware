#!/bin/sh
# Build the P2 host test binaries: the services under test plus the C unit
# tests. Host-only (Linux/WSL); the aarch64 build is tools/build/build_services.sh.
#
# Content-addressed: with --cache=DIR the binaries land in DIR/<key>, where the
# key is a hash of every source file this build reads, the flags, the include
# paths and the compiler's own version. Measured 2026-11-18: the build is 42.6 s
# of 22 serial cc invocations, and it is 0.1 s when nothing changed - which is
# what makes `make check-fast` a loop worth typing.
#
# usage: p2_host_build.sh [--cache=DIR] [OUT]
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CC="${CC:-cc}"
OUT=""
CACHE=""
for arg in "$@"; do
    case "$arg" in
        --cache=*) CACHE="${arg#--cache=}" ;;
        -*) echo "unknown option: $arg" >&2; exit 2 ;;
        *) OUT="$arg" ;;
    esac
done

CFLAGS="${CFLAGS:--std=c11 -Wall -Wextra -Werror -Os}"
INC="-I$ROOT/src/common -I$ROOT/src/v5state -I$ROOT/src/v5logd -I$ROOT/src/v5super -I$ROOT/src/v5health -I$ROOT/src/v5cfg -I$ROOT/src/v5ctl \
    -I$ROOT/src/lg6151m-led -I$ROOT/src/lg6151m-hwmon -I$ROOT/src/v5timed -I$ROOT/src/v5netd -I$ROOT/src/v5webd \
    -I$ROOT/src/lg6151m-keyd"

COMMON="src/common/lg_util.c src/common/lg_json.c src/common/lg_ipc.c src/common/lg_sink_v5.c src/common/lg_proc.c \
        src/common/lg_manifest.c src/common/lg_backoff.c"
CORES="src/v5state/v5state_core.c src/v5logd/v5logd_core.c src/v5super/v5super_core.c \
       src/v5health/v5health_core.c src/v5health/snapshot.c src/v5cfg/v5cfg_core.c"
PROGRAMS="src/v5state/v5state.c src/v5logd/v5logd.c src/v5super/v5super.c \
          src/v5health/v5health.c src/v5cfg/v5cfg.c src/v5ctl/v5ctl.c \
          src/lg6151m-led/lg6151m-led_core.c src/lg6151m-led/lg6151m-led.c \
          src/lg6151m-hwmon/hwmon_core.c src/lg6151m-hwmon/lg6151m-hwmon.c \
          src/v5timed/time_core.c src/v5timed/v5timed.c \
          src/v5netd/nl.c src/v5netd/netmodel.c src/v5netd/wanmode.c src/v5netd/eth_heal.c src/v5netd/netjson.c src/v5netd/probe.c src/v5netd/v5netd.c \
          src/v5webd/web_core.c src/v5webd/cred.c src/v5webd/reap.c src/v5webd/upstream.c src/v5webd/v5webd.c \
          src/lg6151m-keyd/key_core.c src/lg6151m-keyd/lg6151m-keyd.c \
          tests/unit/c/p2_unit.c"
ALL="$COMMON $CORES $PROGRAMS"

key() {
    {
        # shellcheck disable=SC2086
        ( cd "$ROOT" && sha256sum $ALL src/common/*.h )
        echo "$CFLAGS"
        echo "$INC" | sed "s#$ROOT#@#g"
        "$CC" --version | head -1
        sha256sum "$0" | cut -d' ' -f1
    } | sha256sum | cut -d' ' -f1
}

if [ -n "$CACHE" ]; then
    mkdir -p "$CACHE"
    KEY=$(key)
    OUT="$CACHE/$KEY"
    if [ -f "$OUT/.stamp" ] && [ "$(cat "$OUT/.stamp")" = "$KEY" ] && [ -x "$OUT/v5super" ]; then
        echo "P2 host binaries up to date in $OUT"
        echo "P2_OUT=$OUT"
        exit 0
    fi
fi
[ -n "$OUT" ] || { echo "give an output directory or --cache=DIR" >&2; exit 2; }

BUILD="$OUT.tmp.$$"
rm -rf "$BUILD"
mkdir -p "$BUILD/obj"

OBJ=""
pids=""
for rel in $COMMON $CORES; do
    obj="$BUILD/obj/$(basename "$rel" .c).o"
    # shellcheck disable=SC2086
    "$CC" $CFLAGS $INC -c "$ROOT/$rel" -o "$obj" &
    pids="$pids $!"
    OBJ="$OBJ $obj"
done
failed=0
for pid in $pids; do
    wait "$pid" || failed=1
done
[ "$failed" -eq 0 ] || { echo "a compile failed" >&2; rm -rf "$BUILD"; exit 1; }

link() {
    name="$1"
    shift
    # shellcheck disable=SC2086
    "$CC" $CFLAGS $INC -o "$BUILD/$name" $OBJ "$@"
}

link v5state "$ROOT/src/v5state/v5state.c"
link v5logd "$ROOT/src/v5logd/v5logd.c"
link v5super "$ROOT/src/v5super/v5super.c"
link v5health "$ROOT/src/v5health/v5health.c"
link v5cfg "$ROOT/src/v5cfg/v5cfg.c"
link v5ctl "$ROOT/src/v5ctl/v5ctl.c"
link v5led "$ROOT/src/lg6151m-led/lg6151m-led_core.c" "$ROOT/src/lg6151m-led/lg6151m-led.c"
link v5hwmon "$ROOT/src/lg6151m-hwmon/hwmon_core.c" "$ROOT/src/lg6151m-hwmon/lg6151m-hwmon.c"
link v5timed "$ROOT/src/v5timed/time_core.c" "$ROOT/src/v5timed/v5timed.c"
link v5netd "$ROOT/src/v5netd/nl.c" "$ROOT/src/v5netd/netmodel.c" \
    "$ROOT/src/v5netd/wanmode.c" "$ROOT/src/v5netd/eth_heal.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/v5netd/probe.c" "$ROOT/src/v5netd/v5netd.c"
link p2_unit "$ROOT/tests/unit/c/p2_unit.c"
link v5keyd "$ROOT/src/lg6151m-keyd/key_core.c" "$ROOT/src/lg6151m-keyd/lg6151m-keyd.c"

if [ -n "$CACHE" ]; then
    echo "$KEY" > "$BUILD/.stamp"
    if [ -d "$OUT" ]; then
        rm -rf "$BUILD"
    else
        mv "$BUILD" "$OUT"
    fi
else
    rm -rf "$OUT"
    mv "$BUILD" "$OUT"
fi

echo "built P2 host binaries in $OUT"
echo "P2_OUT=$OUT"
