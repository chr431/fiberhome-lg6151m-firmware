#!/bin/bash
set -euo pipefail
# Fast incremental V6 OpenWrt builder, auditor, and deterministic sysupgrade packer.
# Usage:
#   bash openwrt/scripts/v6_build_fast.sh --pkg <name>
#   bash openwrt/scripts/v6_build_fast.sh --rootfs
#   bash openwrt/scripts/v6_build_fast.sh --dtb
#   bash openwrt/scripts/v6_build_fast.sh --kernel
#   bash openwrt/scripts/v6_build_fast.sh --audit
#   bash openwrt/scripts/v6_build_fast.sh --sysupgrade [--version <ver>] [--out <tar>]
#   bash openwrt/scripts/v6_build_fast.sh --all

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export FORCE_UNSAFE_CONFIGURE=1

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_ROOT="${LG_REPO_ROOT:-$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)}"
OWRT_DIR="${OWRT_DIR:-/root/v6-openwrt/openwrt}"
TOOLCHAIN_LOCK="${TOOLCHAIN_LOCK:-$REPO_ROOT/toolchain.lock}"
# The cross compiler's directory is an identity, not a literal: it is recorded
# in toolchain.lock by tools/build/v6_toolchain_identity.py, which reads it from
# the prepared tree (ADR-0066 decision 2). An unreadable row leaves the PATH
# without it, and check_toolchain refuses before any build runs.
TOOLCHAIN_DIR_NAME=""
if [ -f "$TOOLCHAIN_LOCK" ]; then
    TOOLCHAIN_DIR_NAME=$(python3 "$REPO_ROOT/tools/build/v6_toolchain_identity.py" \
        --lock "$TOOLCHAIN_LOCK" --dir-name 2>/dev/null || true)
fi
export PATH="${TOOLCHAIN_DIR_NAME:+$OWRT_DIR/staging_dir/$TOOLCHAIN_DIR_NAME/bin:}$OWRT_DIR/staging_dir/host/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
# ccache sits beside the tree, not inside it, so cleaning the tree does not
# throw the cache away (v2.3 decision 2). The build reads it from the
# environment; a caller may point CCACHE_DIR anywhere.
CCACHE_DIR="${CCACHE_DIR:-$OWRT_DIR/../ccache}"
export CCACHE_DIR
STAGE_DIR="${STAGE_DIR:-$REPO_ROOT/_local/work/v6-stage}"
MTK_DIR="${MTK_DIR:-$REPO_ROOT/_local/mtk}"
# The image names the version the repository is at: the root VERSION file is the
# one place it is written (ADR-0060, D11), and LG_V6_VERSION is only an override
# for a rehearsal.
LG_V6_VERSION="${LG_V6_VERSION:-$(cat "$REPO_ROOT/VERSION" 2>/dev/null || true)}"
[ -n "$LG_V6_VERSION" ] || { echo "error: no $REPO_ROOT/VERSION and no LG_V6_VERSION" >&2; exit 1; }
SIGN_KEY="${SIGN_KEY:-$REPO_ROOT/_local/keys/v5-update/update.key}"
PUB_KEY="${PUB_KEY:-$REPO_ROOT/openwrt/feed/lg6151m-slot/files/etc/lg6151m/keys/update.pub}"
USIGN_BIN="${USIGN_BIN:-$OWRT_DIR/staging_dir/host/bin/usign}"
OUT_TAR=""
DIAG_FRAGMENTS=()

KBUILD_REL="build_dir/target-aarch64_cortex-a55+neon-vfpv4_musl/linux-mediatek_mt6990"
resolve_ksrc_dir() {
    local d kminor
    for d in "$OWRT_DIR/$KBUILD_REL"/linux-[0-9]*/; do
        if [ -d "$d" ]; then
            printf '%s\n' "${d%/}"
            return 0
        fi
    done
    kminor=$(awk -F= '/^LINUX_VERSION-6\.18/ {gsub(/[[:space:]]/, "", $2); print $2}' \
        "$OWRT_DIR/target/linux/generic/kernel-6.18" 2>/dev/null || true)
    printf '%s\n' "$OWRT_DIR/$KBUILD_REL/linux-6.18${kminor}"
}
KSRC_DIR="$(resolve_ksrc_dir)"
ROOTFS_OUT="$OWRT_DIR/bin/targets/mediatek/mt6990/openwrt-mediatek-mt6990-fiberhome_lg6151m-squashfs-rootfs_b.img"

PKGS=()
MODE=""

while [ $# -gt 0 ]; do
    case "$1" in
        --pkg)
            MODE="pkg"
            shift
            [ $# -gt 0 ] || { echo "error: --pkg requires a package name" >&2; exit 1; }
            PKGS+=("$1")
            ;;
        --version)
            shift
            [ $# -gt 0 ] || { echo "error: --version requires a version string" >&2; exit 1; }
            LG_V6_VERSION="$1"
            ;;
        --out)
            shift
            [ $# -gt 0 ] || { echo "error: --out requires a path" >&2; exit 1; }
            OUT_TAR="$1"
            ;;
        --diag-fragment)
            shift
            [ $# -gt 0 ] || { echo "error: --diag-fragment requires a path" >&2; exit 1; }
            DIAG_FRAGMENTS+=("$1")
            ;;
        --rootfs) MODE="rootfs" ;;
        --dtb) MODE="dtb" ;;
        --kernel) MODE="kernel" ;;
        --audit) MODE="audit" ;;
        --sysupgrade) MODE="sysupgrade" ;;
        --all) MODE="all" ;;
        --check-toolchain) MODE="check-toolchain" ;;
        -h|--help)
            sed -n '3,11p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "error: unknown option $1" >&2
            exit 1
            ;;
    esac
    shift
done

[ -n "$MODE" ] || { echo "error: specify --pkg <name> | --rootfs | --dtb | --kernel | --audit | --sysupgrade | --all" >&2; exit 1; }
mkdir -p "$STAGE_DIR"

check_toolchain() {
    [ -f "$TOOLCHAIN_LOCK" ] || { echo "error: missing $TOOLCHAIN_LOCK" >&2; exit 1; }
    command -v python3 >/dev/null 2>&1 || { echo "error: missing python3" >&2; exit 1; }
    if [ "${LG_SKIP_CROSS_CHECK:-0}" != "1" ]; then
        if [ -z "$TOOLCHAIN_DIR_NAME" ]; then
            echo "error: $TOOLCHAIN_LOCK has no v6-toolchain-dir row: record the tree's identity with python3 tools/build/v6_toolchain_identity.py --build-root \"$OWRT_DIR\" --write" >&2
            exit 1
        fi
        if ! command -v aarch64-openwrt-linux-musl-gcc >/dev/null 2>&1; then
            echo "error: missing OpenWrt cross compiler aarch64-openwrt-linux-musl-gcc in PATH" >&2
            exit 1
        fi
        local gcc_ver
        gcc_ver=$(aarch64-openwrt-linux-musl-gcc --version | head -n 1)
        echo "TOOLCHAIN_OK compiler=$gcc_ver"
        python3 "$REPO_ROOT/tools/build/v6_toolchain_identity.py" \
            --build-root "$OWRT_DIR" --lock "$TOOLCHAIN_LOCK" --check \
            || { echo "error: the prepared tree's toolchain is not the one $TOOLCHAIN_LOCK pins" >&2; exit 1; }
    fi
}

stage_rootfs() {
    [ -f "$ROOTFS_OUT" ] || { echo "error: missing rootfs output at $ROOTFS_OUT" >&2; exit 1; }
    cp "$ROOTFS_OUT" "$STAGE_DIR/rootfs-v6.squashfs"
    local sz rem pad sha
    sz=$(stat -c '%s' "$STAGE_DIR/rootfs-v6.squashfs")
    rem=$((sz % 4096))
    if [ "$rem" -ne 0 ]; then
        pad=$((4096 - rem))
        dd if=/dev/zero bs=1 count="$pad" >> "$STAGE_DIR/rootfs-v6.squashfs" 2>/dev/null
    fi
    sz=$(stat -c '%s' "$STAGE_DIR/rootfs-v6.squashfs")
    sha=$(sha256sum "$STAGE_DIR/rootfs-v6.squashfs" | cut -d' ' -f1)
    echo "ROOTFS_STAGED path=$STAGE_DIR/rootfs-v6.squashfs bytes=$sz sha256=$sha"
}

sync_platform_sh() {
    local dst="$OWRT_DIR/target/linux/mediatek/mt6990/base-files/lib/upgrade/platform.sh"
    mkdir -p "$(dirname "$dst")"
    cp "$REPO_ROOT/openwrt/target/base-files/lib/upgrade/platform.sh" "$dst"
    chmod 0755 "$dst"
}

# The kernel patch series lives in openwrt/target/mt6990/patches-6.18/ and
# openwrt/target/mt76/patches/: v6_prepare_tree.sh --series-only installs them
# into an existing tree and refuses prefix collisions.
install_series() {
    bash "$REPO_ROOT/openwrt/scripts/v6_prepare_tree.sh" --series-only --dest "$OWRT_DIR"
}

pack_sysupgrade() {
    local boot_img="$STAGE_DIR/boot-v6.img"
    local rootfs_img="$STAGE_DIR/rootfs-v6.squashfs"
    local out_tar="${OUT_TAR:-$STAGE_DIR/lg6151m-v6-sysupgrade.tar}"
    [ -f "$boot_img" ] && [ -f "$rootfs_img" ] || {
        echo "error: boot-v6.img and rootfs-v6.squashfs must both exist to pack sysupgrade" >&2
        exit 1
    }
    [ -x "$USIGN_BIN" ] || { echo "error: missing host usign at $USIGN_BIN" >&2; exit 1; }
    [ -f "$SIGN_KEY" ] || { echo "error: missing signing key at $SIGN_KEY" >&2; exit 1; }
    [ -f "$PUB_KEY" ] || { echo "error: missing public key at $PUB_KEY" >&2; exit 1; }
    local tar_sha
    (
        work=$(mktemp -d)
        trap 'rm -rf -- "$work"' EXIT
        boot_sz=$(stat -c '%s' "$boot_img")
        rootfs_sz=$(stat -c '%s' "$rootfs_img")
        boot_sha=$(sha256sum "$boot_img" | cut -d' ' -f1)
        rootfs_sha=$(sha256sum "$rootfs_img" | cut -d' ' -f1)
        cat > "$work/CONTROL" <<EOF
format=lg6151m-sysupgrade-v1
board=fiberhome,lg6151m
version=$LG_V6_VERSION
boot_size=$boot_sz
rootfs_size=$rootfs_sz
boot_sha256=$boot_sha
rootfs_sha256=$rootfs_sha
EOF
        "$USIGN_BIN" -S -m "$work/CONTROL" -s "$SIGN_KEY" -x "$work/CONTROL.sig"
        "$USIGN_BIN" -V -q -p "$PUB_KEY" -m "$work/CONTROL" -x "$work/CONTROL.sig"
        ln -s "$boot_img" "$work/boot.img"
        ln -s "$rootfs_img" "$work/rootfs.squashfs"
        mkdir -p "$(dirname "$out_tar")"
        tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
            -chf "$out_tar" -C "$work" CONTROL CONTROL.sig boot.img rootfs.squashfs
    )
    tar_sha=$(sha256sum "$out_tar" | cut -d' ' -f1)
    echo "SYSUPGRADE_PACKED path=$out_tar version=$LG_V6_VERSION bytes=$(stat -c '%s' "$out_tar") sha256=$tar_sha signed=usign"
}

pack_and_sign_boot() {
    cp "$OWRT_DIR/$KBUILD_REL/Image" "$STAGE_DIR/Image"
    cp "$OWRT_DIR/$KBUILD_REL/image-mt6990-fiberhome-lg6151m.dtb" "$STAGE_DIR/mt6990-fiberhome-lg6151m.dtb"
    python3 "$REPO_ROOT/tools/build/bootimg.py" \
        --config "$REPO_ROOT/configs/boot/lg6151m-boot-v2.json" \
        --kernel "$STAGE_DIR/Image" \
        --dtb "$STAGE_DIR/mt6990-fiberhome-lg6151m.dtb" \
        --out "$STAGE_DIR/boot-v6-unsigned.img" >/dev/null
    python3 "$REPO_ROOT/tools/build/mtk_sign.py" sign \
        --unsigned "$STAGE_DIR/boot-v6-unsigned.img" \
        --cert1 "$MTK_DIR/boot_cert1.der" \
        --cert2-template "$MTK_DIR/cert2.der" \
        --image-key "$MTK_DIR/IMAGE_prvk.pem" \
        --out "$STAGE_DIR/boot-v6.img" \
        --partition-size 33554432 >/dev/null
    python3 "$REPO_ROOT/tools/build/mtk_sign.py" verify \
        --image "$STAGE_DIR/boot-v6.img" \
        --unsigned "$STAGE_DIR/boot-v6-unsigned.img"
    local sha
    sha=$(sha256sum "$STAGE_DIR/boot-v6.img" | cut -d' ' -f1)
    echo "BOOT_SIGNED path=$STAGE_DIR/boot-v6.img bytes=33554432 sha256=$sha"
}

# The board DT is composed, not copied: the prepare script owns the board DT and
# its overlay patch (roadmap PR-4.2), so a kernel build asks it rather than
# assembling a second version of the same file here.
sync_dts() {
    bash "$REPO_ROOT/openwrt/scripts/v6_prepare_tree.sh" --dts-only --dest "$OWRT_DIR"
    local composed="$OWRT_DIR/target/linux/mediatek/dts/mt6990-fiberhome-lg6151m.dts"
    [ -f "$composed" ] || { echo "error: missing composed board DT at $composed" >&2; exit 1; }
    if [ -d "$KSRC_DIR/arch/arm64/boot/dts/mediatek" ]; then
        cp "$composed" "$KSRC_DIR/arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dts"
    fi
}

sync_kcfg() {
    local args=(--kconfig-only --dest "$OWRT_DIR") df
    if [ "${#DIAG_FRAGMENTS[@]}" -gt 0 ]; then
        for df in "${DIAG_FRAGMENTS[@]}"; do
            args+=(--diag-fragment "$df")
        done
    fi
    bash "$REPO_ROOT/openwrt/scripts/v6_prepare_tree.sh" "${args[@]}"
}

verify_kernel_profile() {
    local kcfg_path="${1:-$KSRC_DIR/.config}"
    local args=(
        --kernel-profile
        --kernel-config-file "$kcfg_path"
        --fragments
        "$REPO_ROOT/openwrt/target/config-6.18-mt6990.fragment"
        "$REPO_ROOT/openwrt/target/config-6.18-lg6151m.fragment"
        "$REPO_ROOT/openwrt/target/config-6.18-hardening.fragment"
    ) df
    if [ "${#DIAG_FRAGMENTS[@]}" -gt 0 ]; then
        for df in "${DIAG_FRAGMENTS[@]}"; do
            args+=(--diag-fragment "$df")
        done
    fi
    python3 "$REPO_ROOT/tools/build/v6_image_audit.py" "${args[@]}"
}

run_image_audit() {
    local audit_json="$STAGE_DIR/v6-image-audit.json"
    local lic_dir="$STAGE_DIR/licenses"
    local lic_manifest="$lic_dir/licenses.manifest"
    local sbom_json="$STAGE_DIR/sbom-v6.spdx.json"
    local cve_tsv="$STAGE_DIR/v6-cve-view.tsv"
    local kcfg_built=""
    local krel_built=""
    local kdir

    for kdir in "$OWRT_DIR"/build_dir/target-*/linux-mediatek_mt6990/linux-*; do
        [ -d "$kdir" ] || continue
        [ -f "$kdir/.config" ] && kcfg_built="$kdir/.config"
        [ -f "$kdir/include/config/kernel.release" ] && krel_built="$kdir/include/config/kernel.release"
        break
    done

    make -C "$OWRT_DIR" json_overview_image_info >/dev/null

    python3 "$REPO_ROOT/tools/build/v6_licenses_manifest.py" \
        --build-root "$OWRT_DIR" \
        --profile fiberhome_lg6151m \
        --feed-dir "$REPO_ROOT/openwrt/feed" \
        --out "$lic_manifest" \
        --strict

    local manifest_file=""
    local mf
    for mf in "$OWRT_DIR"/bin/targets/mediatek/mt6990/*fiberhome_lg6151m*.manifest; do
        [ -f "$mf" ] && manifest_file="$mf" && break
    done

    local audit_args=(
        --build-root "$OWRT_DIR"
        --licenses-dir "$lic_dir"
        --require-licenses
        --out "$audit_json"
    )
    [ -n "$manifest_file" ] && audit_args+=(--manifest "$manifest_file")
    [ -f "$STAGE_DIR/rootfs-v6.squashfs" ] && audit_args+=(--rootfs "$STAGE_DIR/rootfs-v6.squashfs")
    [ -n "$kcfg_built" ] && audit_args+=(--kernel-config-file "$kcfg_built")
    [ -n "$krel_built" ] && audit_args+=(--kernel-release "$krel_built")

    python3 "$REPO_ROOT/tools/build/v6_image_audit.py" "${audit_args[@]}"
    [ -n "$kcfg_built" ] && verify_kernel_profile "$kcfg_built"
    python3 "$REPO_ROOT/tools/build/sbom.py" --v6-audit "$audit_json" --out "$sbom_json"
    python3 "$REPO_ROOT/tools/build/v6_cve_view.py" --audit "$audit_json" --out "$cve_tsv"
    python3 "$REPO_ROOT/tools/build/v6_cve_view.py" --audit "$audit_json" --out "$cve_tsv" --check
    echo "IMAGE_AUDIT path=$audit_json sbom=$sbom_json cve_view=$cve_tsv"
}

t0=$(date +%s)

case "$MODE" in
    check-toolchain)
        check_toolchain
        ;;
    audit)
        run_image_audit
        ;;
    sysupgrade)
        pack_sysupgrade
        ;;
    pkg)
        check_toolchain
        cd "$OWRT_DIR"
        targets=()
        for p in "${PKGS[@]}"; do
            targets+=("package/feeds/lg6151m/$p/compile")
        done
        make "${targets[@]}" package/install target/install -j"$JOBS" LG_REPO_ROOT="$REPO_ROOT" LG_V6_VERSION="$LG_V6_VERSION"
        stage_rootfs
        ;;
    rootfs)
        check_toolchain
        cd "$OWRT_DIR"
        sync_platform_sh
        make package/feeds/lg6151m/lg6151m-base-files/clean LG_REPO_ROOT="$REPO_ROOT" LG_V6_VERSION="$LG_V6_VERSION"
        make \
            package/base-files/compile \
            package/feeds/lg6151m/lg6151m-base-files/compile \
            package/feeds/lg6151m/lg6151m-slot/compile \
            package/feeds/lg6151m/lg6151m-hw/compile \
            package/feeds/lg6151m/lg6151m-modem/compile \
            package/feeds/lg6151m/luci-app-lg6151m/compile \
            package/install target/install -j"$JOBS" LG_REPO_ROOT="$REPO_ROOT" LG_V6_VERSION="$LG_V6_VERSION"
        stage_rootfs
        [ -f "$STAGE_DIR/boot-v6.img" ] && pack_sysupgrade
        run_image_audit
        ;;
    dtb)
        check_toolchain
        cd "$OWRT_DIR"
        sync_dts
        make -C "$KSRC_DIR" ARCH=arm64 CROSS_COMPILE=aarch64-openwrt-linux-musl- \
            mediatek/mt6990-fiberhome-lg6151m.dtb -j"$JOBS"
        cp "$KSRC_DIR/arch/arm64/boot/dts/mediatek/mt6990-fiberhome-lg6151m.dtb" \
            "$OWRT_DIR/$KBUILD_REL/image-mt6990-fiberhome-lg6151m.dtb"
        pack_and_sign_boot
        ;;
    kernel)
        check_toolchain
        cd "$OWRT_DIR"
        sync_dts
        sync_kcfg
        install_series
        make target/linux/compile -j"$JOBS" LG_REPO_ROOT="$REPO_ROOT"
        verify_kernel_profile
        pack_and_sign_boot
        ;;
    all)
        check_toolchain
        cd "$OWRT_DIR"
        sync_dts
        sync_kcfg
        sync_platform_sh
        install_series
        make package/feeds/lg6151m/lg6151m-base-files/clean LG_REPO_ROOT="$REPO_ROOT" LG_V6_VERSION="$LG_V6_VERSION"
        make target/linux/compile \
            package/base-files/compile \
            package/feeds/lg6151m/lg6151m-base-files/compile \
            package/feeds/lg6151m/lg6151m-slot/compile \
            package/feeds/lg6151m/lg6151m-hw/compile \
            package/feeds/lg6151m/lg6151m-modem/compile \
            package/feeds/lg6151m/luci-app-lg6151m/compile \
            package/install target/install -j"$JOBS" LG_REPO_ROOT="$REPO_ROOT" LG_V6_VERSION="$LG_V6_VERSION"
        pack_and_sign_boot
        verify_kernel_profile
        stage_rootfs
        pack_sysupgrade
        run_image_audit
        # List first, then match: grep -q closes the pipe as soon as it finds
        # one name, which can make unsquashfs die on SIGPIPE and turn the
        # refusal into a silent pipeline pass. Match path components, not
        # substrings: the Aurora theme legitimately ships an OpenClash CSS
        # patch filename, which is not the OpenClash package.
        rootfs_list="$STAGE_DIR/rootfs-v6.list"
        unsquashfs -l "$ROOTFS_OUT" > "$rootfs_list"
        if grep -iE '/(adbd|openclash)(/|$)|lg6851f' "$rootfs_list"; then
            echo "error: forbidden files found in rootfs" >&2
            exit 1
        fi
        echo "ROOTFS_CLEAN: zero lg6851f/adbd/openclash files"
        ;;
esac

t1=$(date +%s)
echo "ELAPSED=$((t1 - t0))s mode=$MODE jobs=$JOBS"
