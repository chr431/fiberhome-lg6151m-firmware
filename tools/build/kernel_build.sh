#!/bin/sh
set -eu
# Build a V5 kernel from a generation tree (ADR-0046).
#
# Four things are proved before the first make runs, and a failed one stops
# here. None of them has a switch:
#   1. the tree       kernel_generation.py verify: its manifest, the series
#                     reversed at fuzz 0, the composed DT, the recipe, its digest
#   2. the label      --gen is the tree's, and the registry's recipe for it
#   3. the toolchain  the compiler and the linker are toolchain.lock's
#   4. the directory  empty, or stamped with this generation, recipe and tree
#
# The clock is not the caller's. A generation under the ADR builds at its
# tree's commit time (KBUILD_BUILD_TIMESTAMP; in this tree that also sets the
# mtime of the built-in initramfs), so one recipe builds one Image. A legacy
# row - built before the ADR, at the wall clock - is reproduced by the
# two-pin procedure of docs/reference/kernel-build-governance.md section 9.3,
# from the pins in its row.
#
#   kernel_build.sh --src <generation tree> --out <dir> --config <merged config>
#                    --profile <profile conf> --build <O= dir> --gen g<N> [--fresh]
#
# Writes into --out: Image, mt6990-fiberhome-lg6151m.dtb, System.map, config,
# modules/, SHA256SUMS and kernel-build.json, the record of what made them.
# Host-side only; a tree that is not a generation tree is refused before any
# compiler runs (tests/unit/test_kernel_build.py).

SRC=""
OUT=""
CONFIG=""
PROFILE=""
BUILD=""
GEN=""
FRESH=0
while [ $# -gt 0 ]; do
    case "$1" in
        --src) SRC="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        --config) CONFIG="$2"; shift 2 ;;
        --profile) PROFILE="$2"; shift 2 ;;
        --build) BUILD="$2"; shift 2 ;;
        --gen) GEN="$2"; shift 2 ;;
        --fresh) FRESH=1; shift ;;
        *) echo "kernel_build: unknown argument: $1" >&2; exit 2 ;;
    esac
done
if [ -z "$SRC" ] || [ -z "$OUT" ] || [ -z "$CONFIG" ] || [ -z "$PROFILE" ] || [ -z "$GEN" ]; then
    echo "kernel_build: --src, --out, --config, --profile and --gen are required" >&2
    exit 2
fi
test -f "$CONFIG"
test -f "$PROFILE"
test -d "$SRC" || { echo "kernel_build: no tree $SRC" >&2; exit 2; }
SELF_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO=${V5_REPO:-$(CDPATH= cd -- "$SELF_DIR/../.." && pwd)}
PY=${PYTHON:-python3}
KG=$SELF_DIR/kernel_generation.py
SRC=$(CDPATH= cd -- "$SRC" && pwd -P)
OUT=$(readlink -f -m -- "$OUT")
BUILD=${BUILD:-$OUT/build}
BUILD=$(readlink -f -m -- "$BUILD")
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
STAMP=$BUILD/.v5-kbuild.json

json_field() {
    "$PY" -c 'import json, sys; value = json.load(sys.stdin).get(sys.argv[1]); print("" if value is None else value)' "$1"
}

fail() {
    echo "kernel_build: $*" >&2
    exit 3
}

# 1. the tree proves itself (the tool names the patch, file or digest at fault)
IDENT=$("$PY" "$KG" --repo "$REPO" verify --dir "$SRC" --gen "$GEN")
RECIPE=$(printf '%s\n' "$IDENT" | json_field recipe)
COMMIT_TIME=$(printf '%s\n' "$IDENT" | json_field commit_time)

# 2. the label: the registry's recipe for --gen is this tree's, or no row yet
ROW=$("$PY" "$KG" --repo "$REPO" check --gen "$GEN" --recipe "$RECIPE")
CLOCK=$(printf '%s\n' "$ROW" | json_field clock)
DATE=$(printf '%s\n' "$ROW" | json_field date)
CPIO_MTIME=$(printf '%s\n' "$ROW" | json_field cpio_mtime)

# 3. the toolchain is the locked one
"$PY" "$KG" --repo "$REPO" toolchain > /dev/null

# 4. the build directory: empty, or stamped with this generation, recipe and tree
if [ -e "$STAMP" ]; then
    if [ "$FRESH" = 1 ]; then
        rm -rf "$BUILD"
    else
        "$PY" "$KG" --repo "$REPO" stamp --kbuild "$BUILD" --tree "$SRC" > /dev/null
    fi
elif [ -e "$BUILD" ] && [ -n "$(ls -A "$BUILD" 2>/dev/null)" ]; then
    fail "$BUILD is not empty and carries no .v5-kbuild.json: it was made by"
    "  hand or by an older tool. --fresh replaces a stamped directory only;"
    "  remove this one by hand once you know what is in it"
fi
mkdir -p "$BUILD" "$OUT"
[ -e "$STAMP" ] || "$PY" "$KG" --repo "$REPO" stamp --kbuild "$BUILD" --tree "$SRC" > /dev/null
cp "$CONFIG" "$BUILD/.config"

kmake() {
    make -C "$SRC" O="$BUILD" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" "$@"
}

# The clock. It is an input of the recipe, so it is not the caller's to set.
for name in KBUILD_BUILD_TIMESTAMP KBUILD_BUILD_USER KBUILD_BUILD_HOST KBUILD_BUILD_VERSION; do
    eval "value=\${$name:-}"
    [ -z "$value" ] || fail "$name is set in the environment: the build takes its identity from the tree and the registry, not from the caller"
done
REAL_DATE=$(command -v date)
if [ "$CLOCK" = legacy ]; then
    [ -n "$DATE" ] && [ -n "$CPIO_MTIME" ] || fail "the row of $GEN carries no legacy clock pins (uts_version, cpio_mtime)"
    SHIM=$(mktemp -d)
    mkdir -p "$SHIM/bin"
    printf '#!/bin/sh\n# made by tools/build/kernel_build.sh: the legacy clock of a generation built before ADR-0046\n[ $# -eq 0 ] && { echo "%s"; exit 0; }\nexec %s "$@"\n' "$DATE" "$REAL_DATE" > "$SHIM/bin/date"
    chmod 0755 "$SHIM/bin/date"
    PATH=$SHIM/bin:$PATH
    export PATH
else
    KBUILD_BUILD_TIMESTAMP=$COMMIT_TIME
    export KBUILD_BUILD_TIMESTAMP
fi

kmake olddefconfig
# The config the profile asked for must be the config the kernel got: a missing
# dependency or a symbol that no longer exists disappears here, not at boot
# (kernel-config-audit 2026-11-24, section 6.1).
"$PY" "$SELF_DIR/config_resolved.py" --requested "$PROFILE" --resolved "$BUILD/.config"

kmake -j"$JOBS" Image dtbs modules

if [ "$CLOCK" = legacy ]; then
    # Second pin: the mtime usr/gen_init_cpio stamps the built-in initramfs
    # with (it reads time(NULL); the Makefile passes -d only under a commit
    # clock). kbuild has no goal for the host tool alone, so it is wrapped
    # where the first build left it and the link is done again with the
    # build counter back at its start: the same two steps as 2026-11-28.
    mv "$BUILD/usr/gen_init_cpio" "$BUILD/usr/gen_init_cpio.real"
    printf '#!/bin/sh\n# made by tools/build/kernel_build.sh: the second pin of a legacy clock\nexec "$(dirname "$0")/gen_init_cpio.real" -t %s "$@"\n' "$CPIO_MTIME" > "$BUILD/usr/gen_init_cpio"
    chmod 0755 "$BUILD/usr/gen_init_cpio"
    rm -f "$BUILD/.version"
    kmake -j"$JOBS" Image
fi

mkdir -p "$OUT"
cp "$BUILD/arch/arm64/boot/Image" "$OUT/Image"
cp "$BUILD/arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dtb" "$OUT/mt6990-fiberhome-lg6151m.dtb"
cp "$BUILD/System.map" "$OUT/System.map"
cp "$BUILD/.config" "$OUT/config"
# absolute: make runs in O=, and a relative path put the modules inside the
# build directory where nothing tracked knew they were (ADR-0046, finding 9)
mkdir -p "$OUT/modules"
kmake INSTALL_MOD_PATH="$OUT/modules" modules_install
(cd "$OUT" && sha256sum Image mt6990-fiberhome-lg6151m.dtb) > "$OUT/SHA256SUMS"
"$PY" "$KG" --repo "$REPO" record --kbuild "$BUILD" --out "$OUT" --requested "$CONFIG" \
    --clock "$CLOCK" --cpio-mtime "$CPIO_MTIME" > /dev/null
[ -z "${SHIM:-}" ] || rm -rf "$SHIM"
du -sh "$OUT/Image" "$OUT/mt6990-fiberhome-lg6151m.dtb" "$BUILD"
printf 'KERNEL_BUILD_OK gen=%s clock=%s recipe=%s image=%s dtb=%s modules=%s\n' \
    "$GEN" "$CLOCK" "$RECIPE" "$OUT/Image" "$OUT/mt6990-fiberhome-lg6151m.dtb" "$OUT/modules"
