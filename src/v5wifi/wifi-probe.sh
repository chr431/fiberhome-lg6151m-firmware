#!/bin/sh
# V5 WiFi - load the mt76/mt7996e stack and dump probe evidence.
#
# Device-side helper. Only ever invoked through the night broker
# (_local/tools/devctl.py); it writes nothing outside /data/v5 and never touches
# a partition, bootctrl or the read-only rootfs.
#
# usage: wifi-probe.sh [--no-load]
# env:   V5_WIFI_ROOT             data root (default /data/v5)
#        V5_WIFI_FIRMWARE_ROOT    firmware root (default $V5_WIFI_ROOT/firmware)
#        V5_WIFI_MOD_ROOT         module root (default /lib/modules/$(uname -r));
#                                 set to /data/v5/modules for the patched module
#        V5_WIFI_SYSTEM_MOD_ROOT  fallback for dependency modules only
# The V5_WIFI_SYS_DIR / V5_WIFI_PROC_MODULES / V5_WIFI_DMESG_FILE /
# V5_WIFI_INSMOD_CMD variables make fail-closed gates host-testable. On the
# device they keep their kernel defaults.
set -eu

root=${V5_WIFI_ROOT:-/data/v5}
fw_dir=${V5_WIFI_FIRMWARE_ROOT:-$root/firmware}
run_dir=${V5_WIFI_RUN_DIR:-$root/run}
log_file=${V5_WIFI_LOG:-$run_dir/wifi-probe.log}
krel=${V5_WIFI_KREL:-$(uname -r)}
mod_root=${V5_WIFI_MOD_ROOT:-/lib/modules/$krel}
system_mod_root=${V5_WIFI_SYSTEM_MOD_ROOT:-/lib/modules/$krel}
sys_dir=${V5_WIFI_SYS_DIR:-/sys}
proc_modules=${V5_WIFI_PROC_MODULES:-/proc/modules}
dmesg_cmd=${V5_WIFI_DMESG_CMD:-dmesg}
dmesg_file=${V5_WIFI_DMESG_FILE:-}
insmod_cmd=${V5_WIFI_INSMOD_CMD:-insmod}

mkdir -p "$run_dir"
: > "$log_file"

# Baseline the kernel ring buffer. Verdicts must only look at lines this run
# produces: a boot-time failure (for example the regulatory.db miss that happens
# before /data/v5 is populated) would otherwise be misreported as a current one.
dmesg_output() {
    if [ -n "$dmesg_file" ]; then
        cat "$dmesg_file"
    else
        $dmesg_cmd
    fi
}
# In V5_WIFI_DMESG_FILE host-test mode the file is a delta capture, so every
# line is new. On the device the ring buffer is baselined as before.
if [ -n "$dmesg_file" ]; then
    dmesg_lines_before=0
else
    dmesg_lines_before=$(dmesg_output | wc -l)
fi

# Builtins only: the device BusyBox has tee, but a POSIX-only host without
# coreutils must still be able to run this probe under test.
log() {
    printf '%s\n' "$*" >>"$log_file"
    printf '%s\n' "$*"
}

if [ ! -d "$fw_dir/mediatek/mt7996" ]; then
    log "wifi: FAIL firmware dir $fw_dir/mediatek/mt7996 is missing"
    exit 1
fi

# cfg80211 needs the signed pair during module init; a missing file would leave
# 5 GHz NO_IR and make the probe meaningless. Fail before any module is loaded.
for regdb_file in regulatory.db regulatory.db.p7s; do
    if [ ! -s "$fw_dir/$regdb_file" ]; then
        log "wifi: FAIL signed regulatory database missing: $fw_dir/$regdb_file"
        exit 1
    fi
    log "wifi: regdb file $regdb_file present"
done
log "wifi: firmware root=$fw_dir"
log "wifi: module root=$mod_root"
log "wifi: regdb checked: ok"

# request_firmware must resolve the mt7992_* blobs and the signed regulatory
# database from /data/v5, not from the read-only rootfs. cfg80211 reads
# regulatory.db during its own module init, so this MUST happen before the first
# insmod of the stack.
fw_path=$sys_dir/module/firmware_class/parameters/path
if [ -e "$fw_path" ] && [ -w "$fw_path" ]; then
    printf '%s' "$fw_dir" > "$fw_path"
    log "wifi: firmware_class.path=$(cat "$fw_path") via $fw_path"
else
    log "wifi: FAIL $fw_path missing or not writable; refusing to load cfg80211"
    exit 1
fi
log "wifi: regdb files staged: $(ls "$fw_dir" 2>/dev/null | grep -c '^regulatory\.db')"

# Preflight the names mt7996e can ask for. A missing name does not fail fast:
# request_firmware then waits out its userspace-helper timeout (60 s) and the
# probe dies with -110, so list what is actually there.
for want in mt7992_rom_patch_23.bin mt7992_wm_23.bin mt7992_wa_23.bin \
            mt7992_dsp_23.bin mt7992_eeprom_23.bin mt7992_eeprom_23_2i5i.bin \
            mt7992_rom_patch.bin mt7992_wm.bin mt7992_wa.bin mt7992_dsp.bin; do
    if [ -f "$fw_dir/mediatek/mt7996/$want" ]; then
        log "wifi: have $want"
    else
        log "wifi: MISSING $want"
    fi
done

loaded() { grep -q "^$1 " "$proc_modules" 2>/dev/null; }

# V5_WIFI_MOD_ROOT can hold only the patched mt7996e.ko. Dependencies stay on
# the rootfs unless they are also present under the override root; never fall
# back for mt7996e itself, so a missing patched module cannot silently load the
# stock one.
load() {
    rel=$1
    name=$(basename "$rel" .ko)
    # /proc/modules reports the module name, where the kernel replaces '-' with
    # '_' (mt76-connac-lib.ko loads as mt76_connac_lib). Compare on that form or
    # an already-loaded dependency is insmodded again and fails with EEXIST.
    modname=$(printf '%s' "$name" | tr - _)
    patched=kernel/drivers/net/wireless/mediatek/mt76/mt7996/mt7996e
    if loaded "$modname"; then
        log "wifi: $name already loaded"
        return 0
    fi
    module_path=
    if [ -f "$mod_root/$rel" ]; then
        module_path=$mod_root/$rel
    elif [ "$rel" != "$patched.ko" ] && [ -f "$system_mod_root/$rel" ]; then
        module_path=$system_mod_root/$rel
        log "wifi: dependency $name from $system_mod_root"
    fi
    if [ -z "$module_path" ]; then
        log "wifi: FAIL $rel not found in $mod_root (system fallback unavailable for $name)"
        return 1
    fi
    if $insmod_cmd "$module_path" >>"$log_file" 2>&1; then
        log "wifi: loaded $name from $module_path"
        return 0
    fi
    log "wifi: FAIL insmod $name"
    dmesg_output | tail -n 40 >> "$log_file"
    return 1
}

if [ "${1:-}" != "--no-load" ]; then
    # Dependency order from modules.dep: cfg80211 -> mac80211 -> mt76
    # -> mt76-connac-lib -> mt7996e. Stop at the first failure so the dmesg
    # evidence points at the first missing piece, not at a cascade.
    load kernel/net/wireless/cfg80211.ko || exit 1
    load kernel/net/mac80211/mac80211.ko || exit 1
    load kernel/drivers/net/wireless/mediatek/mt76/mt76.ko || exit 1
    load kernel/drivers/net/wireless/mediatek/mt76/mt76-connac-lib.ko || exit 1
    load kernel/drivers/net/wireless/mediatek/mt76/mt7996/mt7996e.ko || exit 1
fi

# Regulatory: ask for a country for the record. Whether the kernel accepts it
# depends on the signed database having loaded at cfg80211 init.
IW=
if [ -x "$root/stage/bin/iw" ]; then
    IW=$root/stage/bin/iw
    LD_LIBRARY_PATH=$root/stage/lib "$IW" reg set CN >>"$log_file" 2>&1 \
        || log "wifi: note: iw reg set CN was refused"
else
    log "wifi: note: iw not staged, regulatory dump limited to dmesg"
fi

log "wifi: --- PCI device list (14c3 = MediaTek) ---"
for d in "$sys_dir"/bus/pci/devices/*; do
    [ -e "$d/vendor" ] || continue
    v=$(cat "$d/vendor" 2>/dev/null || echo '?')
    p=$(cat "$d/device" 2>/dev/null || echo '?')
    log "wifi: pci $v:$p $(basename "$d")"
done

log "wifi: --- /sys/class/ieee80211 ---"
ls -l "$sys_dir"/class/ieee80211/ >>"$log_file" 2>&1 || log "wifi: no /sys/class/ieee80211 entry"

log "wifi: --- /sys/class/net ---"
ls "$sys_dir"/class/net >>"$log_file" 2>&1 || true

if [ -n "$IW" ]; then
    LD_LIBRARY_PATH=$root/stage/lib "$IW" dev >>"$log_file" 2>&1 || true
    LD_LIBRARY_PATH=$root/stage/lib "$IW" reg get >>"$log_file" 2>&1 || true
fi

log "wifi: --- dmesg (probe) ---"
dmesg_output | grep -iE 'mt7996|mt76|cfg80211|ieee80211|firmware|eeprom|efuse|regulatory' \
    | tail -n 150 >>"$log_file" 2>&1 || true

# --- verdicts, so the log answers the three questions at a glance -------------
phy=$(ls -d "$sys_dir"/class/ieee80211/* 2>/dev/null | wc -l)
dmesg_new=$(dmesg_output | tail -n +$((dmesg_lines_before + 1)) 2>/dev/null || $dmesg_cmd)
eeprom_override=no
if printf '%s\n' "$dmesg_new" | grep -qi 'eeprom load fail, use default bin'; then
    eeprom_override=yes
fi
regdb=unknown
if printf '%s\n' "$dmesg_new" | grep -qi 'loaded regulatory.db'; then
    regdb=loaded
elif printf '%s\n' "$dmesg_new" | grep -qiE 'regulatory\.db.*(failed|error|malformed)'; then
    regdb=rejected
fi
log "wifi: VERDICT phy_count=$phy"
log "wifi: VERDICT eeprom_override=$eeprom_override (yes means the driver replaced efuse calibration: STOP)"
log "wifi: VERDICT regdb=$regdb"
log "wifi: probe log written to $log_file"

if [ "$eeprom_override" = yes ]; then
    exit 3
fi
exit 0
