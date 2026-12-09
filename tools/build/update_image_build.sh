#!/bin/bash
set -eu
# Build the update kernel's boot image - phase 2 of the update chain
# (ADR-0025): the same pinned kernel that runs slot A, rebuilt with a small
# built-in initramfs whose /init (configs/update/update-init.sh) applies or
# restores a p25+p26 pair with nothing mounted. The initramfs carries its
# own busybox (the image's static one), its own usign, its own hasher and its
# own copy of the public key, so phase 2 never depends on anything it is about
# to overwrite.
#
#   OUT/boot-update-unsigned.img   packed (bootimg.py); the MTK signature is
#                                  applied afterwards exactly like every p25
#                                  image - docs/reference/boot-image-signing.md
#                                  owns that recipe and its keys
#   OUT/initramfs.cpio.gz          what was linked into the kernel
#   OUT/update-image.json          the identity: generation, recipe, kernel
#                                  release, config/DTB/Image hashes, the clock
#   OUT/SHA256SUMS                 inputs and outputs, by hash
#
# Kernel build: a generation tree (tools/build/kernel_generation.py, ADR-0046)
# proven here before anything is made - and the record of the kernel stage
# beside it (KERNEL_BUILD_JSON): the update kernel is the p25 kernel plus an
# initramfs, built from the same tree at the same clock, or it is refused.
# The config is the kernel stage's config plus CONFIG_INITRAMFS_SOURCE
# pointing at the cpio; nothing else changes. The build directory is empty,
# or stamped for this tree; FRESH=1 replaces a stamped one.
#
# Runs inside WSL/Linux; host-side contract: tests/unit/test_update_image_build.py.
REPO=${V5_REPO:-$(cd "$(dirname "$0")/../.." && pwd)}
OUT=${OUT:?set OUT (e.g. _local/build/update-image)}
KERNEL_SRC=${KERNEL_SRC:?set KERNEL_SRC to a generation tree}
BASE_CONFIG=${BASE_CONFIG:?set BASE_CONFIG: the config the kernel stage merged (out/release/kernel-field.config)}
BUSYBOX=${BUSYBOX:-$REPO/_local/build/busybox-p1}
USIGN=${USIGN:?set USIGN to the cross-built static usign (usign_build.sh OUT/usr/bin/usign)}
PUBKEY=${PUBKEY:-$REPO/rootfs/etc/v5/keys/update.pub}
V5SHA=${V5SHA:-$REPO/_local/build/p1/bin/v5sha256}
DTB=${DTB:?set DTB: the DTB the kernel stage built (out/release/kernel/mt6990-fiberhome-lg6151m.dtb)}
BOOT_CONFIG=${BOOT_CONFIG:-$REPO/configs/boot/lg6151m-boot-v2.json}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
BUILD=${BUILD:-/root/v5-kbuild-update}
FRESH=${FRESH:-0}
# The generation this kernel belongs to (g19, g20...): required, because
# the tree is verified against it and so is the kernel stage's record. Until
# ADR-0046 it was derived from the DTB's own name or written "unknown", and
# a bundle could not say which generation its phase 2 really was.
GEN=${GEN:?set GEN to the generation of KERNEL_SRC (g19, g20...)}
# tools/build/kernel_build.sh's record of the kernel stage: gen, recipe, clock,
# commit time, the hashes of what it built
KERNEL_BUILD_JSON=${KERNEL_BUILD_JSON:?set KERNEL_BUILD_JSON to the kernel stage record, kernel-build.json}
# The profile config merged into BASE_CONFIG. Optional; when named, the same
# resolved-config gate the slot A kernel passes runs here too.
PROFILE=${PROFILE:-}

for f in "$BASE_CONFIG" "$BUSYBOX" "$USIGN" "$V5SHA" "$PUBKEY" "$DTB" "$BOOT_CONFIG" \
    "$KERNEL_SRC/Makefile" "$KERNEL_BUILD_JSON" "$REPO/configs/update/update-init.sh"; do
    [ -f "$f" ] || { echo "update_image_build: missing input $f" >&2; exit 2; }
done
[ -z "$PROFILE" ] || [ -f "$PROFILE" ] \
    || { echo "update_image_build: missing profile config $PROFILE" >&2; exit 2; }
grep -q '^CONFIG_INITRAMFS_SOURCE=""$' "$BASE_CONFIG" 2>/dev/null \
    || grep -q '^CONFIG_INITRAMFS_SOURCE' "$BASE_CONFIG" \
    || { echo "update_image_build: BASE_CONFIG carries no INITRAMFS_SOURCE line" >&2; exit 2; }
KERNEL_SRC=$(CDPATH= cd -- "$KERNEL_SRC" && pwd -P)
BUILD=$(readlink -f -m -- "$BUILD")
STAMP=$BUILD/.v5-kbuild.json
KG=$REPO/tools/build/kernel_generation.py

# ---- the tree, the label and the record: proved before anything is built ----
IDENT=$(python3 "$KG" --repo "$REPO" verify --dir "$KERNEL_SRC" --gen "$GEN") \
    || { echo "update_image_build: $KERNEL_SRC is refused as the tree of $GEN" >&2; exit 3; }
TREE_RECIPE=$(printf '%s\n' "$IDENT" | python3 -c 'import json, sys; print(json.load(sys.stdin)["recipe"])')
python3 - "$KERNEL_BUILD_JSON" "$GEN" "$TREE_RECIPE" "$DTB" "$BASE_CONFIG" <<'PY'
import hashlib, json, sys

record_path, gen, recipe, dtb, base_config = sys.argv[1:6]
record = json.load(open(record_path, encoding="utf-8"))

def sha(path):
    with open(path, "rb") as fh:
        return hashlib.file_digest(fh, "sha256").hexdigest()

problems = []
if record.get("schema") != "v5.kernel-build.v1" or record.get("gen") != gen:
    problems.append(f"{record_path} is not the kernel stage's record for {gen}")
else:
    if record.get("recipe") != recipe:
        problems.append("the kernel stage built another recipe than this tree")
    if record.get("clock") != "commit":
        problems.append(f"{gen} is a legacy-clock row: its update kernel is the one already"
                        " signed, and the managed path builds commit-clock generations only")
    if record["dtb"]["sha256"] != sha(dtb):
        problems.append("DTB is not the one the kernel stage built")
    if record["config_files"]["requested"] != sha(base_config):
        problems.append("BASE_CONFIG is not the config the kernel stage built")
if problems:
    print("update_image_build: " + "; ".join(problems), file=sys.stderr)
    sys.exit(3)
PY
BUILD_TIMESTAMP=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["build_timestamp"])' "$KERNEL_BUILD_JSON")
RECIPE=$TREE_RECIPE
TREE_COMMIT=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["tree_commit"])' "$KERNEL_BUILD_JSON")
export RECIPE TREE_COMMIT BUILD_TIMESTAMP

mkdir -p "$OUT"

# ---- initramfs tree -> deterministic cpio.gz ----
# Fixed mtimes/owner/mode and sorted names: the cpio is linked into the
# kernel, so its bytes decide the Image hash and two builds of the same
# inputs must agree (the same discipline the release image learned the hard
# way, 2026-11-19).
IR=$OUT/initramfs
rm -rf "$IR"
mkdir -p "$IR/bin" "$IR/usr/bin" "$IR/etc/keys" "$IR/proc" "$IR/sys" "$IR/run" "$IR/data" "$IR/dev"
install -m 0755 "$BUSYBOX" "$IR/bin/busybox"
ln -sf busybox "$IR/bin/sh"
install -m 0755 "$USIGN" "$IR/usr/bin/usign"
# Phase 2 hashes ~100 MB (the staged pair, then both partitions). The
# image's hasher asks the kernel's crypto API and is staged here so phase 2
# never depends on the rootfs it is about to overwrite - and never falls
# back to busybox's 2.0 MB/s path (measured 2026-11-20).
install -m 0755 "$V5SHA" "$IR/usr/bin/v5sha256"
install -m 0644 "$PUBKEY" "$IR/etc/keys/update.pub"
install -m 0755 "$REPO/configs/update/update-init.sh" "$IR/init"
# /init must be a regular executable file at the archive root; the kernel's
# initramfs unpacker runs it with no path tricks.
( cd "$IR" && find . -print0 | LC_ALL=C sort -z \
    | cpio --null -o --format=newc --owner=0:0 --reproducible 2>/dev/null \
    | gzip -9n > "$OUT/initramfs.cpio.gz" )

# ---- kernel: the kernel stage's config + INITRAMFS_SOURCE, in a stamped O= ----
# The build directory rule of kernel_build.sh: empty, or stamped with this
# generation, this recipe and this tree. Anything else is refused with what
# it is; FRESH=1 replaces a stamped directory only.
if [ -e "$STAMP" ]; then
    if [ "$FRESH" = 1 ]; then
        rm -rf "$BUILD"
    else
        python3 "$KG" --repo "$REPO" stamp --kbuild "$BUILD" --tree "$KERNEL_SRC" > /dev/null || exit 3
    fi
elif [ -e "$BUILD" ] && [ -n "$(ls -A "$BUILD" 2>/dev/null)" ]; then
    echo "update_image_build: $BUILD is not empty and carries no .v5-kbuild.json:" \
         "made by hand or by an older tool. FRESH=1 replaces a stamped directory only;" \
         " remove this one by hand once you know what is in it" >&2
    exit 3
fi
mkdir -p "$BUILD"
[ -e "$STAMP" ] || python3 "$KG" --repo "$REPO" stamp --kbuild "$BUILD" --tree "$KERNEL_SRC" > /dev/null || exit 3
# The clock is the kernel stage's (its tree's commit time), not the caller's.
for name in KBUILD_BUILD_TIMESTAMP KBUILD_BUILD_USER KBUILD_BUILD_HOST KBUILD_BUILD_VERSION; do
    eval "value=\${$name:-}"
    [ -z "$value" ] || { echo "update_image_build: $name is set in the environment: the clock is the kernel stage's" >&2; exit 3; }
done
KBUILD_BUILD_TIMESTAMP=$BUILD_TIMESTAMP
export KBUILD_BUILD_TIMESTAMP
# The config is written every run, never "if missing": a reused BUILD
# directory kept the previous generation's .config, so a rebuild after a
# profile or fragment change silently produced the old kernel (the 2026-11-20
# directory outlived the g17 -> g18 profile change and every bundle through
# alpha.38.dev.5 still carried it).
sed -e "s|^CONFIG_INITRAMFS_SOURCE=.*|CONFIG_INITRAMFS_SOURCE=\"$OUT/initramfs.cpio.gz\"|" \
    "$BASE_CONFIG" > "$BUILD/.config"
grep -q "^CONFIG_INITRAMFS_SOURCE=\"$OUT/initramfs.cpio.gz\"$" "$BUILD/.config" \
    || echo "CONFIG_INITRAMFS_SOURCE=\"$OUT/initramfs.cpio.gz\"" >> "$BUILD/.config"
make -C "$KERNEL_SRC" O="$BUILD" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" olddefconfig
grep -q "^CONFIG_INITRAMFS_SOURCE=" "$BUILD/.config" \
    || { echo "update_image_build: INITRAMFS_SOURCE did not survive olddefconfig" >&2; exit 3; }
make -C "$KERNEL_SRC" O="$BUILD" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS" Image

# The profile asked for, the config the kernel got: the same gate the slot A
# build runs (kernel_build.sh). A symbol the profile names and olddefconfig
# drops is a failure here, not a surprise at boot.
if [ -n "$PROFILE" ]; then
    # The one intended delta is the initramfs, and it is declared rather than
    # excused: the profile asks for CONFIG_INITRAMFS_SOURCE="" and this build
    # sets it to the cpio. Every other requested symbol is still judged.
    INITRAMFS_LINE=$(grep -m1 '^CONFIG_INITRAMFS_SOURCE=' "$BUILD/.config")
    python3 "$REPO/tools/build/config_resolved.py" --requested "$PROFILE" \
        --resolved "$BUILD/.config" --expect "$INITRAMFS_LINE"
fi
RELEASE=$(make -s -C "$KERNEL_SRC" O="$BUILD" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" kernelrelease)

# ---- pack ----
python3 "$REPO/tools/build/bootimg.py" \
    --config "$BOOT_CONFIG" \
    --kernel "$BUILD/arch/arm64/boot/Image" \
    --dtb "$DTB" \
    --out "$OUT/boot-update-unsigned.img" \
    --report "$OUT/boot-update-unsigned.json" | tail -2

sha256sum "$OUT/boot-update-unsigned.img" "$OUT/initramfs.cpio.gz" \
    "$BUSYBOX" "$USIGN" "$PUBKEY" "$REPO/configs/update/update-init.sh" \
    "$BUILD/arch/arm64/boot/Image" | tee "$OUT/SHA256SUMS"

# ---- identity: what this kernel is, written next to it ----
# The bootimg report names only kernel/DTB/image paths. It cannot say which
# config produced the Image or which generation the DTB belongs to, which is
# how a 2026-11-20 build stayed in every bundle through alpha.38.dev.5 while
# slot A ran a different kernel. This record is the answer to "which kernel is
# phase 2 actually running", and update_bundle.py refuses a phase-1/phase-2
# pair whose DTBs disagree. Since ADR-0046 `source` says which generation,
# which recipe and which commit - not a path and "unknown".
python3 - "$OUT" "$GEN" "$BASE_CONFIG" "$BUILD/.config" "$PROFILE" "$DTB" \
    "$BUILD/arch/arm64/boot/Image" "$OUT/initramfs.cpio.gz" "$OUT/boot-update-unsigned.img" \
    "$RELEASE" "$KERNEL_SRC" <<'PY'
import hashlib, json, os, re, sys
from pathlib import Path

(out, gen, base_config, resolved, profile, dtb, image, initramfs, packed,
 release, src) = sys.argv[1:12]

def entry(path):
    p = Path(path)
    h = hashlib.sha256()
    with p.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return {"path": path, "bytes": p.stat().st_size, "sha256": h.hexdigest()}

if not gen:
    m = re.search(r"boot-(g\d+)", Path(dtb).name)
    gen = m.group(1) if m else "unknown"

image_e, dtb_e = entry(image), entry(dtb)
init_e, packed_e = entry(initramfs), entry(packed)
limit = int(32 * 1024 * 1024 * 0.9)          # p25 is 32 MiB; keep 10% margin
# CONFIG_INITRAMFS_SOURCE links the cpio *into* the Image, so the Image is the
# uncompressed footprint and the initramfs must not be added to it again.
footprint = image_e["bytes"]
record = {
    "schema": "v5.update-image.v1",
    "gen": gen,
    "kernel_release": release.strip(),
    "kernel": image_e,
    "dtb": dtb_e,
    "initramfs": init_e,
    "packed_image": packed_e,
    "config": {
        "requested": profile or None,
        "base": entry(base_config),
        "resolved": entry(resolved),
    },
    # ADR-0046: which generation, which recipe, which commit, at which clock
    "source": {"gen": gen, "recipe": os.environ["RECIPE"],
               "tree_commit": os.environ["TREE_COMMIT"],
               "build_timestamp": os.environ["BUILD_TIMESTAMP"], "path": src},
    "budget": {
        "footprint": footprint,
        "initramfs_embedded": True,
        "limit": limit,
        "fits": footprint <= limit,
        "packed_image": packed_e["bytes"],
    },
}
Path(out, "update-image.json").write_text(
    json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8")
print("update-image: gen %s, kernel %s (%d B), initramfs %d B, packed %d B"
      % (gen, release.strip(), image_e["bytes"], init_e["bytes"], packed_e["bytes"]))
print("update-image: footprint %d B of %d B budget (%s; the %d B initramfs is"
      " linked into the Image, not added to it)"
      % (footprint, limit, "ok" if footprint <= limit else "OVER", init_e["bytes"]))
if footprint > limit:
    sys.exit(3)
PY

du -sh "$OUT/boot-update-unsigned.img" "$OUT/initramfs.cpio.gz"
printf 'UPDATE_IMAGE_BUILD_OK out=%s gen=%s\n' "$OUT" "$GEN"
