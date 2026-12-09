#!/bin/bash
set -eu
# Build the first application admitted under ADR-0024's five rules: urngd,
# OpenWrt's non-physical random number generator (jitter entropy).
#
# Why this one: it is a daemon (so every admission rule applies literally -
# source pin, .svc start, health row, /data budget, port surface), it links
# libubox, so it exercises the compatibility plane rather than only the musl
# runtime, and it adds nothing to the port surface.
#
# Output is a staged tree, nothing is installed on a device and nothing lands
# in the image by itself:
#   OUT/usr/sbin/urngd        the daemon (dynamic musl, NEEDED libubox.so)
#   OUT/SHA256SUMS            what was built, by hash
#
# Provenance: the pin and the tarball hash below are the ones the fork's
# package/system/urngd/Makefile carries (PKG_SOURCE_VERSION, PKG_MIRROR_HASH),
# and the script refuses to build when the fork tree disagrees. The tarball is
# OpenWrt's own source mirror, which is the artifact that hash describes - the
# codeload tar.gz of the same commit has no submodule content and the build
# needs 3rdparty/jitterentropy-rngd.
#
# Runs inside WSL/Linux with the pinned musl cross toolchain and a plane
# prefix built by tools/build/openwrt_plane_build.sh; the host-side contract is
# tests/unit/test_openwrt_app_build.py.

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DEFAULT_CROSS="$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin"
[ -d "$DEFAULT_CROSS" ] || DEFAULT_CROSS="/root/aarch64-linux-musl-cross/bin"
CROSS_BIN=${CROSS_BIN:-$DEFAULT_CROSS}
DEFAULT_FORK="$ROOT/_local/src/openwrt-mt6990-lg6851f"
[ -d "$DEFAULT_FORK" ] || DEFAULT_FORK="/root/lab-kernel/openwrt-mt6990-lg6851f"
FORK=${FORK:-$DEFAULT_FORK}
CACHE=${CACHE:-$ROOT/_local/work/plane-src}
WORK=${WORK:-$ROOT/_local/work/plane-build}
PREFIX=${PREFIX:-$WORK/prefix}
OUT=${OUT:?set OUT to the staging directory (e.g. _local/build/app)}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
CC=$CROSS_BIN/aarch64-linux-musl-gcc
STRIP=$CROSS_BIN/aarch64-linux-musl-strip
READELF=$CROSS_BIN/aarch64-linux-musl-readelf

URNGD_PIN=f17e33d9942750edbd73124e6f03118a98abb402
URNGD_DATE=2025.10.03
URNGD_HASH=7ca9e2e796b28df27b9b1ecd35987fe6e0ae2425e4ec92dff420386572dbbdc9
URNGD_URL=https://sources.openwrt.org/urngd-${URNGD_DATE}~f17e33d9.tar.zst

die() { echo "openwrt_app_build: $*" >&2; exit 1; }

for tool in "$CC" "$STRIP" "$READELF"; do
    [ -x "$tool" ] || die "missing cross tool $tool"
done
[ -d "$PREFIX/include/libubox" ] || die "no plane prefix at $PREFIX (PREFIX=/path)"

# The fork is the authority for the pins.
mk=$FORK/package/system/urngd/Makefile
[ -f "$mk" ] || die "fork tree has no package/system/urngd/Makefile (FORK=$FORK)"
got=$(sed -n 's/^PKG_SOURCE_VERSION:=//p' "$mk" | head -1)
[ "$got" = "$URNGD_PIN" ] || die "urngd pin is $got, this recipe builds $URNGD_PIN"
got=$(sed -n 's/^PKG_MIRROR_HASH:=//p' "$mk" | head -1)
[ "$got" = "$URNGD_HASH" ] || die "urngd mirror hash is $got, this recipe builds $URNGD_HASH"

mkdir -p "$CACHE" "$WORK" "$OUT/usr/sbin"
tar=$CACHE/urngd.tar.zst
if [ ! -s "$tar" ] && [ -s "$ROOT/_local/sources/pins/urngd-2025.10.03.zst" ]; then
    tar="$ROOT/_local/sources/pins/urngd-2025.10.03.zst"
fi
if [ ! -s "$tar" ]; then
    curl -fsSL -o "$tar.part" "$URNGD_URL" || die "download failed: $URNGD_URL"
    mv "$tar.part" "$tar"
fi
echo "$URNGD_HASH  $tar" | sha256sum -c --quiet - || die "urngd tarball does not match its pin"

rm -rf "$WORK/src-urngd"
mkdir -p "$WORK/src-urngd"
tar --zstd -xf "$tar" -C "$WORK/src-urngd" --strip-components=1
[ -f "$WORK/src-urngd/3rdparty/jitterentropy-rngd/jitterentropy-base.c" ] \
    || die "the tarball carries no jitterentropy submodule content"

if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    export CFLAGS="-ffile-prefix-map=$WORK=/work/plane -fdebug-prefix-map=$WORK=/work/plane -frandom-seed=v5"
    export LDFLAGS="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi
rm -rf "$WORK/build-urngd" "$WORK/inst-urngd"
cmake -S "$WORK/src-urngd" -B "$WORK/build-urngd" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER="$CC" \
    -DCMAKE_SKIP_RPATH=ON \
    -DCMAKE_INCLUDE_PATH="$PREFIX/include" \
    -DCMAKE_LIBRARY_PATH="$PREFIX/usr/lib;$PREFIX/lib" \
    -DCMAKE_INSTALL_PREFIX="$WORK/inst-urngd" -DCMAKE_INSTALL_SBINDIR=sbin \
    >"$WORK/build-urngd.log" 2>&1 || { tail -20 "$WORK/build-urngd.log"; die "cmake configure failed"; }
cmake --build "$WORK/build-urngd" -j "$JOBS" >>"$WORK/build-urngd.log" 2>&1 \
    || { tail -30 "$WORK/build-urngd.log"; die "build failed"; }

"$STRIP" -o "$OUT/usr/sbin/urngd" "$WORK/build-urngd/urngd"
chmod 0755 "$OUT/usr/sbin/urngd"

# Provenance a reviewer can check without the device: the binary asks the
# plane's runtime and its library, and nothing else.
"$READELF" -d "$OUT/usr/sbin/urngd" | grep -q 'NEEDED.*libubox.so' \
    || die "urngd is not linked against the plane's libubox"
"$READELF" -l "$OUT/usr/sbin/urngd" | grep -q '/lib/ld-musl-aarch64.so.1' \
    || die "urngd does not ask for the plane's musl loader"

cd "$OUT" && find . -type f ! -name SHA256SUMS | sort | xargs sha256sum > SHA256SUMS
echo "openwrt_app_build: urngd $(du -b "$OUT/usr/sbin/urngd" | cut -f1) B -> $OUT"
