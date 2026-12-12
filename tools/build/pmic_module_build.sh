#!/bin/bash
# Build the v5pmic out-of-tree kernel modules against a prepared kernel tree.
#
#   tools/build/pmic_module_build.sh --src <linux tree> [--obj <dir>] [--out <dir>] [--jobs N]
#
# The tree must already be configured and built (CONFIG_SPMI=m and
# CONFIG_SPMI_MTK_PMIF=m from configs/kernel/fragments/40-modem.conf); the
# script does not configure or build the kernel itself, it only builds the
# modules in src/lg6151m-pmic against it.  Run inside WSL/Linux.
#
# --obj is for a kernel built with O=<dir> (the source tree stays clean and
# .config and Module.symvers live in <dir>); without it the tree is in-tree.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)"
SRC=""
OBJ=""
OUT=""
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)"
CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}"
ARCH="${ARCH:-arm64}"

while [ $# -gt 0 ]; do
    case "$1" in
        --src) SRC="$2"; shift 2 ;;
        --obj) OBJ="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [ -z "$SRC" ] || [ ! -f "$SRC/Makefile" ]; then
    echo "usage: $0 --src <linux tree> [--obj <dir>] [--out <dir>]" >&2
    exit 2
fi
OUT="${OUT:-$ROOT/_local/build/pmic}"
BUILT="${OBJ:-$SRC}"

if ! grep -q '^CONFIG_SPMI=m' "$BUILT/.config" 2>/dev/null; then
    echo "tree is not configured for SPMI modules: $BUILT/.config" >&2
    exit 3
fi
if [ ! -f "$BUILT/Module.symvers" ]; then
    echo "tree has no Module.symvers; build the kernel modules once first" >&2
    exit 3
fi
OARG=()
if [ -n "$OBJ" ]; then
    OARG=("O=$OBJ")
fi

mkdir -p "$OUT"
# Out-of-tree builds want a directory that is not part of the kernel tree. The
# path is fixed, not mktemp: a module records the directory it was built in
# (measured 2026-11-27: the same source gave two .ko 8 bytes apart from two
# temporary directories), and an image wants the same bytes twice.
STAGE="$OUT/.stage"
rm -rf "$STAGE"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE"
cp "$ROOT/src/lg6151m-pmic/Makefile" "$ROOT/src/lg6151m-pmic"/*.c "$STAGE/"

# shellcheck disable=SC2086
make -C "$SRC" M="$STAGE" ${OARG+"${OARG[0]}"} ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
     -j"$JOBS" modules >"$OUT/build.log" 2>&1 || {
    tail -20 "$OUT/build.log" >&2
    exit 1
}

for ko in "$STAGE"/*.ko; do
    cp "$ko" "$OUT/"
done
sha256sum "$OUT"/*.ko | tee "$OUT/SHA256SUMS"
printf 'PMIC_MODULE_BUILD_OK out=%s\n' "$OUT"
