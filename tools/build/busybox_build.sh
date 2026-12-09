#!/bin/sh
# Build BusyBox 1.36.1 with the V5 full-function fragment. Run inside WSL/Linux.
# The source tree is external and pinned by sources.lock; it is not in git.
set -eu

ROOT="${ROOT:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
CROSS_BIN="${CROSS_BIN:-$ROOT/_local/toolchains/aarch64-linux-musl-cross/bin}"
if [ -d "$CROSS_BIN" ]; then
    export PATH="$CROSS_BIN:$PATH"
fi
SRC="${SRC:-$ROOT/_local/build/bb}"
OUT="${OUT:-$ROOT/_local/build/busybox-p1}"
CC="${CC:-aarch64-linux-musl-gcc}"
STRIP="${STRIP:-aarch64-linux-musl-strip}"
HOSTCC="${HOSTCC:-gcc}"
QEMU="${QEMU:-qemu-aarch64-static}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}"

if [ ! -d "$SRC" ] || [ ! -f "$SRC/Makefile" ]; then
    row=$(awk -F'\t' '$1=="busybox-1.36.1"{print $2"\t"$4; exit}' "$ROOT/sources.lock")
    [ -n "$row" ] || { echo "busybox_build: sources.lock has no busybox-1.36.1 row" >&2; exit 2; }
    URL=$(printf '%s' "$row" | cut -f1)
    PIN=$(printf '%s' "$row" | cut -f2)
    PINS="${PINS:-$ROOT/_local/sources/pins}"
    if [ -s "$PINS/busybox-1.36.1.tar.bz2" ]; then
        TARBALL="$PINS/busybox-1.36.1.tar.bz2"
    elif [ -s "$PINS/busybox-1.36.1.bz2" ]; then
        TARBALL="$PINS/busybox-1.36.1.bz2"
    else
        TARBALL="${TARBALL:-$PINS/busybox-1.36.1.tar.bz2}"
    fi
    mkdir -p "$PINS" "$(dirname "$SRC")"
    [ -s "$TARBALL" ] || { curl -fsSL -o "$TARBALL.part" "$URL" && mv "$TARBALL.part" "$TARBALL"; }
    echo "$PIN  $TARBALL" | sha256sum -c - >/dev/null
    mkdir -p "$SRC"
    tar -xjf "$TARBALL" -C "$SRC" --strip-components=1
fi
test -d "$SRC"
test -f "$SRC/Makefile"
mkdir -p "$(dirname "$OUT")"

export KCONFIG_NOTIMESTAMP=1 TZ=UTC LC_ALL=C
if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    export KBUILD_BUILD_TIMESTAMP="$(date -u -d "@$SOURCE_DATE_EPOCH" '+%Y-%m-%d %H:%M:%S UTC' 2>/dev/null || date -u '+%Y-%m-%d %H:%M:%S UTC')"
fi

cd "$SRC"
make allyesconfig >/dev/null
python3 "$ROOT/tools/build/config_merge.py" \
    --base "$SRC/.config" \
    --profile "$ROOT/configs/busybox/full.fragment" \
    --out "$SRC/.config.v5" --verify
cp "$SRC/.config.v5" "$SRC/.config"
yes '' | make oldconfig >/dev/null

# BusyBox's final BUFSIZ pass can return nonzero after producing a valid
# binary. Validate the artifact instead of trusting the target's exit code.
EXTRA_CFLAGS=""
EXTRA_LDFLAGS=""
if [ "${V5_REPRODUCIBLE:-0}" = "1" ] || [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    EXTRA_CFLAGS="-ffile-prefix-map=$SRC=/src/busybox -fdebug-prefix-map=$SRC=/src/busybox -frandom-seed=v5"
    EXTRA_LDFLAGS="-Wl,--build-id=none"
fi
if ! make -j"$JOBS" CC="$CC" HOSTCC="$HOSTCC" EXTRA_CFLAGS="$EXTRA_CFLAGS" EXTRA_LDFLAGS="$EXTRA_LDFLAGS" busybox_unstripped; then
    test -x "$SRC/busybox_unstripped" || exit 1
fi
test -x "$SRC/busybox_unstripped"
file "$SRC/busybox_unstripped" | grep -q 'ARM aarch64'
"$STRIP" -s --remove-section=.note --remove-section=.comment \
    "$SRC/busybox_unstripped" -o "$OUT"
chmod 755 "$OUT"

if [ -x "$QEMU" ] || command -v "$QEMU" >/dev/null 2>&1; then
    "$QEMU" "$OUT" --list 2>/dev/null | sed '/^$/d' > "$OUT.links"
else
    echo "qemu-aarch64-static is required to enumerate applets" >&2
    exit 1
fi
if [ "$(wc -l < "$OUT.links")" -lt 400 ]; then
    echo "BusyBox applet count below 400" >&2
    exit 1
fi
sha256sum "$OUT"
printf 'applets: %s\n' "$(wc -l < "$OUT.links")"
