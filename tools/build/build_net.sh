#!/bin/sh
# Build the V5 P3 network binaries (v5netd, v5nft, v5dhcp, v5wan, v5uplink), the
# plugin host (v5plugin) and the WiFi interface tool (v5wifid) for aarch64 musl.
# Run inside WSL/Linux with aarch64-linux-musl-gcc on PATH (or set CC=). The
# host needs the box's Lua archive (sh tools/build/lua_build.sh aarch64) and
# OpenSSL's sysroot (sh tools/build/openssl_build.sh) first.
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
CC="${CC:-aarch64-linux-musl-gcc}"
OUT="${OUT:-$ROOT/_local/build/p3/bin}"
CFLAGS="${CFLAGS:--std=c11 -Os -static -ffunction-sections -fdata-sections -Wall -Wextra -Werror}"
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    CFLAGS="$CFLAGS -ffile-prefix-map=$ROOT=/src -fdebug-prefix-map=$ROOT=/src -frandom-seed=v5"
    LD_EXTRA="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
else
    LD_EXTRA=""
fi

INC="-I$ROOT/src/common -I$ROOT/src/v5netd -I$ROOT/src/v5nft -I$ROOT/src/v5dhcp -I$ROOT/src/v5wan \
    -I$ROOT/src/v5wifi -I$ROOT/src/v5uplink"
COMMON="$ROOT/src/v5netd/netjson.c $ROOT/src/common/lg_util.c"
LUA_DIR="${LUA_DIR:-$ROOT/_local/build/lua/aarch64}"

[ -f "$LUA_DIR/liblua.a" ] || {
    echo "build_net: no Lua at $LUA_DIR/liblua.a - sh tools/build/lua_build.sh aarch64 first" >&2
    exit 1
}
# v5uplink's broker speaks TLS for a plugin (ADR-0054): the same OpenSSL the
# web service links, from the tree's own build. A missing one is an error,
# never a broker that speaks quietly without it.
OPENSSL="${OPENSSL:-$ROOT/_local/build/p1/sysroot}"
if [ ! -f "$OPENSSL/lib/libssl.a" ] || [ ! -f "$OPENSSL/lib/libcrypto.a" ]; then
    echo "build_net: v5uplink needs OpenSSL: run tools/build/openssl_build.sh (looked in $OPENSSL)" >&2
    exit 1
fi

mkdir -p "$OUT"
PIDS=""

$CC $CFLAGS $INC "$ROOT/src/v5netd/v5netd.c" "$ROOT/src/v5netd/netmodel.c" \
    "$ROOT/src/v5netd/wanmode.c" "$ROOT/src/v5netd/eth_heal.c" \
    "$ROOT/src/v5netd/nl.c" "$ROOT/src/v5netd/probe.c" $COMMON -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5netd" &
PIDS="$PIDS $!"
$CC $CFLAGS $INC "$ROOT/src/v5nft/v5nft.c" "$ROOT/src/v5nft/nftmodel.c" \
    $COMMON -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5nft" &
PIDS="$PIDS $!"
$CC $CFLAGS $INC "$ROOT/src/v5dhcp/v5dhcp.c" "$ROOT/src/v5dhcp/dhcpgen.c" \
    $COMMON -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5dhcp" &
PIDS="$PIDS $!"
$CC $CFLAGS $INC "$ROOT/src/v5wifi/v5wifid.c" "$ROOT/src/v5wifi/wifi_nl.c" \
    -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5wifid" &
PIDS="$PIDS $!"
$CC $CFLAGS $INC "$ROOT/src/v5wan/v5wan.c" "$ROOT/src/v5wan/wanplan.c" \
    $COMMON -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5wan" &
PIDS="$PIDS $!"
$CC $CFLAGS $INC "$ROOT/src/v5uplink/v5uplink.c" "$ROOT/src/v5uplink/uplinkdoc.c" \
    "$ROOT/src/v5uplink/uplinkplan.c" "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginsandbox.c" \
    "$ROOT/src/v5uplink/pluginmanifest.c" \
    "$ROOT/src/v5uplink/pluginredact.c" "$ROOT/src/v5uplink/pluginbroker.c" \
    "$ROOT/src/common/lg_codec.c" \
    $COMMON "$ROOT/src/common/lg_ipc.c" "$ROOT/src/common/lg_json.c" \
    -I"$OPENSSL/include" -L"$OPENSSL/lib" -Wl,--gc-sections $LD_EXTRA -lssl -lcrypto -o "$OUT/v5uplink" &
PIDS="$PIDS $!"
$CC $CFLAGS $INC $ROOT/src/v5plugin/*.c "$ROOT/src/v5uplink/pluginproto.c" \
    "$ROOT/src/v5uplink/pluginseccomp.c" "$ROOT/src/v5uplink/pluginmanifest.c" \
    "$ROOT/src/v5netd/netjson.c" "$ROOT/src/common/lg_util.c" "$ROOT/src/common/lg_json.c" \
    "$ROOT/src/common/lg_hash.c" "$ROOT/src/common/lg_codec.c" \
    -I"$LUA_DIR/include" "$LUA_DIR/liblua.a" -lm -Wl,--gc-sections $LD_EXTRA -o "$OUT/v5plugin" &
PIDS="$PIDS $!"

fail=0
for pid in $PIDS; do
    wait "$pid" || fail=1
done
[ "$fail" = 0 ] || exit 1

for bin in v5netd v5nft v5dhcp v5wan v5wifid v5uplink v5plugin; do
    if ! file "$OUT/$bin" | grep -q 'ARM aarch64'; then
        echo "not an aarch64 binary: $OUT/$bin" >&2
        exit 1
    fi
done
sha256sum "$OUT/v5netd" "$OUT/v5nft" "$OUT/v5dhcp" "$OUT/v5wan" "$OUT/v5wifid" \
    "$OUT/v5uplink" "$OUT/v5plugin"
