#!/bin/sh
# v5wifi-eeprom.sh - stage this board's factory WiFi calibration from fh_data.
#
# Reads /fhdata/wlan/e2p from the read-only fh_data partition (never mounted
# writable, unmounted immediately after copy), validates size (7680 B),
# MT7992 chip_id (0x7992) and ext-FEM flags (0x196/0x197 & 3 == 3), then
# stages it under firmware_class.path so mt7996e loads per-board calibration
# before falling back to /lib/firmware/mediatek/mt7996/mt7992_eeprom_23.bin.
# Never prints or logs the MAC bytes at offset 0x04..0x09.
set -eu

FW_STAGE=${V5_WIFI_FW_STAGE:-/run/v5/firmware}
FW_PARAM=${V5_WIFI_FW_PARAM:-/sys/module/firmware_class/parameters/path}
FW_REL=mediatek/mt7996/mt7992_eeprom_23.bin
SYS_ROOT=${V5_SYS:-/sys}
EEPROM_SRC=${V5_WIFI_EEPROM_SRC:-}

MNT=

cleanup() {
    if [ -n "$MNT" ]; then
        umount "$MNT" 2>/dev/null || true
        rmdir "$MNT" 2>/dev/null || true
        MNT=
    fi
}
trap cleanup EXIT INT TERM

log() {
    printf 'v5wifi-eeprom: %s\n' "$*"
}

fail_fallback() {
    rm -f "$FW_STAGE/$FW_REL" "$FW_STAGE/$FW_REL.tmp" 2>/dev/null || true
    log "$*; falling back to built-in default EEPROM"
    cleanup
    exit 1
}

find_fhdata_dev() {
    for _ue in "$SYS_ROOT"/block/mmcblk0/mmcblk0p*/uevent; do
        [ -r "$_ue" ] || continue
        if grep -q '^PARTNAME=fh_data$' "$_ue" 2>/dev/null; then
            _dev=${_ue%/uevent}
            printf '/dev/%s\n' "${_dev##*/}"
            return 0
        fi
    done
    if [ -b /dev/mmcblk0p44 ]; then
        printf '/dev/mmcblk0p44\n'
        return 0
    fi
    return 1
}

src_label=
if [ -n "$EEPROM_SRC" ]; then
    src=$EEPROM_SRC
    src_label=$EEPROM_SRC
else
    dev=$(find_fhdata_dev) || fail_fallback "fh_data partition not found"
    MNT=$(mktemp -d /tmp/v5-fhdata.XXXXXX) || fail_fallback "mktemp failed"
    mount -t ext4 -o ro,noload "$dev" "$MNT" 2>/dev/null || fail_fallback "mount $dev failed"
    src="$MNT/wlan/e2p"
    src_label="$dev:/wlan/e2p"
fi

[ -r "$src" ] || fail_fallback "missing $src_label"

size=$(wc -c < "$src" | tr -d '[:space:]')
[ "$size" = 7680 ] || fail_fallback "unexpected size ${size:-?} on $src_label (want 7680)"

chip_hex=$(dd if="$src" bs=1 count=2 2>/dev/null | od -An -tx1 | tr -d '[:space:]')
[ "$chip_hex" = 9279 ] || fail_fallback "unexpected chip_id '${chip_hex:-?}' on $src_label (want 9279)"

fem_hex=$(dd if="$src" bs=1 skip=406 count=2 2>/dev/null | od -An -tx1 | tr -d '[:space:]')
case "$fem_hex" in
    [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F])
        b196=${fem_hex%??}
        b197=${fem_hex#??}
        if [ $(( 0x${b196} & 3 )) -ne 3 ] || [ $(( 0x${b197} & 3 )) -ne 3 ]; then
            fail_fallback "unexpected fem flags '${fem_hex}' at 0x196..0x197 on $src_label"
        fi
        ;;
    *)
        fail_fallback "unreadable fem flags at 0x196..0x197 on $src_label"
        ;;
esac

[ -w "$FW_PARAM" ] || fail_fallback "$FW_PARAM not writable"

dst="$FW_STAGE/$FW_REL"
mkdir -p "${dst%/*}"
cp "$src" "$dst.tmp"
chmod 0644 "$dst.tmp"
mv -f "$dst.tmp" "$dst"
printf '%s' "$FW_STAGE" > "$FW_PARAM"

sha=$(sha256sum "$dst" 2>/dev/null | awk '{print $1}')
cleanup
log "staged $src_label -> $dst (sha256=${sha:-?}, chip=0x7992, fem=${b196}:${b197})"
exit 0
