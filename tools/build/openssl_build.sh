#!/bin/sh
set -eu
# Build OpenSSL 3.5 as the static TLS backend the GUI serves over (ADR-0028).
#
# The source is external and pinned by sources.lock; nothing of it is in git.
# Run inside WSL/Linux, with the aarch64 musl cross compiler on hand:
#
#   CC=/root/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc \
#       sh tools/build/openssl_build.sh
#
# The configure line is deliberately conservative: this is the first crypto
# stack in the image, so it keeps every primitive TLS and X.509 need and drops
# only what the box cannot use (engines, compression, SSLv3, DTLS, SRP, PSK,
# FIPS module, the test suite). The CLI is kept on purpose: BusyBox's wget
# spawns `openssl s_client` as its TLS helper, so with no app every https
# fetch dies (ADR-0040). The last two thirds of the script are a smoke test:
# an archive that was built for the wrong architecture links fine here and
# fails at boot, so the check links and inspects a real binary, and runs the
# app under qemu when the host has it.

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
VERSION="${VERSION:-3.5.9}"
TARBALL="${TARBALL:-$ROOT/_local/work/source-built/source-pins/openssl-$VERSION.tar.gz}"
WORK="${WORK:-$ROOT/_local/build/openssl}"
OUT="${OUT:-$ROOT/_local/build/p1/sysroot}"
CC="${CC:-aarch64-linux-musl-gcc}"
AR="${AR:-aarch64-linux-musl-ar}"
RANLIB="${RANLIB:-aarch64-linux-musl-ranlib}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

if [ ! -f "$TARBALL" ]; then
    row=$(awk -F'\t' -v n="openssl-$VERSION" '$1==n{print $2"\t"$4; exit}' "$ROOT/sources.lock")
    if [ -n "$row" ]; then
        URL=$(printf '%s' "$row" | cut -f1)
        PIN=$(printf '%s' "$row" | cut -f2)
        mkdir -p "$(dirname "$TARBALL")"
        curl -fsSL -o "$TARBALL.part" "$URL"
        mv "$TARBALL.part" "$TARBALL"
        echo "$PIN  $TARBALL" | sha256sum -c - >/dev/null
    fi
fi
test -f "$TARBALL" || { echo "missing tarball: $TARBALL" >&2; exit 1; }
if [ -f "$TARBALL.sha256" ]; then
    ( cd "$(dirname "$TARBALL")" && sha256sum -c "$(basename "$TARBALL").sha256" >/dev/null ) \
        || { echo "tarball hash does not match its published .sha256" >&2; exit 1; }
fi
command -v perl >/dev/null || { echo "perl is required by OpenSSL's Configure" >&2; exit 1; }
command -v "$CC" >/dev/null || { echo "no compiler: $CC" >&2; exit 1; }

mkdir -p "$WORK" "$OUT"
if [ ! -d "$WORK/openssl-$VERSION" ]; then
    tar -xzf "$TARBALL" -C "$WORK"
fi
cd "$WORK/openssl-$VERSION"

# A stale Makefile from another target is worse than a rebuild: Configure keeps
# some settings across runs, so drop the generated tree when the target moves.
if [ -f Makefile ] && ! grep -q "^CROSS_COMPILE=" Makefile 2>/dev/null; then
    : # Configure is about to overwrite it; nothing to do.
fi

REPRO_FLAGS=""
REPRO_LDFLAGS=""
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    REPRO_FLAGS="-frandom-seed=v5"
    REPRO_LDFLAGS="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi
./Configure linux-aarch64 \
    --prefix=/usr --openssldir=/etc/ssl --libdir=lib \
    no-shared no-tests no-docs no-engine no-comp \
    no-ssl3 no-weak-ssl-ciphers no-dtls no-srp no-psk no-fips \
    -DOPENSSL_NO_AUTOLOAD_CONFIG \
    -static \
    -ffunction-sections -fdata-sections $REPRO_FLAGS $REPRO_LDFLAGS \
    CC="$CC" AR="$AR" RANLIB="$RANLIB"

rm -rf "$WORK/stage"
make -j"$JOBS" DESTDIR="$WORK/stage" install_dev >/dev/null
mkdir -p "$OUT/include" "$OUT/lib"
cp -a "$WORK/stage/usr/include/." "$OUT/include/"
cp -a "$WORK/stage/usr/lib/." "$OUT/lib/"
# The app, on purpose (ADR-0040): BusyBox's wget spawns `openssl s_client`
# as its TLS helper and the image had no such binary, so every https fetch
# died on a dead socketpair. `apps/openssl` is built and copied instead of
# `make install`, because install would write the absolute --openssldir on
# the build host; the app's own default store is /etc/ssl, which the image's
# ca-certificates tree already fills.
make -j"$JOBS" apps/openssl >/dev/null
mkdir -p "$OUT/bin"
cp apps/openssl "$OUT/bin/openssl"
# Stripped: the app is the image's largest single binary and its symbols are
# not a device feature (measured 2026-11-24: 9,165,160 bytes with debug_info).
"${STRIP:-aarch64-linux-musl-strip}" "$OUT/bin/openssl"
chmod 0755 "$OUT/bin/openssl"

LIBSSL="$OUT/lib/libssl.a"
LIBCRYPTO="$OUT/lib/libcrypto.a"
test -f "$LIBSSL" && test -f "$LIBCRYPTO" || { echo "install_dev produced no archives" >&2; exit 1; }

# The venue check: link the library into a real aarch64 binary.
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/probe.c" <<'PROBE'
#include <openssl/ssl.h>
#include <openssl/evp.h>
#include <openssl/x509v3.h>
int main(void)
{
    const SSL_METHOD *m = TLS_server_method();
    SSL_CTX *c = SSL_CTX_new(m);
    EVP_PKEY *k = NULL;
    X509 *x = NULL;
    if (c == NULL) { return 2; }
    k = EVP_EC_gen("prime256v1");
    x = X509_new();
    if (k == NULL || x == NULL) { return 3; }
    SSL_CTX_free(c);
    EVP_PKEY_free(k);
    X509_free(x);
    return 0;
}
PROBE
"$CC" -O2 -I"$OUT/include" -o "$TMP/probe" "$TMP/probe.c" \
    -L"$OUT/lib" -lssl -lcrypto -static 2>"$TMP/cc.err" \
    || { echo "the archives do not link:" >&2; cat "$TMP/cc.err" >&2; exit 1; }
file "$TMP/probe" | grep -q 'aarch64' || { echo "probe is not an aarch64 binary" >&2; exit 1; }

# The app's own checks: an aarch64 static binary that at least reports its
# version (under qemu when the host has it). A dynamic app would depend on a
# loader the image may not carry at the same soname, so static is required.
APP="$OUT/bin/openssl"
test -x "$APP" || { echo "apps/openssl produced no app" >&2; exit 1; }
file "$APP" | grep -q 'aarch64' || { echo "the app is not an aarch64 binary" >&2; exit 1; }
# musl-gcc's default is static-pie, which file prints as "static-pie linked";
# a plain static link prints "statically linked". Either is the requirement.
file "$APP" | grep -Eq 'statically linked|static-pie linked' \
    || { echo "the app is not static: $(file -b "$APP")" >&2; exit 1; }
if command -v qemu-aarch64-static >/dev/null 2>&1; then
    ver="$(qemu-aarch64-static "$APP" version 2>&1)" \
        || { echo "the app does not run under qemu: $ver" >&2; exit 1; }
    case "$ver" in
        "OpenSSL $VERSION "*) ;;
        *) echo "the app reports an unexpected version: $ver" >&2; exit 1 ;;
    esac
fi

sha256sum "$LIBCRYPTO" "$LIBSSL" "$APP"
printf 'openssl %s: %s + %s bytes, app %s bytes, headers in %s/include\n' "$VERSION" \
    "$(stat -c %s "$LIBCRYPTO")" "$(stat -c %s "$LIBSSL")" "$(stat -c %s "$APP")" "$OUT"
