#!/bin/bash
set -eu
# Build usign, the ed25519 sign/verify tool the update chain trusts
# (ADR-0025). Two targets from one pinned source:
#   OUT/usr/bin/usign          aarch64, musl, static - goes into the image
#                              (via --overlay-root) and the update kernel's
#                              initramfs
#   OUT/host/usign             x86-64 host build - signs and verifies bundles
#                              (tools/build/update_bundle.py invokes it)
#   OUT/SHA256SUMS             what was built, by hash
#
# Provenance mirrors the urngd pattern (tools/build/openwrt_app_build.sh):
# the pin below is the openwrt-mt6990 fork's own package/system/usign
# PKG_SOURCE_VERSION, and the script refuses to build when the fork tree
# disagrees. The fork's PKG_MIRROR_HASH describes an OpenWrt mirror artifact
# that was never cached for this commit (404 on every naming variant,
# 2026-11-19), so the pinned artifact is the codeload tar.gz of the exact
# commit - the same source the mirror would serve, repacked differently.
# usign vendors its ed25519 (f25519/edsign) in-tree, no submodules.
#
# Runs inside WSL/Linux; host-side contract: tests/unit/test_usign_build.py.
ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DEFAULT_CROSS="$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin"
[ -d "$DEFAULT_CROSS" ] || DEFAULT_CROSS="/root/aarch64-linux-musl-cross/bin"
CROSS_BIN=${CROSS_BIN:-$DEFAULT_CROSS}
DEFAULT_FORK="$ROOT/_local/src/openwrt-mt6990-lg6851f"
[ -d "$DEFAULT_FORK" ] || DEFAULT_FORK="/root/lab-kernel/openwrt-mt6990-lg6851f"
FORK=${FORK:-$DEFAULT_FORK}
CACHE=${CACHE:-$ROOT/_local/work/usign}
WORK=${WORK:-$CACHE}
OUT=${OUT:?set OUT to the staging directory (e.g. _local/build/usign)}
USIGN_PIN=c4c72b1b07945ee192361dc751291a7c98d6adcd
USIGN_TARBALL=usign-codeload.tar.gz
USIGN_SHA256=d647f4978f56a159fe29c6888fadb1c008d0be52168c3215338f14bc47a3ae25
SOURCES="ed25519.c edsign.c f25519.c fprime.c sha512.c main.c base64.c"

# The fork is the pin's owner: disagree means the build script is stale.
fork_pin=$(sed -n 's/^PKG_SOURCE_VERSION:=//p' "$FORK/package/system/usign/Makefile")
[ "$fork_pin" = "$USIGN_PIN" ] || {
    echo "usign_build: fork pin is $fork_pin, script pins $USIGN_PIN" >&2
    exit 2
}

mkdir -p "$CACHE" "$WORK" "$OUT"
if [ ! -f "$CACHE/$USIGN_TARBALL" ]; then
    if [ -f "$ROOT/_local/sources/pins/usign-c4c72b1b.gz" ]; then
        cp "$ROOT/_local/sources/pins/usign-c4c72b1b.gz" "$CACHE/$USIGN_TARBALL"
    else
        curl -sSL -o "$CACHE/$USIGN_TARBALL" \
            "https://codeload.github.com/openwrt/usign/tar.gz/$USIGN_PIN"
    fi
fi
echo "$USIGN_SHA256  $CACHE/$USIGN_TARBALL" | sha256sum -c - >/dev/null

SRC="$WORK/usign-$USIGN_PIN"
rm -rf "$SRC"
mkdir -p "$SRC"
tar xf "$CACHE/$USIGN_TARBALL" -C "$SRC" --strip-components=1
cd "$SRC"

mkdir -p "$OUT/usr/bin" "$OUT/host"
CC=$CROSS_BIN/aarch64-linux-musl-gcc
STRIP=$CROSS_BIN/aarch64-linux-musl-strip
# -static: the binary must stand alone in the initramfs, where the
# compatibility plane's musl loader does not exist.
REPRO_CFLAGS=""
REPRO_LD=""
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    REPRO_CFLAGS="-ffile-prefix-map=$SRC=/src/usign -fdebug-prefix-map=$SRC=/src/usign -frandom-seed=v5"
    REPRO_LD="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi
$CC -O2 -Wall --std=gnu99 -static $REPRO_CFLAGS $REPRO_LD -o "$OUT/usr/bin/usign" $SOURCES
$STRIP "$OUT/usr/bin/usign"
cc -O2 -Wall --std=gnu99 -o "$OUT/host/usign" $SOURCES

# A sign/verify/tamper round trip on both targets before anything ships.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for bin in "$OUT/usr/bin/usign" "$OUT/host/usign"; do
    run() { [ "$bin" = "$OUT/usr/bin/usign" ] \
        && qemu-aarch64-static "$bin" "$@" || "$bin" "$@"; }
    echo probe > "$work/m"
    run -G -s "$work/s.key" -p "$work/p.pub" -c "usign_build selftest"
    run -S -s "$work/s.key" -m "$work/m" -x "$work/m.sig"
    run -V -p "$work/p.pub" -m "$work/m" -x "$work/m.sig" >/dev/null
    echo tampered >> "$work/m"
    if run -V -p "$work/p.pub" -m "$work/m" -x "$work/m.sig" >/dev/null 2>&1; then
        echo "usign_build: $bin verified a tampered manifest" >&2
        exit 3
    fi
    echo "selftest ok: $bin"
done

sha256sum "$OUT/usr/bin/usign" "$OUT/host/usign" | tee "$OUT/SHA256SUMS"
file "$OUT/usr/bin/usign" "$OUT/host/usign"
printf 'USIGN_BUILD_OK out=%s\n' "$OUT"
