#!/bin/bash
# Build nftables 1.1.7 for aarch64 musl (static) from pinned upstream sources.
# libmnl 1.0.5, libnftnl 1.3.2 and nftables 1.1.7 are sources.lock rows; every
# tarball is hashed against its row before it is unpacked. Output is a single
# static binary, nothing is installed on a device.
set -eu
ROOT=${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}
export PATH=${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}:$PATH
PINS=${PINS:-$ROOT/_local/sources/pins}
SRC=${SRC:-$ROOT/_local/work/nftables}
WORK=${WORK:-$SRC}
P=${PREFIX:-$WORK/nft-inst}
OUT=${OUT:-}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 8)}
mkdir -p "$PINS" "$WORK"
cd "$WORK"
row() { awk -F'\t' -v n="$1" '$1==n{print $2"\t"$4}' "$ROOT/sources.lock"; }
fetch() {
    name=$1
    url=$(row "$name" | cut -f1)
    want=$(row "$name" | cut -f2)
    file=$(basename "${url%%\?*}")
    ext=${file##*.}
    if [ -s "$PINS/$file" ]; then
        tarfile="$PINS/$file"
    elif [ -s "$PINS/$name.$ext" ]; then
        tarfile="$PINS/$name.$ext"
    elif [ -s "$SRC/$file" ]; then
        tarfile="$SRC/$file"
    else
        tarfile="$PINS/$file"
        curl -fsSL -o "$tarfile.part" "$url"
        mv "$tarfile.part" "$tarfile"
    fi
    echo "$want  $tarfile" | sha256sum -c - >/dev/null \
        || { echo "nftables_build: $tarfile is not the sources.lock pin" >&2; exit 1; }
    eval "${2}=\"\$tarfile\""
}
fetch libmnl-1.0.5 TAR_MNL
fetch libnftnl-1.3.2 TAR_NFTNL
fetch nftables-1.1.7 TAR_NFT
rm -rf libmnl-1.0.5 libnftnl-1.3.2 nftables-1.1.7
tar xf "$TAR_MNL" && tar xf "$TAR_NFTNL" && tar xf "$TAR_NFT"
REPRO_CFLAGS=""
REPRO_LDFLAGS=""
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    REPRO_CFLAGS="-Os -ffile-prefix-map=$WORK=/src/nftables -fdebug-prefix-map=$WORK=/src/nftables -frandom-seed=v5"
    REPRO_LDFLAGS="-Wl,--build-id=none"
    export TZ=UTC LC_ALL=C
fi
cd libmnl-1.0.5
./configure --host=aarch64-linux-musl --prefix="$P" --disable-shared --enable-static CC=aarch64-linux-musl-gcc CFLAGS="$REPRO_CFLAGS" >/dev/null
make -j"$JOBS" ARFLAGS="rcD" >/dev/null && make install >/dev/null
cd ../libnftnl-1.3.2
./configure --host=aarch64-linux-musl --prefix="$P" --disable-shared --enable-static CC=aarch64-linux-musl-gcc CFLAGS="$REPRO_CFLAGS" LIBMNL_CFLAGS="-I$P/include" LIBMNL_LIBS="-L$P/lib -lmnl" >/dev/null
make -j"$JOBS" ARFLAGS="rcD" >/dev/null && make install >/dev/null
cd ../nftables-1.1.7
# --with-mini-gmp: avoids a libgmp build; --without-cli: no libedit/readline.
./configure --host=aarch64-linux-musl --prefix="$P" --sysconfdir=/etc --disable-shared --enable-static --without-json --disable-man-doc --disable-debug --with-mini-gmp --without-cli CC=aarch64-linux-musl-gcc CFLAGS="$REPRO_CFLAGS" LIBMNL_CFLAGS="-I$P/include" LIBMNL_LIBS="-L$P/lib -lmnl" LIBNFTNL_CFLAGS="-I$P/include" LIBNFTNL_LIBS="-L$P/lib -lnftnl" >/dev/null
make -j"$JOBS" LDFLAGS="-static -L$P/lib $REPRO_LDFLAGS" >/dev/null
aarch64-linux-musl-strip src/nft
if [ -n "$OUT" ]; then
    mkdir -p "$OUT"
    cp src/nft "$OUT/nft"
    chmod 0755 "$OUT/nft"
fi
echo "nft: $(sha256sum src/nft)"