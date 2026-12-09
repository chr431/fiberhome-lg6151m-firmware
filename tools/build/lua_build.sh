#!/bin/sh
set -eu
# Build Lua 5.4 - the interpreter of the plugin host (ADR-0054) - from the
# tarball sources.lock pins. Twice, because the host is tested where it is
# written and shipped where the box runs:
#   aarch64, musl    _local/build/lua/aarch64/liblua.a   -> v5plugin, static, in the image
#   the workstation  _local/build/lua/host/liblua.a      -> the host suites
# Nothing of Lua is in git, and nothing here is installed: each target's
# archive stays under _local/build/lua/<target>/, with the four headers.
#
# Run inside WSL/Linux (make, a C compiler, sha256sum):
#   sh tools/build/lua_build.sh              both targets
#   sh tools/build/lua_build.sh host         the workstation's alone
#   sh tools/build/lua_build.sh aarch64      the box's alone
#
# The pin is read from sources.lock: the row owns the version and the hash,
# and this script keeps no copy to go stale. A tarball that is not there is
# fetched from the row's URL; one whose hash is not the row's stops the build
# before a byte of it is unpacked. Last, a probe is linked against each
# archive and run - under qemu for the box's - because an archive built for
# the wrong architecture links fine and fails at boot.

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
WHAT="${1:-all}"
case "$WHAT" in
    all|host|aarch64) ;;
    *) echo "usage: lua_build.sh [all|host|aarch64]" >&2; exit 2 ;;
esac

row=$(awk -F'\t' '$1 ~ /^lua-/ { print; exit }' "$ROOT/sources.lock")
[ -n "$row" ] || { echo "lua_build: sources.lock has no lua- row" >&2; exit 2; }
VERSION=$(printf '%s' "$row" | cut -f3)
URL=$(printf '%s' "$row" | cut -f2)
SHA256=$(printf '%s' "$row" | cut -f4)
NAME="lua-$VERSION"
PINS="${PINS:-$ROOT/_local/work/source-built/source-pins}"
TARBALL="${TARBALL:-$PINS/$NAME.tar.gz}"
BUILD="${BUILD:-$ROOT/_local/build/lua}"
DEFAULT_CROSS="$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin"
if [ ! -d "$DEFAULT_CROSS" ] && [ -d "/root/aarch64-linux-musl-cross/bin" ]; then
    DEFAULT_CROSS="/root/aarch64-linux-musl-cross/bin"
fi
CROSS_BIN="${CROSS_BIN:-$DEFAULT_CROSS}"
HOSTCC="${HOSTCC:-cc}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

if [ ! -f "$TARBALL" ]; then
    command -v curl >/dev/null \
        || { echo "missing tarball: $TARBALL (and no curl to fetch it)" >&2; exit 1; }
    mkdir -p "$(dirname "$TARBALL")"
    curl -sSL --proto '=https' -o "$TARBALL.part" "$URL" \
        || { rm -f "$TARBALL.part"; echo "could not fetch $URL" >&2; exit 1; }
    mv "$TARBALL.part" "$TARBALL"
fi
echo "$SHA256  $TARBALL" | sha256sum -c - >/dev/null \
    || { echo "tarball is not the one sources.lock pins: $TARBALL" >&2; exit 1; }
command -v make >/dev/null || { echo "make is required to build Lua" >&2; exit 1; }

# One target: unpack once, build the archive in src/, keep the four headers.
# The directory carries the version, so a new pin never meets old objects.
build() { # build TARGET CC AR RANLIB CFLAGS
    target=$1
    cc=$2
    ar=$3
    ranlib=$4
    cflags=$5
    src="$BUILD/$target/$NAME"
    out="$BUILD/$target"

    command -v "$cc" >/dev/null || { echo "no compiler: $cc" >&2; exit 1; }
    if [ ! -d "$src" ]; then
        mkdir -p "$BUILD/$target"
        tar -xzf "$TARBALL" -C "$BUILD/$target"
    fi
    mkdir -p "$out/include"
    make -C "$src/src" -j"$JOBS" a CC="$cc" AR="$ar rcD" RANLIB="$ranlib" MYCFLAGS="$cflags" \
        > "$out/build.log" 2>&1 || { tail -20 "$out/build.log" >&2; exit 1; }
    cp "$src/src/liblua.a" "$out/liblua.a"
    for h in lua.h luaconf.h lualib.h lauxlib.h; do
        cp "$src/src/$h" "$out/include/$h"
    done
}

# The probe: a state with the six libraries the host opens, one line of
# script, one answer that names the release.
probe_c=$(mktemp -d)
trap 'rm -rf "$probe_c"' EXIT
cat > "$probe_c/probe.c" <<'PROBE'
#include <stdio.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
int main(void)
{
    static const luaL_Reg libs[] = {
        {"_G", luaopen_base},
        {LUA_LOADLIBNAME, luaopen_package},
        {LUA_COLIBNAME, luaopen_coroutine},
        {LUA_TABLIBNAME, luaopen_table},
        {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math},
        {LUA_UTF8LIBNAME, luaopen_utf8},
        {NULL, NULL}
    };
    lua_State *L = luaL_newstate();
    if (L == NULL) {
        return 2;
    }
    for (const luaL_Reg *lib = libs; lib->func != NULL; lib++) {
        luaL_requiref(L, lib->name, lib->func, 1);
        lua_pop(L, 1);
    }
    if (luaL_dostring(L, "return 1 + 1") != 0) {
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
        return 3;
    }
    printf("%s.%s %d\n", LUA_VERSION, LUA_VERSION_RELEASE, (int)lua_tointeger(L, -1));
    lua_close(L);
    return 0;
}
PROBE

if [ "$WHAT" = all ] || [ "$WHAT" = host ]; then
    build host "$HOSTCC" ar ranlib ""
    "$HOSTCC" -O2 -o "$probe_c/probe" "$probe_c/probe.c" \
        -I"$BUILD/host/include" "$BUILD/host/liblua.a" -lm
    got=$("$probe_c/probe")
    [ "$got" = "Lua $VERSION 2" ] \
        || { echo "the workstation's Lua does not answer as $VERSION: $got" >&2; exit 1; }
    echo "host: $got, liblua.a $(stat -c %s "$BUILD/host/liblua.a") B"
fi

if [ "$WHAT" = all ] || [ "$WHAT" = aarch64 ]; then
    LUA_CFLAGS="-Os -DLUA_USE_POSIX"
    if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
        LUA_CFLAGS="$LUA_CFLAGS -ffile-prefix-map=$BUILD=/build -fdebug-prefix-map=$BUILD=/build -frandom-seed=v5"
        export TZ=UTC LC_ALL=C
    fi
    build aarch64 "$CROSS_BIN/aarch64-linux-musl-gcc" \
        "$CROSS_BIN/aarch64-linux-musl-ar" "$CROSS_BIN/aarch64-linux-musl-ranlib" "$LUA_CFLAGS"
    "$CROSS_BIN/aarch64-linux-musl-gcc" -Os -static -o "$probe_c/probe" "$probe_c/probe.c" \
        -I"$BUILD/aarch64/include" "$BUILD/aarch64/liblua.a" -lm
    file "$probe_c/probe" | grep -q 'aarch64' \
        || { echo "the probe is not an aarch64 binary: $(file -b "$probe_c/probe")" >&2; exit 1; }
    if command -v qemu-aarch64-static >/dev/null 2>&1; then
        got=$(qemu-aarch64-static "$probe_c/probe")
        [ "$got" = "Lua $VERSION 2" ] \
            || { echo "aarch64 Lua does not answer as $VERSION under qemu: $got" >&2; exit 1; }
    else
        got="(no qemu to run it)"
    fi
    echo "aarch64: $got, liblua.a $(stat -c %s "$BUILD/aarch64/liblua.a") B"
fi

sha256sum "$TARBALL"
printf 'LUA_BUILD_OK version=%s what=%s build=%s\n' "$VERSION" "$WHAT" "$BUILD"
