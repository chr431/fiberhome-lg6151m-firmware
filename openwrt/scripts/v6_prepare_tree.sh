#!/bin/bash
# The one entry point that creates or checks the V6 base tree.
#
#   v6_prepare_tree.sh --from-zero [--dest <dir>] [--archive <tarball>] [--feed <dir>]
#   v6_prepare_tree.sh --verify [--dest <dir>]
#   v6_prepare_tree.sh --plan [--dest <dir>] [--archive <tarball>] [--feed <dir>]
#   v6_prepare_tree.sh --series-only --dest <dir>
#   v6_prepare_tree.sh --dts-only --dest <dir>
#   v6_prepare_tree.sh --kconfig-only --dest <dir> [--diag-fragment <file>] [--no-defconfig]
#
# --from-zero refuses a destination that already exists. The base tree is
# obtained from the pin in sources.lock, verified, unpacked, stripped of the
# exclusion list, and changed only by the rows in openwrt/target/overlay.tsv.
# The kernel patch series lives directly in openwrt/target/mt6990/patches-6.18/
# (9800..9999) and openwrt/target/mt76/patches/, declared via overlay.tsv.
# --series-only reinstalls those patch directories into an existing tree.
# --verify recomputes every derived file and refuses a difference. --plan
# prints the same steps and touches nothing.
#
# --dest defaults to $OWRT_DIR, a native Linux path: a tree on a /mnt
# (9p/drvfs) mount takes minutes longer per kernel target, so that destination
# is refused unless --allow-drvfs is given (v2.3 decision 2).
set -eu
set -o pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

# Where the tree goes when --dest is not given: a native Linux filesystem by
# default, because a 9p/drvfs mount makes every kernel target minutes slower
# (v2.3 decision 2).
OWRT_DIR=${OWRT_DIR:-/root/v6-openwrt/openwrt}

MODE=""
DEST=""
ARCHIVE=""
FEED=""
ROOT=""
WORK=""
DEST_CREATED=0
OK=0
ALLOW_DRVFS=0
DIAG_FRAGMENTS=()
NO_DEFCONFIG=0
KCFG_APPLIED=0
KCFG_VERIFIED=0

usage() {
    sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'
}

fail() {
    echo "v6_prepare_tree: $*" >&2
    exit 1
}

say() {
    echo "v6_prepare_tree: $*"
}

# The tree is built where the kernel build is fast: a destination under /mnt
# is a 9p/drvfs mount, and a kernel target there takes minutes (v2.3
# decision 2). The refusal names the three ways past it.
refuse_slow_fs() {
    case "$1" in
        /mnt/*)
            [ "$ALLOW_DRVFS" = 1 ] && return 0
            fail "$1 is on a /mnt (9p/drvfs) mount: every kernel target takes minutes longer there, so pass --dest <native path>, set OWRT_DIR, or pass --allow-drvfs (v2.3 decision 2)"
            ;;
    esac
}

cleanup() {
    if [ -n "$WORK" ]; then
        rm -rf "$WORK"
    fi
    if [ "$DEST_CREATED" = 1 ] && [ "$OK" != 1 ]; then
        say "removing the incomplete destination $DEST"
        rm -rf "$DEST"
    fi
}
trap cleanup EXIT HUP INT TERM

need_value() {
    [ "$2" -ge 2 ] || fail "$1 needs a value"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --from-zero) MODE=from-zero; shift ;;
        --verify) MODE=verify; shift ;;
        --plan) MODE=plan; shift ;;
        --series-only) MODE=series; shift ;;
        --dts-only) MODE=dts; shift ;;
        --kconfig-only) MODE=kconfig; shift ;;
        --diag-fragment) need_value "$1" "$#"; DIAG_FRAGMENTS+=("$2"); shift 2 ;;
        --no-defconfig) NO_DEFCONFIG=1; shift ;;
        --dest) need_value "$1" "$#"; DEST=$2; shift 2 ;;
        --archive) need_value "$1" "$#"; ARCHIVE=$2; shift 2 ;;
        --feed) need_value "$1" "$#"; FEED=$2; shift 2 ;;
        --root) need_value "$1" "$#"; ROOT=$2; shift 2 ;;
        --allow-drvfs) ALLOW_DRVFS=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) fail "unknown argument: $1 (try --help)" ;;
    esac
done

[ -n "$MODE" ] || fail "choose --from-zero, --verify or --plan (try --help)"
[ -n "$DEST" ] || DEST=$OWRT_DIR

if [ -z "$ROOT" ]; then
    ROOT=$REPO_ROOT
fi
[ -d "$ROOT" ] || fail "repository root does not exist: $ROOT"
ROOT=$(CDPATH= cd -- "$ROOT" && pwd)

if [ -n "$FEED" ]; then
    [ -d "$FEED" ] || fail "local feed directory does not exist: $FEED"
    FEED=$(CDPATH= cd -- "$FEED" && pwd)
fi

LOCK=$ROOT/sources.lock
FEEDS=$ROOT/openwrt/feeds.lock
REGISTRY=$ROOT/openwrt/target/overlay.tsv
DTS_SRC=$ROOT/board/lg6151m/mt6990-fiberhome-lg6151m.dts
DTS_OVERLAY=$ROOT/openwrt/kernel/dts/v6-overlay.patch
DTS_IN_TREE=target/linux/mediatek/dts/mt6990-fiberhome-lg6151m.dts
MT6990_PATCHES=$ROOT/openwrt/target/mt6990/patches-6.18
MT76_PATCHES=$ROOT/openwrt/target/mt76/patches
[ -f "$LOCK" ] || fail "missing $LOCK"
[ -f "$FEEDS" ] || fail "missing $FEEDS"
[ -f "$REGISTRY" ] || fail "missing $REGISTRY"
[ -d "$MT6990_PATCHES" ] || fail "missing $MT6990_PATCHES"
[ -d "$MT76_PATCHES" ] || fail "missing $MT76_PATCHES"
[ -f "$DTS_SRC" ] || fail "missing $DTS_SRC"
[ -f "$DTS_OVERLAY" ] || fail "missing $DTS_OVERLAY"

BASE_ROW=openwrt-upstream
BASE_LINE=$(awk -F'\t' -v n="$BASE_ROW" '$1 == n { print; exit }' "$LOCK")
[ -n "$BASE_LINE" ] || fail "sources.lock has no row $BASE_ROW"
BASE_URL=$(printf '%s\n' "$BASE_LINE" | cut -f2)
BASE_REF=$(printf '%s\n' "$BASE_LINE" | cut -f3)
BASE_SHA=$(printf '%s\n' "$BASE_LINE" | cut -f4)
BASE_NOTES=$(printf '%s\n' "$BASE_LINE" | cut -f6)
[ -n "$BASE_URL" ] && [ -n "$BASE_REF" ] && [ -n "$BASE_SHA" ] || fail "sources.lock row $BASE_ROW is incomplete"
TREE_ID=$(printf '%s\n' "$BASE_NOTES" | sed -n 's/.*tree=\([0-9a-f]\{40\}\).*/\1/p')
[ -n "$TREE_ID" ] || fail "sources.lock row $BASE_ROW has no tree=<sha> note; a download cannot be verified"

overlay_rows() {
    awk -F'\t' '
        /^#/ { next }
        NF == 0 { next }
        !seen && $1 == "path" && $2 == "kind" && $3 == "source" && $4 == "reason" { seen = 1; next }
        { print }
    ' "$REGISTRY"
}

feed_rows() {
    awk -F'\t' '
        /^#/ { next }
        NF == 0 { next }
        !seen && $1 == "feed" && $2 == "url" && $3 == "commit" { seen = 1; next }
        {
            if (length($3) != 40 || $3 !~ /^[0-9a-f]+$/) {
                printf "feeds.lock: %s has no full 40-hex commit\n", $1 > "/dev/stderr"
                bad = 1
            }
            print
        }
        END { exit bad }
    ' "$FEEDS"
}


apply_dts() {
    local dest=$1
    mkdir -p "$(dirname -- "$dest/$DTS_IN_TREE")"
    cp -p "$DTS_SRC" "$dest/$DTS_IN_TREE"
    patch -p1 -s -d "$dest" -i "$DTS_OVERLAY" || fail "the DTS overlay does not apply to $DTS_IN_TREE"
    say "composed $DTS_IN_TREE from the board DT and openwrt/kernel/dts/v6-overlay.patch"
}

verify_dts() {
    local dest=$1 expected=$WORK/dts-root
    mkdir -p "$expected/$(dirname -- "$DTS_IN_TREE")"
    cp -p "$DTS_SRC" "$expected/$DTS_IN_TREE"
    patch -p1 -s -d "$expected" -i "$DTS_OVERLAY" || fail "the DTS overlay does not apply to the board DT"
    cmp -s "$expected/$DTS_IN_TREE" "$dest/$DTS_IN_TREE" || fail "$DTS_IN_TREE is not the board DT plus openwrt/kernel/dts/v6-overlay.patch"
}

# Copy a repository patch directory into the prepared tree and refuse any
# numeric prefix collision with patches already present from upstream.
install_patch_dir() {
    local dest=$1 src_dir=$2 rel_target=$3
    local dst_dir=$dest/$rel_target
    local f base num existing ebase count=0
    [ -d "$src_dir" ] || fail "missing patch directory: $src_dir"
    mkdir -p "$dst_dir"
    for f in "$src_dir"/*.patch; do
        [ -f "$f" ] || continue
        base=$(basename -- "$f")
        num=${base%%-*}
        for existing in "$dst_dir"/"$num"-*.patch; do
            [ -f "$existing" ] || continue
            ebase=$(basename -- "$existing")
            [ "$ebase" = "$base" ] && continue
            fail "patch prefix collision in $rel_target: $base vs existing $ebase"
        done
        cp -p "$f" "$dst_dir/$base"
        count=$((count + 1))
    done
    say "installed $count patches into $rel_target from $src_dir"
}

verify_patch_dir() {
    local dest=$1 src_dir=$2 rel_target=$3
    local dst_dir=$dest/$rel_target
    local f base num existing ebase
    [ -d "$src_dir" ] || fail "missing patch directory: $src_dir"
    for f in "$src_dir"/*.patch; do
        [ -f "$f" ] || continue
        base=$(basename -- "$f")
        [ -f "$dst_dir/$base" ] || fail "$rel_target/$base is missing from the tree"
        cmp -s "$f" "$dst_dir/$base" || fail "$rel_target/$base does not equal $src_dir/$base"
        num=${base%%-*}
        for existing in "$dst_dir"/"$num"-*.patch; do
            [ -f "$existing" ] || continue
            ebase=$(basename -- "$existing")
            [ "$ebase" = "$base" ] && continue
            fail "patch prefix collision in $rel_target: $base vs $ebase"
        done
    done
}

apply_series() {
    local dest=$1
    install_patch_dir "$dest" "$MT6990_PATCHES" target/linux/mediatek/patches-6.18
    install_patch_dir "$dest" "$MT76_PATCHES" package/kernel/mt76/patches
}

verify_series() {
    local dest=$1
    verify_patch_dir "$dest" "$MT6990_PATCHES" target/linux/mediatek/patches-6.18
    verify_patch_dir "$dest" "$MT76_PATCHES" package/kernel/mt76/patches
}

write_feeds_conf() {
    local dest=$1 feed=$2
    {
        if [ -n "$feed" ]; then
            printf 'src-link lg6151m %s\n' "$feed"
        fi
        feed_rows | while IFS=$'\t' read -r name url commit; do
            printf 'src-git %s %s^%s\n' "$name" "$url" "$commit"
        done
    } > "$dest/feeds.conf"
}

install_feeds() {
    local dest=$1 feed=$2
    (
        cd "$dest"
        ./scripts/feeds update -a
        if [ -n "$feed" ]; then
            ./scripts/feeds install -f -p lg6151m -a
        fi
        ./scripts/feeds install -p luci -a
        ./scripts/feeds install -p packages htop cgi-io wget coreutils
    ) || fail "feeds update or install failed"
}

file_source() {
    case "$1" in
        file:*) printf '%s/%s' "$ROOT" "${1#file:}" ;;
        *) fail "a row needs a file: source here, got '$1'" ;;
    esac
}

kconfig_tool() {
    local tool="$ROOT/tools/build/v6_kernel_config.py"
    [ -f "$tool" ] || tool="$REPO_ROOT/tools/build/v6_kernel_config.py"
    [ -f "$tool" ] || fail "missing tools/build/v6_kernel_config.py"
    printf '%s' "$tool"
}

collect_kconfig_args() {
    local path kind source reason src
    KCFG_FRAGS=()
    while IFS=$'\t' read -r path kind source reason; do
        [ -n "$path" ] || continue
        [ "$kind" = "merge-config-fail-closed" ] || continue
        src=$(file_source "$source")
        [ -f "$src" ] || fail "kconfig fragment does not exist: $src"
        KCFG_FRAGS+=("$src")
    done < <(overlay_rows)
    [ "${#KCFG_FRAGS[@]}" -gt 0 ] || fail "overlay.tsv declares no merge-config-fail-closed fragment"
}

apply_kconfig() {
    local dest=$1 tool out args=() df
    tool=$(kconfig_tool)
    collect_kconfig_args
    out="$dest/target/linux/mediatek/mt6990/config-6.18"
    args=(synthesize --fragments "${KCFG_FRAGS[@]}" --out "$out")
    if [ "${#DIAG_FRAGMENTS[@]}" -gt 0 ]; then
        for df in "${DIAG_FRAGMENTS[@]}"; do
            args+=(--diag-fragment "$df")
        done
    fi
    python3 "$tool" "${args[@]}" || fail "fail-closed kconfig synthesis failed"
}

sync_kernel_config() {
    local dest=$1 tool args=() df
    [ -f "$dest/.config" ] || fail "missing $dest/.config for sync-kernel-config"
    tool=$(kconfig_tool)
    collect_kconfig_args
    args=(sync-openwrt --dest "$dest" --fragments "${KCFG_FRAGS[@]}")
    if [ "${#DIAG_FRAGMENTS[@]}" -gt 0 ]; then
        for df in "${DIAG_FRAGMENTS[@]}"; do
            args+=(--diag-fragment "$df")
        done
    fi
    [ "$NO_DEFCONFIG" = 1 ] && args+=(--no-defconfig)
    python3 "$tool" "${args[@]}" || fail "OpenWrt CONFIG_KERNEL_* synchronization failed"
}

verify_kconfig() {
    local dest=$1 tool args=() df
    tool=$(kconfig_tool)
    collect_kconfig_args
    args=(verify --dest "$dest" --fragments "${KCFG_FRAGS[@]}")
    if [ "${#DIAG_FRAGMENTS[@]}" -gt 0 ]; then
        for df in "${DIAG_FRAGMENTS[@]}"; do
            args+=(--diag-fragment "$df")
        done
    fi
    python3 "$tool" "${args[@]}" || fail "fail-closed kconfig verification failed"
}

check_pax() {
    local archive=$1
    if ! python3 - "$archive" "$BASE_REF" <<'PY'
import sys
import tarfile

path, want = sys.argv[1], sys.argv[2]
try:
    with tarfile.open(path, "r:gz") as tar:
        got = tar.pax_headers.get("comment", "")
except (OSError, tarfile.TarError) as exc:
    sys.stderr.write("cannot read %s: %s\n" % (path, exc))
    sys.exit(2)
if got != want:
    sys.stderr.write("pax comment is %r, the pin is %r\n" % (got, want))
    sys.exit(1)
PY
    then
        fail "the archive is not the pinned commit's pax archive"
    fi
}

check_tree() {
    local dir=$1 want=$2 got
    (
        cd "$dir"
        git init -q
        git -c core.autocrlf=false -c core.eol=lf -c core.safecrlf=false \
            -c core.attributesfile=/dev/null add -A -f >/dev/null
        git -c core.autocrlf=false write-tree > "$WORK/tree-id"
        rm -rf .git
    ) || fail "cannot compute the unpacked tree's git tree hash"
    got=$(cat "$WORK/tree-id")
    [ "$got" = "$want" ] || fail "unpacked tree hash $got does not match the pinned tree $want"
}

extract_archive() {
    local archive=$1 dest=$2 tops count
    tops=$(tar -tzf "$archive" | awk -F/ 'NF > 1 { print $1 }' | sort -u)
    count=$(printf '%s\n' "$tops" | sed '/^$/d' | wc -l)
    [ "$count" -eq 1 ] || fail "archive has $count top-level entries; expected one"
    tar -xzf "$archive" -C "$dest" --strip-components=1
}

remove_exclusions() {
    local dest=$1 removed=0 name dir
    if [ -e "$dest/lg6851f_sign_tool" ]; then
        rm -rf "$dest/lg6851f_sign_tool"
        removed=$((removed + 1))
    fi
    for name in private-key.pem public-key.pem; do
        if [ -e "$dest/$name" ]; then
            rm -f "$dest/$name"
            removed=$((removed + 1))
        fi
    done
    while IFS= read -r -d '' dir; do
        rm -rf "$dir"
        removed=$((removed + 1))
    done < <(find "$dest" -type d -name '*成功包*' -print0 2>/dev/null || true)
    say "removed $removed exclusion entries (sign tool, key material, success-package directories)"
}

apply_row() {
    local dest=$1 path=$2 kind=$3 source=$4 reason=$5
    local src target pattern name url sha row tmp
    [ -n "$path" ] && [ -n "$kind" ] && [ -n "$source" ] && [ -n "$reason" ] || fail "malformed overlay row: $path"
    case "$kind" in
        remove)
            pattern=${source#pattern:}
            [ -n "$pattern" ] || fail "remove row $path has no pattern: source"
            while IFS= read -r -d '' target; do
                rm -rf -- "$target"
            done < <(find "$dest" -path "$dest/$path" -print0)
            ;;
        prune-empty)
            [ -d "$dest/$path" ] || fail "prune-empty row $path names no directory"
            find "$dest/$path" -type d -empty -delete
            ;;
        replace|copy)
            src=$(file_source "$source")
            [ -f "$src" ] || fail "source does not exist: $src"
            mkdir -p "$(dirname -- "$dest/$path")"
            cp -p "$src" "$dest/$path"
            ;;
        copy-dir)
            case "$source" in
                dir:*) src="$ROOT/${source#dir:}" ;;
                *) fail "copy-dir row $path needs a dir: source, got '$source'" ;;
            esac
            [ -d "$src" ] || fail "source directory does not exist: $src"
            mkdir -p "$dest/$path"
            cp -a "$src/." "$dest/$path/"
            ;;
        apply-patch)
            src=$(file_source "$source")
            [ -f "$src" ] || fail "source patch does not exist: $src"
            patch -p1 -s -d "$dest" -i "$src" || fail "patch failed to apply: $source"
            ;;
        copy-strip-prefix)
            src=$(file_source "$source")
            [ -f "$src" ] || fail "source does not exist: $src"
            mkdir -p "$(dirname -- "$dest/$path")"
            sed 's#drivers/net/wireless/mediatek/mt76/##g' "$src" > "$dest/$path"
            ;;
        merge-config-fail-closed)
            if [ "$KCFG_APPLIED" = 0 ]; then
                apply_kconfig "$dest"
                KCFG_APPLIED=1
            fi
            ;;
        append-block-if-absent)
            src=$(file_source "$source")
            [ -f "$src" ] || fail "source does not exist: $src"
            target=$dest/$path
            [ -f "$target" ] || fail "append target does not exist: $target"
            if ! grep -q 'define Device/fiberhome_lg6151m' "$target"; then
                cat "$src" >> "$target"
            fi
            ;;
        fetch-unpack)
            name=${source#lock:}
            row=$(awk -F'\t' -v n="$name" '$1 == n { print; exit }' "$LOCK")
            [ -n "$row" ] || fail "sources.lock has no row $name"
            url=$(printf '%s\n' "$row" | cut -f2)
            sha=$(printf '%s\n' "$row" | cut -f4)
            [ -n "$url" ] && [ -n "$sha" ] || fail "sources.lock row $name has no url or sha256"
            tmp=$WORK/fetch-unpack
            mkdir -p "$tmp"
            curl -fsSL "$url" -o "$tmp/source.tar.gz"
            printf '%s  %s\n' "$sha" "$tmp/source.tar.gz" | sha256sum -c - >/dev/null
            rm -rf "$dest/$path"
            mkdir -p "$dest/$path"
            tar -xzf "$tmp/source.tar.gz" -C "$dest/$path" --strip-components=1
            ;;
        write)
            case "$source" in
                derived:version-from-pin)
                    printf 'r1-%s\n' "${BASE_REF:0:10}" > "$dest/$path"
                    ;;
                derived:feeds-conf)
                    write_feeds_conf "$dest" "$FEED"
                    ;;
                *)
                    fail "write row $path has no rule for $source"
                    ;;
            esac
            ;;
        seed)
            src=$(file_source "$source")
            [ -f "$src" ] || fail "source does not exist: $src"
            cp -p "$src" "$dest/$path"
            ;;
        feeds-install)
            install_feeds "$dest" "$FEED"
            ;;
        defconfig)
            ( cd "$dest" && make defconfig )
            ;;
        sync-kernel-config)
            [ "$source" = "derived:kernel-config-sync" ] || fail "sync-kernel-config row has unexpected source: $source"
            sync_kernel_config "$dest"
            ;;
        *)
            fail "unknown overlay kind: $kind"
            ;;
    esac
}

verify_row() {
    local dest=$1 path=$2 kind=$3 source=$4 reason=$5
    local src target line name row url sha got expected
    [ -n "$path" ] && [ -n "$kind" ] && [ -n "$source" ] && [ -n "$reason" ] || fail "malformed overlay row: $path"
    case "$kind" in
        remove)
            if find "$dest" -path "$dest/$path" -print -quit | grep -q .; then
                fail "remove row $path: a matching path is still present"
            fi
            ;;
        prune-empty)
            if find "$dest/$path" -type d -empty -print -quit 2>/dev/null | grep -q .; then
                fail "prune-empty row $path: an empty directory remains"
            fi
            ;;
        replace|copy)
            src=$(file_source "$source")
            cmp -s "$src" "$dest/$path" || fail "$path does not equal its source $source"
            ;;
        copy-dir)
            case "$source" in
                dir:*) src="$ROOT/${source#dir:}" ;;
                *) fail "copy-dir row $path needs a dir: source, got '$source'" ;;
            esac
            [ -d "$src" ] || fail "source directory does not exist: $src"
            while IFS= read -r -d '' f; do
                rel=${f#"$src/"}
                cmp -s "$f" "$dest/$path/$rel" || fail "$path/$rel does not equal $source/$rel"
            done < <(find "$src" -type f -print0)
            ;;
        apply-patch)
            src=$(file_source "$source")
            patch -p1 -s -R --dry-run -d "$dest" -i "$src" >/dev/null 2>&1 || fail "$path does not carry $source"
            ;;
        copy-strip-prefix)
            src=$(file_source "$source")
            expected=$WORK/expected
            sed 's#drivers/net/wireless/mediatek/mt76/##g' "$src" > "$expected"
            cmp -s "$expected" "$dest/$path" || fail "$path does not equal the rewritten $source"
            ;;
        merge-config-fail-closed)
            if [ "$KCFG_VERIFIED" = 0 ]; then
                verify_kconfig "$dest"
                KCFG_VERIFIED=1
            fi
            ;;
        append-block-if-absent)
            src=$(file_source "$source")
            target=$dest/$path
            grep -q 'define Device/fiberhome_lg6151m' "$target" || fail "$path has no fiberhome_lg6151m definition"
            while IFS= read -r line || [ -n "$line" ]; do
                case "$line" in ""|"define Device/fiberhome_lg6151m"|"endef"|"TARGET_DEVICES +="*) continue ;; esac
                grep -qxF -- "$line" "$target" || fail "$path is missing the line: $line"
            done < "$src"
            ;;
        fetch-unpack)
            name=${source#lock:}
            [ -f "$dest/$path/Makefile" ] || fail "$path is not an unpacked package"
            grep -qE 'LUCI_TITLE|PKG_NAME' "$dest/$path/Makefile" || fail "$path Makefile has no package identity"
            ;;
        write)
            case "$source" in
                derived:version-from-pin)
                    got=$(cat "$dest/$path")
                    [ "$got" = "r1-${BASE_REF:0:10}" ] || fail "$path is $got, expected r1-${BASE_REF:0:10}"
                    ;;
                derived:feeds-conf)
                    expected=$WORK/expected-feeds.conf
                    write_feeds_conf "$WORK" "$FEED"
                    mv "$WORK/feeds.conf" "$expected"
                    cmp -s "$expected" "$dest/$path" || fail "$path does not match openwrt/feeds.lock and the feed choice"
                    ;;
                *)
                    fail "write row $path has no verify rule for $source"
                    ;;
            esac
            ;;
        seed)
            src=$(file_source "$source")
            [ -f "$dest/$path" ] || fail "$path is missing"
            first=$(grep -m1 '^CONFIG_TARGET_' "$src" || true)
            [ -n "$first" ] || fail "the seed $source has no CONFIG_TARGET symbol"
            grep -qxF -- "$first" "$dest/$path" || fail "$path does not carry the seed's $first"
            ;;
        feeds-install)
            while IFS=$'\t' read -r name url sha; do
                got=$(git -C "$dest/feeds/$name" rev-parse HEAD 2>/dev/null || true)
                [ "$got" = "$sha" ] || fail "feed $name is at ${got:-nothing}, the pin is $sha"
            done < <(feed_rows)
            [ -d "$dest/package/feeds/luci" ] || fail "the luci feed was not installed"
            [ -d "$dest/package/feeds/packages/htop" ] || fail "htop was not installed from packages"
            if [ -n "$FEED" ]; then
                [ -d "$dest/package/feeds/lg6151m" ] || fail "the local feed was not installed"
            fi
            ;;
        defconfig)
            [ -f "$dest/$path" ] || fail "$path is missing"
            ;;
        sync-kernel-config)
            [ "$source" = "derived:kernel-config-sync" ] || fail "sync-kernel-config row has unexpected source: $source"
            verify_kconfig "$dest"
            ;;
        *)
            fail "unknown overlay kind: $kind"
            ;;
    esac
}

from_zero() {
    local archive digest check_used
    [ -n "$DEST" ] || fail "--from-zero needs --dest <dir> or OWRT_DIR"
    case "$DEST" in
        ""|"/"|".") fail "refusing a destination of '$DEST'" ;;
    esac
    DEST=$(realpath -m -- "$DEST")
    refuse_slow_fs "$DEST"
    [ -e "$DEST" ] && fail "destination already exists: $DEST (refusing to patch it)"

    WORK=$(mktemp -d)
    if [ -n "$ARCHIVE" ]; then
        [ -f "$ARCHIVE" ] || fail "archive does not exist: $ARCHIVE"
        archive=$(realpath -- "$ARCHIVE")
        digest=$(sha256sum "$archive" | awk '{ print $1 }')
        if [ "$digest" = "$BASE_SHA" ]; then
            check_used="custodied sha256"
        else
            check_used="commit identity"
        fi
    else
        archive=$WORK/base.tar.gz
        say "fetching $BASE_URL"
        curl -fsSL "$BASE_URL" -o "$archive" || fail "download failed"
        check_used="commit identity"
    fi

    check_pax "$archive"
    mkdir -p "$DEST"
    DEST_CREATED=1
    extract_archive "$archive" "$DEST"
    check_tree "$DEST" "$TREE_ID"
    remove_exclusions "$DEST"

    say "applying $REGISTRY"
    while IFS=$'\t' read -r path kind source reason; do
        [ -n "$path" ] || continue
        apply_row "$DEST" "$path" "$kind" "$source" "$reason"
    done < <(overlay_rows)

    apply_series "$DEST"
    apply_dts "$DEST"

    if [ -z "$FEED" ]; then
        say "the tree holds the base and the upstream feeds only; pass --feed <dir> to mount a local feed"
    fi
    OK=1
    say "prepared $DEST from $BASE_ROW $BASE_REF"
    say "base archive verified by $check_used, the pinned commit's pax comment and git tree $TREE_ID"
}

verify_tree() {
    local feed_case=base
    [ -n "$DEST" ] || fail "--verify needs --dest <dir> or OWRT_DIR"
    DEST=$(realpath -m -- "$DEST")
    refuse_slow_fs "$DEST"
    [ -d "$DEST" ] || fail "destination does not exist: $DEST"
    WORK=$(mktemp -d)

    if grep -q '^src-link lg6151m ' "$DEST/feeds.conf" 2>/dev/null; then
        feed_case=local
        FEED=$(awk '$1 == "src-link" && $2 == "lg6151m" { print $3 }' "$DEST/feeds.conf")
    fi

    while IFS=$'\t' read -r path kind source reason; do
        [ -n "$path" ] || continue
        verify_row "$DEST" "$path" "$kind" "$source" "$reason"
    done < <(overlay_rows)

    verify_series "$DEST"
    verify_dts "$DEST"

    for name in lg6851f_sign_tool private-key.pem public-key.pem; do
        [ -e "$DEST/$name" ] && fail "the exclusion $name is present"
    done
    while IFS= read -r -d '' line; do
        fail "an excluded success-package directory is present: $line"
    done < <(find "$DEST" -type d -name '*成功包*' -print0 2>/dev/null || true)

    OK=1
    if [ "$feed_case" = local ]; then
        say "verify: OK; the tree carries the base, the upstream feeds and the local feed at $FEED"
    else
        say "verify: OK; the tree carries the base and the upstream feeds only (no local feed)"
    fi
}

dts_only() {
    [ -n "$DEST" ] || fail "--dts-only needs --dest <dir>"
    DEST=$(realpath -m -- "$DEST")
    refuse_slow_fs "$DEST"
    [ -d "$DEST" ] || fail "destination does not exist: $DEST"
    WORK=$(mktemp -d)
    apply_dts "$DEST"
    OK=1
    say "the board DT is composed in $DEST; nothing else was touched"
}

series_only() {
    [ -n "$DEST" ] || fail "--series-only needs --dest <dir>"
    DEST=$(realpath -m -- "$DEST")
    refuse_slow_fs "$DEST"
    [ -d "$DEST" ] || fail "destination does not exist: $DEST"
    WORK=$(mktemp -d)
    apply_series "$DEST"
    OK=1
    say "the kernel series is installed in $DEST; nothing else was touched"
}

kconfig_only() {
    [ -n "$DEST" ] || fail "--kconfig-only needs --dest <dir>"
    DEST=$(realpath -m -- "$DEST")
    refuse_slow_fs "$DEST"
    [ -d "$DEST" ] || fail "destination does not exist: $DEST"
    WORK=$(mktemp -d)
    apply_kconfig "$DEST"
    if [ -f "$DEST/.config" ]; then
        sync_kernel_config "$DEST"
    fi
    OK=1
    say "the kernel config and CONFIG_KERNEL_* bridge are synthesized in $DEST"
}

plan() {
    local path kind source reason name url commit
    say "plan: base tree $BASE_ROW $BASE_REF -> $DEST"
    say "plan: verify the archive by the custodied sha256 when its digest matches $BASE_SHA, otherwise by the pax comment and git tree $TREE_ID"
    say "plan: unpack one top-level directory with --strip-components=1"
    say "plan: remove: lg6851f_sign_tool/, private-key.pem, public-key.pem, directories named *成功包*"
    say "plan: apply $REGISTRY"
    while IFS=$'\t' read -r path kind source reason; do
        [ -n "$path" ] || continue
        say "  row: $path ($kind) <- $source"
    done < <(overlay_rows)
    say "plan: compose $DTS_IN_TREE from $DTS_SRC and $DTS_OVERLAY"
    say "plan: install the kernel patches from $MT6990_PATCHES and $MT76_PATCHES"
    local p
    for p in "$MT6990_PATCHES"/*.patch; do
        [ -f "$p" ] || continue
        say "  patch: $(basename -- "$p") -> target/linux/mediatek/patches-6.18/$(basename -- "$p")"
    done
    for p in "$MT76_PATCHES"/*.patch; do
        [ -f "$p" ] || continue
        say "  patch: $(basename -- "$p") -> package/kernel/mt76/patches/$(basename -- "$p")"
    done
    say "plan: feeds.conf from $FEEDS"
    feed_rows | while IFS=$'\t' read -r name url commit; do
        say "  src-git $name $url^$commit"
    done
    if [ -n "$FEED" ]; then
        say "  src-link lg6151m $FEED"
    else
        say "  no local feed: the tree holds the base and the upstream feeds only"
    fi
    say "plan: make defconfig"
    say "plan: nothing was written"
}

case "$MODE" in
    from-zero) from_zero ;;
    verify) verify_tree ;;
    plan) plan ;;
    series) series_only ;;
    dts) dts_only ;;
    kconfig) kconfig_only ;;
    *) fail "unknown mode: $MODE" ;;
esac
