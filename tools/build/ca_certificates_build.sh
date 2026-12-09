#!/bin/bash
set -eu
# Build the ca-certificates bundle (ADR-0024, roadmap P6.11) from the Debian
# source the pinned openwrt-mt6990 fork packages.
#
# Shape: the OpenWrt `ca-bundle` package's - one PEM bundle at
# OUT/etc/ssl/certs/ca-certificates.crt plus OUT/etc/ssl/cert.pem as a
# symlink. The `ca-certificates` package's shape (openssl hash symlinks per
# certificate) is not built: a read-only V5 rootfs needs the bundle, and the
# hash links are for OpenSSL's hashed-dir lookup only. update-ca-certificates
# is not staged either - it rewrites /etc/ssl/certs at run time, which a
# squashfs root cannot do; the bundle is regenerated at build time instead.
#
# Provenance: PKG_VERSION/PKG_HASH are asserted against the fork's package
# Makefile before the tarball is used, and the tarball is re-hashed against
# sources.lock. Runs inside WSL/Linux; no compiler and no toolchain needed.
# The host-side contract is tests/unit/test_ca_certificates_build.py.
ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CACHE=${CACHE:-$ROOT/_local/sources/pins}
WORK=${WORK:-$ROOT/_local/work/ca-certificates}
DEFAULT_FORK="$ROOT/_local/src/openwrt-mt6990-lg6851f"
[ -d "$DEFAULT_FORK" ] || DEFAULT_FORK="/root/lab-kernel/openwrt-mt6990-lg6851f"
FORK=${FORK:-$DEFAULT_FORK}
OUT=${OUT:?set OUT to the staging directory (e.g. _local/build/ca)}

CA_VER=20260601
CA_HASH=7ab6301f7f34eef90a4d278647c260bc0762e0e14561f4649854cf4b0d4bea21
CA_URL=https://deb.debian.org/debian/pool/main/c/ca-certificates/ca-certificates_${CA_VER}.tar.xz

die() { echo "ca_certificates_build: $*" >&2; exit 1; }

makefile=$FORK/package/system/ca-certificates/Makefile
[ -f "$makefile" ] || die "fork tree has no ca-certificates package (FORK=$FORK)"
grep -q "^PKG_VERSION:=${CA_VER}$" "$makefile" \
    || die "fork ca-certificates is not $CA_VER"
grep -q "^PKG_HASH:=${CA_HASH}$" "$makefile" \
    || die "fork ca-certificates hash is not the pinned one"

mkdir -p "$CACHE" "$WORK" "$OUT"
tar=$CACHE/ca-certificates.tar.xz
if [ ! -s "$tar" ] && [ -s "$CACHE/ca-certificates-20260601.xz" ]; then
    tar="$CACHE/ca-certificates-20260601.xz"
fi
if [ ! -s "$tar" ]; then
    curl -fsSL -o "$tar.part" "$CA_URL" || die "download failed: $CA_URL"
    mv "$tar.part" "$tar"
fi
echo "$CA_HASH  $tar" | sha256sum -c --quiet - \
    || die "ca-certificates tarball does not match its pin"

rm -rf "$WORK/src" "$WORK/inst"
mkdir -p "$WORK/src" "$WORK/inst/usr/share/ca-certificates"
tar xf "$tar" -C "$WORK/src" --strip-components=1
make -C "$WORK/src/mozilla" >/dev/null
make -C "$WORK/src" install DESTDIR="$WORK/inst" >/dev/null

certs=$(ls "$WORK/inst/usr/share/ca-certificates/mozilla"/*.crt | wc -l)
[ "$certs" -ge 100 ] || die "only $certs certificates; the source looks broken"

mkdir -p "$OUT/etc/ssl/certs"
cat "$WORK/inst/usr/share/ca-certificates/mozilla"/*.crt \
    > "$OUT/etc/ssl/certs/ca-certificates.crt"
ln -sf /etc/ssl/certs/ca-certificates.crt "$OUT/etc/ssl/cert.pem"

# The bundle must be PEM and must hold one block per certificate file.
blocks=$(grep -c '^-----BEGIN CERTIFICATE-----$' "$OUT/etc/ssl/certs/ca-certificates.crt")
[ "$blocks" -eq "$certs" ] \
    || die "bundle has $blocks blocks for $certs certificate files"

( cd "$OUT" && find . -type f ! -name SHA256SUMS -print0 \
    | sort -z | xargs -0 sha256sum > SHA256SUMS )
printf 'CA_BUNDLE_OK out=%s certs=%s blocks=%s bytes=%s version=%s\n' \
    "$OUT" "$certs" "$blocks" \
    "$(stat -c %s "$OUT/etc/ssl/certs/ca-certificates.crt")" "$CA_VER"
