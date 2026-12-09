#!/bin/bash
# Build dnsmasq 2.93 for aarch64 musl (static) from the pinned upstream tarball.
#
# dnsmasq replaces BusyBox udhcpd for both address families: the IPv4 pools stay
# as they are, and the LAN's ULA gains RA plus DHCPv6 (matrix rows 24 and 26).
# The tarball is pinned in sources.lock; its SHA-256 is checked here rather than
# trusted from the lock file, and a mismatch stops the build. Nothing is
# installed on a device: the output is one static binary.
#
# Usage: OUT=/path/to/bin bash tools/build/dnsmasq_build.sh
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DEFAULT_CROSS="$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin"
[ -d "$DEFAULT_CROSS" ] || DEFAULT_CROSS="/root/aarch64-linux-musl-cross/bin"
CROSS_BIN=${CROSS_BIN:-$DEFAULT_CROSS}
PINS=${PINS:-$ROOT/_local/sources/pins}
SRC=${SRC:-$ROOT/_local/work/dnsmasq}
WORK=${WORK:-$SRC}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 8)}
OUT=${OUT:?set OUT to the directory that receives dnsmasq}
# Absolute before the build chdirs into the source tree: a relative OUT would
# otherwise land inside upstream's directory (measured 2026-11-17).
case "$OUT" in
    /*) ;;
    *) OUT="$(pwd)/$OUT" ;;
esac
PIN=0c00d4e5c97c8306e5fb932b348b34269c9c29a0e7df0e8e82958b407092bc19
if [ -s "$PINS/dnsmasq-2.93.tar.xz" ]; then
    TARBALL="$PINS/dnsmasq-2.93.tar.xz"
elif [ -s "$PINS/dnsmasq-2.93.xz" ]; then
    TARBALL="$PINS/dnsmasq-2.93.xz"
else
    TARBALL="$SRC/dnsmasq-2.93.tar.xz"
fi

export PATH="$CROSS_BIN:$PATH"
mkdir -p "$PINS" "$WORK"
if [ ! -s "$TARBALL" ]; then
    curl -fsSL -o "$TARBALL" https://thekelleys.org.uk/dnsmasq/dnsmasq-2.93.tar.xz
fi
got=$(sha256sum "$TARBALL" | cut -d' ' -f1)
if [ "$got" != "$PIN" ]; then
    echo "dnsmasq tarball sha256 $got != $PIN (sources.lock)" >&2
    exit 1
fi

rm -rf "$WORK/dnsmasq-2.93"
tar -C "$WORK" -xf "$TARBALL"
cd "$WORK/dnsmasq-2.93"
# No IDN, no TFTP, no lease-change script, no Lua, no DNSSEC: a router's DHCP and
# DNS server, not a resolver with a trust chain. The binary keeps root (no
# libcap), which is what DHCP needs and what the conf file says explicitly.
REPRO_CFLAGS=""
REPRO_LDFLAGS=""
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    REPRO_CFLAGS="-ffile-prefix-map=$WORK=/src -fdebug-prefix-map=$WORK=/src -frandom-seed=v5"
    REPRO_LDFLAGS="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi
make -j"$JOBS" CC=aarch64-linux-musl-gcc CFLAGS="-Os -static $REPRO_CFLAGS" LDFLAGS="-static $REPRO_LDFLAGS" \
    COPTS="-DNO_ID -DNO_TFTP -DNO_SCRIPT -DNO_LUA -DNO_DNSSEC" >/dev/null
aarch64-linux-musl-strip src/dnsmasq
mkdir -p "$OUT"
cp src/dnsmasq "$OUT/dnsmasq"
chmod 0755 "$OUT/dnsmasq"
if ! file "$OUT/dnsmasq" | grep -q 'ARM aarch64'; then
    echo "not an aarch64 binary: $OUT/dnsmasq" >&2
    exit 1
fi
if ! file "$OUT/dnsmasq" | grep -Eq 'statically linked|static-pie linked'; then
    echo "not statically linked: $OUT/dnsmasq" >&2
    exit 1
fi
echo "dnsmasq: $(sha256sum "$OUT/dnsmasq")"
