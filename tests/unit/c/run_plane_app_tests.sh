#!/bin/sh
# Build and run the ADR-0024 acceptance app against a built compatibility
# plane (checklist row 74). Proves the application side: libubox's uloop,
# libubus object registration, blobmsg replies - not just the ubus CLI.
#
# Venue: the aarch64 cross toolchain, qemu-aarch64-static, and a built plane
# (PLANE_PREFIX defaults to the build script's /root/plane-build/prefix,
# PLANE_OUT to its /root/plane-out staging tree). When the venue is absent
# the runner says so and exits 0; the Python wrapper turns that into a skip.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CROSS=${CROSS_BIN:-/root/aarch64-linux-musl-cross/bin}
CC=$CROSS/aarch64-linux-musl-gcc
QEMU=${QEMU:-$(command -v qemu-aarch64-static || true)}
PREFIX=${PLANE_PREFIX:-/root/plane-build/prefix}
PLANE=${PLANE_OUT:-/root/plane-out}
OUT=${OUT:-"$ROOT/_local/build/host-tests"}
T=$OUT/plane-app
# gnu11, not c11: libubox's uloop.h uses struct sigaction, which musl hides
# under a strict -std=c11. OpenWrt builds with gnu99; applications built
# against this plane must follow the same convention.
CFLAGS=${CFLAGS:--std=gnu11 -O1 -g -Wall -Wextra}

if [ ! -x "$CC" ] || [ -z "$QEMU" ] || [ ! -f "$PREFIX/include/libubus.h" ] \
   || [ ! -x "$PLANE/usr/sbin/ubusd" ]; then
    echo "PLANE_APP_SKIP: no venue (cross=$CC qemu=$QEMU prefix=$PREFIX)"
    exit 0
fi

mkdir -p "$T"
# shellcheck disable=SC2086
"$CC" $CFLAGS -I"$PREFIX/include" \
    "$ROOT/tests/unit/c/test_plane_app.c" \
    -L"$PREFIX/lib" -lubus -lubox -lblobmsg_json -ljson-c \
    -o "$T/plane_app"

SOCK=${TMPDIR:-/tmp}/plane-app.$$.sock
rm -f "$SOCK"
"$QEMU" -L "$PLANE" "$PLANE/usr/sbin/ubusd" -s "$SOCK" &
UBUSD=$!
trap 'kill $UBUSD 2>/dev/null || true' EXIT INT TERM

i=0
while [ ! -S "$SOCK" ] && [ "$i" -lt 50 ]; do
    sleep 0.1
    i=$((i + 1))
done
[ -S "$SOCK" ] || { echo "PLANE_APP_FAIL: ubusd never created the socket"; exit 1; }

UBUS_SOCKET="$SOCK" "$QEMU" -L "$PLANE" "$T/plane_app" &
APP=$!
trap 'kill $UBUSD $APP 2>/dev/null || true' EXIT INT TERM

# The app publishes at start; retry the call until the object answers.
i=0
ANSWER=""
while [ "$i" -lt 30 ]; do
    ANSWER=$("$QEMU" -L "$PLANE" "$PLANE/usr/bin/ubus" -s "$SOCK" \
        call plane.test ping 2>&1 || true)
    case "$ANSWER" in *pong*) break ;; esac
    sleep 0.1
    i=$((i + 1))
done
wait $APP 2>/dev/null || true
kill $UBUSD 2>/dev/null || true
wait $UBUSD 2>/dev/null || true
trap - EXIT INT TERM

case "$ANSWER" in
    *pong*)
        echo "PLANE_APP_OK: plane.test answered $(echo "$ANSWER" | tr -d '\n\t ')"
        ;;
    *)
        echo "PLANE_APP_FAIL: no pong after 30 tries; last answer: $ANSWER"
        exit 1
        ;;
esac
