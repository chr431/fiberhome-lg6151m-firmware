#!/bin/bash
set -eu
# Build the OpenWrt compatibility plane (ADR-0024) for aarch64 musl from the
# exact commits the pinned openwrt-mt6990 fork packages, plus their json-c.
#
# Output is a staged tree, nothing is installed on a device and nothing lands
# in the image by itself:
#   OUT/lib/ld-musl-aarch64.so.1, OUT/lib/libc.so    the runtime the plane's
#                                                    binaries ask for (PT_INTERP
#                                                    is /lib/ld-musl-aarch64.so.1)
#   OUT/usr/lib/lib*.so*                             libubox, libblobmsg_json,
#                                                    libjson_script, libubus,
#                                                    libuci, libjson-c
#   OUT/usr/sbin/ubusd                               the bus daemon
#   OUT/usr/bin/ubus                                 the bus CLI
#   OUT/usr/bin/uci                                  the config CLI
#   OUT/SHA256SUMS                                   what was built, by hash
#
# The manifest that supervises ubusd is tracked source
# (rootfs/etc/v5/services/ubusd.svc), not a build output, so it is not staged
# here: a release passes this tree as --overlay-root and the manifest and its
# health row are already in the image.
#
# Provenance, not trust: the pins below are the ones the fork's package
# Makefiles carry (PKG_SOURCE_VERSION), and the script refuses to build when
# the fork tree disagrees. The json-c version and hash are the fork's
# PKG_VERSION/PKG_HASH. Sources live in an ignored cache; every tarball's
# SHA-256 is re-checked, a mismatch stops the build before any compile.
#
# Runs inside WSL/Linux with the pinned musl cross toolchain; the host-side
# contract is tests/unit/test_openwrt_plane_build.py.

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DEFAULT_TC="$ROOT/_local/toolchains/aarch64-linux-musl-cross"
[ -d "$DEFAULT_TC/bin" ] || DEFAULT_TC="/root/aarch64-linux-musl-cross"
CROSS_BIN=${CROSS_BIN:-$DEFAULT_TC/bin}
SYSROOT=${SYSROOT:-$DEFAULT_TC/aarch64-linux-musl}
DEFAULT_FORK="$ROOT/_local/src/openwrt-mt6990-lg6851f"
[ -d "$DEFAULT_FORK" ] || DEFAULT_FORK="/root/lab-kernel/openwrt-mt6990-lg6851f"
FORK=${FORK:-$DEFAULT_FORK}
CACHE=${CACHE:-$ROOT/_local/work/plane-src}
WORK=${WORK:-$ROOT/_local/work/plane-build}
OUT=${OUT:?set OUT to the staging directory (e.g. _local/build/plane)}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
CC=$CROSS_BIN/aarch64-linux-musl-gcc
STRIP=$CROSS_BIN/aarch64-linux-musl-strip

LIBUBOX_PIN=1fe93d2fefb213ec987763e7e94ce5eaa757bfc3
UBUS_PIN=24864e7840b3a02a9ef76284a373f6b2f00b8a9b
UCI_PIN=66127cd76c5d0bd46d5a90302cc6110f53a4e2f8
JSONC_VER=0.18
JSONC_HASH=602cdefc1d2aab8318fc0814b7ce7d59e72514d4276ca3eff92f35f86cf1c160
JSONC_URL=https://s3.amazonaws.com/json-c_releases/releases/json-c-${JSONC_VER}-nodoc.tar.gz

die() { echo "openwrt_plane_build: $*" >&2; exit 1; }

for tool in "$CC" "$STRIP"; do
    [ -x "$tool" ] || die "missing cross tool $tool"
done

# The fork is the authority for the pins; a tree that disagrees is not the
# tree this recipe was written against.
assert_fork_pin() {
    makefile=$FORK/$1/Makefile
    [ -f "$makefile" ] || die "fork tree has no $1/Makefile (FORK=$FORK)"
    want=$2
    got=$(sed -n 's/^PKG_SOURCE_VERSION:=//p' "$makefile" | head -1)
    [ "$got" = "$want" ] || die "$1 pin is $got, this recipe builds $want"
}
assert_fork_pin package/libs/libubox "$LIBUBOX_PIN"
assert_fork_pin package/system/ubus "$UBUS_PIN"
assert_fork_pin package/system/uci "$UCI_PIN"
grep -q "^PKG_VERSION:=${JSONC_VER}$" "$FORK/package/libs/libjson-c/Makefile" \
    || die "fork json-c is not $JSONC_VER"
grep -q "^PKG_HASH:=${JSONC_HASH}$" "$FORK/package/libs/libjson-c/Makefile" \
    || die "fork json-c hash is not the pinned one"

mkdir -p "$CACHE" "$WORK" "$OUT"
fetch() { # name url sha256 [pin_name]
    tar=$CACHE/$1.tar.gz
    pin_name=${4:-}
    if [ ! -s "$tar" ] && [ -n "$pin_name" ] && [ -s "$ROOT/_local/sources/pins/$pin_name" ]; then
        tar="$ROOT/_local/sources/pins/$pin_name"
    fi
    if [ ! -s "$tar" ]; then
        curl -fsSL -o "$tar.part" "$2" || die "download failed: $2"
        mv "$tar.part" "$tar"
    fi
    echo "$3  $tar" | sha256sum -c --quiet - || die "$1 tarball does not match its pin"
    eval "TAR_${1//-/_}=\"\$tar\""
}
fetch libubox "https://codeload.github.com/openwrt/libubox/tar.gz/$LIBUBOX_PIN" \
    27d830dabbfb05cb6371740eabfe586a818eece96205c8d6a8a3514eb538976b libubox-1fe93d2f.gz
fetch ubus "https://codeload.github.com/openwrt/ubus/tar.gz/$UBUS_PIN" \
    227ea7f94126bd0dfc688b62575fd0270ca64f9e67413dccaf998e9c2664120c ubus-24864e78.gz
fetch uci "https://codeload.github.com/openwrt/uci/tar.gz/$UCI_PIN" \
    3c29f63e67c548e2662c77814e1c692cef99926ebe135fc6a185ca925d4b0abe uci-66127cd7.gz
fetch json-c "$JSONC_URL" "$JSONC_HASH" json-c-0.18.gz

rm -rf "$WORK/src-libubox" "$WORK/src-ubus" "$WORK/src-uci" "$WORK/src-json-c"
mkdir -p "$WORK/src-libubox" "$WORK/src-ubus" "$WORK/src-uci" "$WORK/src-json-c"
tar xzf "$TAR_libubox" -C "$WORK/src-libubox" --strip-components=1
tar xzf "$TAR_ubus" -C "$WORK/src-ubus" --strip-components=1
tar xzf "$TAR_uci" -C "$WORK/src-uci" --strip-components=1
tar xzf "$TAR_json_c" -C "$WORK/src-json-c" --strip-components=1

# ubusd's mkdir_sockdir() creates the directory of UBUS_UNIX_SOCKET even when
# -s overrides the socket path. The image has no /var and its rootfs is
# read-only, so the upstream default (/var/run/ubus) makes ubusd exit 255
# with no message (measured on the device, 2026-11-18). Point the compile-time
# default at /run/v5 - the directory v5super creates before it starts any
# unit - so the daemon and every client built from this tree agree with the
# manifest's -s. ADR-0024 admits applications only as source-built from this
# tree, so no prebuilt client depends on the upstream path.
UBUS_SOCKET=/run/v5/ubus.sock
UBUS_CMAKE=$WORK/src-ubus/CMakeLists.txt
grep -qxF 'SET(UBUS_UNIX_SOCKET "/var/run/ubus/ubus.sock")' "$UBUS_CMAKE" \
    || die "ubus CMakeLists lost the pinned socket default; re-derive the patch"
sed -i "s|^SET(UBUS_UNIX_SOCKET \"/var/run/ubus/ubus.sock\")|SET(UBUS_UNIX_SOCKET \"$UBUS_SOCKET\")|" "$UBUS_CMAKE"
grep -qxF "SET(UBUS_UNIX_SOCKET \"$UBUS_SOCKET\")" "$UBUS_CMAKE" \
    || die "ubus socket default patch did not apply"

PREFIX=$WORK/prefix
rm -rf "$PREFIX" "$WORK"/build-*
mkdir -p "$PREFIX"

if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    export CFLAGS="-ffile-prefix-map=$WORK=/work/plane -fdebug-prefix-map=$WORK=/work/plane -frandom-seed=v5"
    export LDFLAGS="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi

# json-c 0.18 (CMake; the -nodoc release tarball carries no configure):
# shared only - a static non-PIC archive cannot be linked into libubox.so,
# and OpenWrt ships the shared library too.
cmake -S "$WORK/src-json-c" -B "$WORK/build-json-c" \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DBUILD_SHARED_LIBS=ON -DBUILD_STATIC_LIBS=OFF \
    -DBUILD_TESTING=OFF -DDISABLE_WERROR=OFF >/dev/null
cmake --build "$WORK/build-json-c" -j"$JOBS" >/dev/null
cmake --install "$WORK/build-json-c" >/dev/null

# libubox (CMake): needs json-c through pkg-config. PKG_CONFIG_LIBDIR points
# at the cross prefix so a host json-c pc file can never be picked up.
(
    PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig PKG_CONFIG_LIBDIR=$PREFIX/lib/pkgconfig \
    cmake -S "$WORK/src-libubox" -B "$WORK/build-libubox" \
        -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
        -DCMAKE_C_COMPILER="$CC" -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_SKIP_RPATH=ON \
        -DCMAKE_PREFIX_PATH="$PREFIX" -DBUILD_LUA=OFF -DBUILD_EXAMPLES=OFF \
        -DUNIT_TESTING=OFF >/dev/null
    PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig PKG_CONFIG_LIBDIR=$PREFIX/lib/pkgconfig \
    cmake --build "$WORK/build-libubox" -j"$JOBS" >/dev/null
    cmake --install "$WORK/build-libubox" >/dev/null
)

# ubus and uci (CMake): FIND_LIBRARY(ubox) resolves through CMAKE_PREFIX_PATH.
build_cmake() { # name -D...:extra
    name=$1
    shift
    cmake -S "$WORK/src-$name" -B "$WORK/build-$name" \
        -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
        -DCMAKE_C_COMPILER="$CC" -DCMAKE_INSTALL_PREFIX="$PREFIX" \
        -DCMAKE_SKIP_RPATH=ON \
        -DCMAKE_PREFIX_PATH="$PREFIX" \
        -DCMAKE_INCLUDE_PATH="$PREFIX/include" \
        -DCMAKE_LIBRARY_PATH="$PREFIX/lib" \
        -DBUILD_LUA=OFF -DBUILD_EXAMPLES=OFF "$@" >/dev/null
    cmake --build "$WORK/build-$name" -j"$JOBS" >/dev/null
    cmake --install "$WORK/build-$name" >/dev/null
}
build_cmake ubus
build_cmake uci

# Stage only what the plane needs; static archives and headers stay in the
# build prefix (they are build inputs, not image content).
mkdir -p "$OUT/lib" "$OUT/usr/lib" "$OUT/usr/sbin" "$OUT/usr/bin"
# The toolchain's ld-musl is an absolute symlink to /lib/libc.so; stage the
# real file and recreate the link relative, so the tree resolves in the image.
cp "$SYSROOT/lib/libc.so" "$OUT/lib/libc.so"
ln -sf libc.so "$OUT/lib/ld-musl-aarch64.so.1"
for so in libubox.so libblobmsg_json.so libjson_script.so libubus.so \
          libuci.so libjson-c.so; do
    found=
    for f in "$PREFIX"/lib/$so*; do
        [ -f "$f" ] || continue
        case "$f" in *.a) continue ;; esac
        cp "$f" "$OUT/usr/lib/"
        cp -P "$f" "$OUT/usr/lib/" 2>/dev/null || true
        found=1
    done
    [ -n "$found" ] || die "expected library $so was not built"
done
cp "$PREFIX"/sbin/ubusd "$OUT/usr/sbin/ubusd"
cp "$PREFIX"/bin/ubus "$OUT/usr/bin/ubus"
cp "$PREFIX"/bin/uci "$OUT/usr/bin/uci"
chmod 755 "$OUT/usr/sbin/ubusd" "$OUT/usr/bin/ubus" "$OUT/usr/bin/uci"
"$STRIP" --strip-unneeded "$OUT/usr/sbin/ubusd" "$OUT/usr/bin/ubus" \
    "$OUT/usr/bin/uci" "$OUT"/usr/lib/lib*.so* 2>/dev/null || true

# The staged binaries must ask for the loader the plane ships.
interp=$(readelf -l "$OUT/usr/sbin/ubusd" | sed -n 's/.*program interpreter: \(.*\)]/\1/p')
[ "$interp" = "/lib/ld-musl-aarch64.so.1" ] || die "ubusd interp is $interp"

( cd "$OUT" && find . -type f ! -name SHA256SUMS -print0 \
    | sort -z | xargs -0 sha256sum > SHA256SUMS )
printf 'OPENWRT_PLANE_OK out=%s files=%s bytes=%s libubox=%s ubus=%s uci=%s jsonc=%s\n' \
    "$OUT" \
    "$(wc -l < "$OUT/SHA256SUMS")" \
    "$(du -sb "$OUT" | cut -f1)" \
    "$LIBUBOX_PIN" "$UBUS_PIN" "$UCI_PIN" "$JSONC_VER"
