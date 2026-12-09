#!/bin/bash
# Build static aarch64-musl hostapd 2.12 from the pinned sources.lock tarball.
# Host-only; outputs under _local/.
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
LIBNL="${LIBNL:-$ROOT/_local/build/libnl}"
WORK="${WORK:-$ROOT/_local/work/hostapd-2.12}"
OUT="${OUT:-$ROOT/_local/build/source-built-wifi/hostapd}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

test -f "$LIBNL/lib/pkgconfig/libnl-3.0.pc" \
    || { echo "hostapd212_build: missing libnl at $LIBNL (run libnl_build.sh first)" >&2; exit 1; }

row=$(awk -F'\t' '$1=="hostapd-2.12"{print $2"\t"$4; exit}' "$ROOT/sources.lock")
[ -n "$row" ] || { echo "hostapd212_build: sources.lock has no hostapd-2.12 row" >&2; exit 2; }
URL=$(printf '%s' "$row" | cut -f1)
PIN=$(printf '%s' "$row" | cut -f2)

PINS="${PINS:-$ROOT/_local/sources/pins}"
TARBALL="${TARBALL:-$PINS/hostapd-2.12.tar.gz}"
if [ ! -s "$TARBALL" ] && [ -s "$PINS/hostapd-2.12.gz" ]; then
    TARBALL="$PINS/hostapd-2.12.gz"
fi
mkdir -p "$PINS" "$WORK" "$OUT"
if [ ! -s "$TARBALL" ]; then
    curl -fsSL -o "$TARBALL.part" "$URL"
    mv "$TARBALL.part" "$TARBALL"
fi
echo "$PIN  $TARBALL" | sha256sum -c - >/dev/null \
    || { echo "hostapd212_build: tarball does not match sources.lock pin" >&2; exit 1; }

export TZ=UTC LC_ALL=C
rm -rf "$WORK/hostapd-2.12"
tar -xzf "$TARBALL" -C "$WORK"
cd "$WORK/hostapd-2.12/hostapd"

sed -e '/^CONFIG_SAE=/d' \
    -e '/^CONFIG_DPP=/d' \
    -e '/^CONFIG_DPP2=/d' \
    -e '/^CONFIG_OWE=/d' \
    defconfig > .config
cat >> .config <<'EOF'
CONFIG_DRIVER_NL80211=y
CONFIG_LIBNL32=y
CONFIG_IEEE80211N=y
CONFIG_IEEE80211AC=y
CONFIG_IEEE80211AX=y
CONFIG_IEEE80211BE=y
CONFIG_TLS=internal
CONFIG_INTERNAL_LIBTOMMATH=y
CONFIG_CRYPTO=internal
CONFIG_ACS=y
CONFIG_DEBUG_FILE=y
EOF

PKG_CONFIG_PATH="" PKG_CONFIG_LIBDIR="$LIBNL/lib/pkgconfig" PKG_CONFIG_SYSROOT_DIR="/" \
make -j"$JOBS" \
    CC=aarch64-linux-musl-gcc \
    EXTRA_CFLAGS="-Os -I$LIBNL/include/libnl3 -DCONFIG_LIBNL20 -ffile-prefix-map=$WORK/hostapd-2.12=/src/hostapd -fdebug-prefix-map=$WORK/hostapd-2.12=/src/hostapd -frandom-seed=v5" \
    LDFLAGS="-static -L$LIBNL/lib -Wl,--build-id=none" \
    LIBS="-lnl-3 -lnl-genl-3 -lpthread" >/dev/null

aarch64-linux-musl-strip hostapd
cp hostapd "$OUT/hostapd"
chmod 0755 "$OUT/hostapd"
file "$OUT/hostapd" | grep -q 'ARM aarch64'
file "$OUT/hostapd" | grep -Eq 'statically linked|static-pie linked'
sha256sum "$OUT/hostapd"
printf 'HOSTAPD212_BUILD_OK out=%s/hostapd\n' "$OUT"
