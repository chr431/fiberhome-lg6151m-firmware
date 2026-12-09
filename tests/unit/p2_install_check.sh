#!/bin/sh
# Verify the service plane's single-start contract:
#   A) --inittab   -> inittab respawns v5super, no rc.d S05/S06
#   B) the tree    -> v5super respawn line present, S06v5super absent
#   C) no flag on a P1 inittab (direct v5logd/v5state respawns) -> fail closed
#
# install.sh lives in the untracked work directory, so a clean checkout skips.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
INSTALL="$ROOT/_local/work/p2-core/install.sh"

if [ ! -f "$INSTALL" ]; then
    echo "SKIP install.sh absent (work artifact)"
    exit 77
fi

TMP=$(mktemp -d "${TMPDIR:-/tmp}/v5-p2-install.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

BIN="$TMP/bin"
mkdir -p "$BIN"
for bin in v5state v5logd v5super v5health v5cfg v5ctl; do
    printf 'stub %s\n' "$bin" > "$BIN/$bin"
    chmod 0755 "$BIN/$bin"
done

make_tree() {
    mkdir -p "$1"
    cp -a "$ROOT/rootfs/." "$1/"
}

# --- A: inittab mode -------------------------------------------------------
A="$TMP/a"
make_tree "$A"
sh "$INSTALL" "$A" --bin "$BIN" --inittab > "$TMP/a.log"
grep -qx '::respawn:/usr/sbin/v5super' "$A/etc/inittab"
if grep -Eq '^::respawn:/usr/sbin/(v5logd|v5state)[[:space:]]*$' "$A/etc/inittab"; then
    echo "FAIL: inittab mode kept direct daemon respawns" >&2
    exit 1
fi
if [ -e "$A/etc/rc.d/S05v5logd" ] || [ -e "$A/etc/rc.d/S06v5super" ]; then
    echo "FAIL: inittab mode installed rc.d S05/S06" >&2
    exit 1
fi
echo "MODE-INITTAB ok"

# --- B: the tracked tree ships exactly one start point ---------------------
# Since 2026-11-13 the rc.d dual-start mode is retired: install.sh's rc.d
# staging is gone with S06v5super, and the tree itself must carry the
# v5super respawn line and no S06.
B="$TMP/b"
make_tree "$B"
grep -qx '::respawn:/usr/sbin/v5super' "$B/etc/inittab" || {
    echo "FAIL: tracked inittab lost the v5super respawn line" >&2
    exit 1
}
if [ -e "$B/etc/rc.d/S06v5super" ]; then
    echo "FAIL: tracked tree still carries S06v5super" >&2
    exit 1
fi
echo "MODE-RCD ok"

# --- C: rc.d mode must refuse a P1 inittab ---------------------------------
C="$TMP/c"
make_tree "$C"
cat > "$C/etc/inittab" <<'EOF'
::sysinit:/etc/init.d/rcS
::respawn:/usr/sbin/v5logd
::respawn:/usr/sbin/v5state
ttyS0::askfirst:/bin/sh
::ctrlaltdel:/sbin/reboot
::shutdown:/bin/umount -a -r
EOF
if sh "$INSTALL" "$C" --bin "$BIN" > "$TMP/c.log" 2>&1; then
    echo "FAIL: rc.d mode accepted an inittab with direct daemon respawns" >&2
    exit 1
fi
grep -q 'refusing rc.d start mode' "$TMP/c.log"
if grep -q 'v5super' "$C/etc/inittab"; then
    echo "FAIL: refused install still modified the inittab" >&2
    exit 1
fi
echo "MODE-FAILCLOSED ok"

# --- idempotency in inittab mode ------------------------------------------
sh "$INSTALL" "$A" --bin "$BIN" --inittab > "$TMP/a2.log"
grep -qx '::respawn:/usr/sbin/v5super' "$A/etc/inittab"
[ ! -e "$A/etc/rc.d/S05v5logd" ] && [ ! -e "$A/etc/rc.d/S06v5super" ]
echo "MODE-IDEMPOTENT ok"

echo "install mode checks: OK"
