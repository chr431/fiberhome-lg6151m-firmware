#!/bin/sh
# Build Dropbear 2026.91 for the box (aarch64, musl). Run inside WSL/Linux.
# Source: the dropbear-2026.91 row of sources.lock. Output: $OUT/dropbear.
#
# The image overlays this binary on the stock p39 package (2022.82-5); see
# packages/package-baseline.tsv. The build is host-side only and never touches
# a device.
set -eu

if [ -z "${ROOT:-}" ]; then
    ROOT=$(cd -- "$(dirname -- "$0")/../.." && pwd)
fi
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
SRC="${SRC:-$ROOT/_local/build/dropbear-2026.91}"
OUT="${OUT:-$ROOT/_local/build/dropbear}"
CC="${CC:-aarch64-linux-musl-gcc}"
STRIP="${STRIP:-aarch64-linux-musl-strip}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

test -d "$SRC" || {
    echo "dropbear_build: no source tree at $SRC (unpack dropbear-2026.91.tar.bz2 there)" >&2
    exit 1
}
test -f "$SRC/configure" || {
    echo "dropbear_build: $SRC is not a Dropbear tree" >&2
    exit 1
}

BUILD_DIR="$SRC"
if [ -n "${WORK:-}" ]; then
    mkdir -p "$WORK"
    BUILD_DIR="$WORK/dropbear-2026.91"
    rm -rf "$BUILD_DIR"
    cp -a "$SRC" "$BUILD_DIR"
fi

cd "$BUILD_DIR"
make distclean >/dev/null 2>&1 || true
EXTRA_CFLAGS=""
EXTRA_LDFLAGS=""
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    EXTRA_CFLAGS="-Os -static -ffile-prefix-map=$BUILD_DIR=/src/dropbear -fdebug-prefix-map=$BUILD_DIR=/src/dropbear -frandom-seed=v5"
    EXTRA_LDFLAGS="-static -Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi
CC="$CC" CFLAGS="${CFLAGS:-$EXTRA_CFLAGS}" LDFLAGS="${LDFLAGS:-$EXTRA_LDFLAGS}" \
    ./configure --host=aarch64-linux-musl --prefix=/usr \
    --disable-zlib --disable-pam --disable-lastlog --disable-utmp \
    --disable-utmpx --disable-wtmp --disable-wtmpx
make -j"$JOBS" CC="$CC"

mkdir -p "$OUT"
cp dropbear "$OUT/dropbear"
cp dropbearkey "$OUT/dropbearkey"
"$STRIP" "$OUT/dropbear" "$OUT/dropbearkey" 2>/dev/null || true
chmod 755 "$OUT/dropbear" "$OUT/dropbearkey"
file "$OUT/dropbear" | grep -q 'ARM aarch64' || {
    echo "dropbear_build: $OUT/dropbear is not an aarch64 binary" >&2
    exit 1
}
sha256sum "$OUT/dropbear"
