#!/bin/bash
# Build static libnl 3.7.0 (libnl-3, libnl-genl-3) for aarch64 musl from the
# pinned sources.lock tarball. Host-only; outputs under _local/.
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
WORK="${WORK:-$ROOT/_local/work/libnl}"
OUT="${OUT:-$ROOT/_local/build/libnl}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

row=$(awk -F'\t' '$1=="libnl-3.7.0"{print $2"\t"$4; exit}' "$ROOT/sources.lock")
[ -n "$row" ] || { echo "libnl_build: sources.lock has no libnl-3.7.0 row" >&2; exit 2; }
URL=$(printf '%s' "$row" | cut -f1)
PIN=$(printf '%s' "$row" | cut -f2)

PINS="${PINS:-$ROOT/_local/sources/pins}"
TARBALL="${TARBALL:-$PINS/libnl-3.7.0.tar.gz}"
if [ ! -s "$TARBALL" ] && [ -s "$PINS/libnl-3.7.0.gz" ]; then
    TARBALL="$PINS/libnl-3.7.0.gz"
fi
mkdir -p "$PINS" "$WORK" "$OUT"
if [ ! -s "$TARBALL" ]; then
    curl -fsSL -o "$TARBALL.part" "$URL"
    mv "$TARBALL.part" "$TARBALL"
fi
echo "$PIN  $TARBALL" | sha256sum -c - >/dev/null \
    || { echo "libnl_build: tarball does not match sources.lock pin" >&2; exit 1; }

export TZ=UTC LC_ALL=C
rm -rf "$WORK/libnl-3.7.0"
tar -xzf "$TARBALL" -C "$WORK"
cd "$WORK/libnl-3.7.0"

EXTRA_CFLAGS="-Os -ffile-prefix-map=$WORK/libnl-3.7.0=/src/libnl -fdebug-prefix-map=$WORK/libnl-3.7.0=/src/libnl -frandom-seed=v5"
./configure \
    --host=aarch64-linux-musl \
    --prefix="$OUT" \
    --disable-shared \
    --enable-static \
    --disable-cli \
    --disable-pthreads \
    CC=aarch64-linux-musl-gcc \
    AR="aarch64-linux-musl-ar" \
    RANLIB="aarch64-linux-musl-ranlib" \
    CFLAGS="$EXTRA_CFLAGS" >/dev/null

make -j"$JOBS" ARFLAGS="rcD" >/dev/null
make install >/dev/null

test -f "$OUT/lib/pkgconfig/libnl-3.0.pc"
test -f "$OUT/lib/libnl-3.a"
test -f "$OUT/lib/libnl-genl-3.a"
printf 'LIBNL_BUILD_OK out=%s\n' "$OUT"
