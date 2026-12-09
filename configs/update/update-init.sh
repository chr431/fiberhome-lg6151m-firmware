#!/bin/sh
# /init of the update kernel - phase 2 of the update chain (ADR-0025).
#
# This runs from the kernel's built-in initramfs with nothing mounted: the
# only moment both p26 (the root) and p25 (this kernel's own partition) are
# quiet. It re-verifies the staged pair against the pending job phase 1
# wrote, writes p26 FIRST (an interrupted p26 write reboots straight back
# here and simply redoes the work; only an interrupted p25 write can end in
# LK's vendor-slot fallback), verifies both by hash, clears LK's TRY_A the
# same ten-byte way S98v5boot does, marks the job done and reboots.
#
# Idempotent by construction: every step is a full rewrite from /data, so
# retrying is always safe. Failure handling is one rule - if the targets
# cannot be written and verified, put a known-good pair back (the backup
# when applying, nothing when already restoring) and let the boot counter
# decide. Staged into the initramfs by tools/build/update_image_build.sh;
# tested host-side by tests/unit/test_update_init_script.py (the V5_* env
# overrides below are that venue's - the device defaults are the real paths).
PATH=${V5_PATH:-/bin}
export PATH
BUSYBOX=/bin/busybox
if [ -x "$BUSYBOX" ]; then $BUSYBOX --install -s /bin; fi

DATA=${V5_DATA:-/data}
UPD=$DATA/v5/update
RB=$DATA/v5/rollback
P1=${V5_P1:-/dev/mmcblk0p1}
P25=${V5_P25:-/dev/mmcblk0p25}
P26=${V5_P26:-/dev/mmcblk0p26}
P46=${V5_P46:-/dev/mmcblk0p46}
P25_SIZE=33554432
CLEAR=0f000100000e00010000
USIGN=${V5_USIGN:-/usr/bin/usign}
PUBKEY=${V5_PUBKEY:-/etc/keys/update.pub}
LOG=$UPD/init.log

# The hasher (see hash_extent), staged into this initramfs by
# tools/build/update_image_build.sh. V5_SHA256 is the host venue's: it has
# no initramfs, only a PATH full of stubs.
SHA256=${V5_SHA256:-}
if [ -z "$SHA256" ]; then
    for c in /usr/bin/v5sha256 /usr/sbin/v5sha256; do
        if [ -x "$c" ]; then SHA256=$c; break; fi
    done
fi

# /init's stdio is the console (the kernel connects it), so stdout is the
# serial log; the /data copy starts once /data is mounted and both tell the
# same story. No hard /dev/console redirect: it breaks every non-console
# venue, and there is nothing to say here that needs one.
log() {
    printf '[update-init] %s\n' "$*"
    [ -d "$UPD" ] && printf '%s %s\n' "$(cut -d. -f1 /proc/uptime 2>/dev/null || echo -)" "$*" >> "$LOG" 2>/dev/null || true
    return 0
}

die_reboot() {
    log "FATAL: $* - clearing TRY_A and rebooting (LK falls back after its retries)"
    clear_try_a
    reboot -f
    exit 0
}

clear_try_a() {
    # -e, not -b: the host test venue backs the node with a regular file
    # (tests/unit/test_update_init_script.py); on the device this path can
    # only be the devtmpfs node.
    [ -e "$P1" ] || { log "no $P1"; return 1; }
    local run=${V5_RUN:-/run} rb
    printf '\017\000\001\000\000\016\000\001\000\000' > "$run/bootctrl.bin" 2>/dev/null || return 1
    dd if="$run/bootctrl.bin" of="$P1" bs=1 seek=2060 conv=notrunc 2>/dev/null || return 1
    sync
    local rb
    rb=$(dd if="$P1" bs=1 skip=2060 count=10 2>/dev/null | od -An -tx1 -v | tr -d ' \n')
    [ "$rb" = "$CLEAR" ] || { log "TRY_A readback mismatch: $rb"; return 1; }
    log "TRY_A cleared, slot A"
}

get() { # file key
    awk -F= -v k="$2" '$1 == k { print substr($0, length($1) + 2); found = 1 }
        END { exit found ? 0 : 1 }' "$1"
}

# sha256 over exactly $2 bytes of $1, through v5sha256 when the initramfs
# carries it (AF_ALG, CONFIG_CRYPTO_USER_API_HASH) and busybox's sha256sum
# when it does not. Phase 2 hashes ~100 MB - the staged pair before the
# first write and both partitions after it - which at the measured 2.0 MB/s
# (2026-11-20) was 50 s of the 95 s this phase took.
hash_extent() { # path size
    local got
    if [ -n "$SHA256" ]; then
        got=$("$SHA256" "$1" "$2" 2>/dev/null) || got=""
        if [ ${#got} -eq 64 ]; then
            printf '%s\n' "$got"
            return 0
        fi
    fi
    head -c "$2" "$1" 2>/dev/null | sha256sum | awk '{print $1}'
}

write_verify() { # src dst size sha256 name
    local src=$1 dst=$2 size=$3 want=$4 name=$5 got
    # A replay after a power loss re-runs this phase; a target that already
    # holds the bytes must not be rewritten (the header's "the replay's
    # writes are no-ops" is now true of the bytes, not just of the digest).
    # The decision is the hash of the partition, so a skipped write is
    # proved, and with v5sha256 the check costs a fraction of the write.
    if [ "$(hash_extent "$dst" "$size")" = "$want" ]; then
        log "$name already on $dst ($size B) - skipping the write"
        return 0
    fi
    log "writing $name: $src -> $dst ($size B)"
    dd if="$src" of="$dst" bs=4M 2>/dev/null || { log "$name dd failed"; return 1; }
    sync
    got=$(hash_extent "$dst" "$size")
    if [ "$got" != "$want" ]; then
        log "$name read-back $got != $want"
        return 1
    fi
    log "$name verified"
}

restore_backup_pair() { # the pre-update pair this box saved (pending old_*)
    local oldb oldr rsize
    [ -f $RB/p25.bin ] && [ -f $RB/p26.bin ] || return 1
    oldb=$(get "$PENDING" old_boot_sha256)
    oldr=$(get "$PENDING" old_rootfs_sha256)
    rsize=$(get "$PENDING" old_rootfs_size)
    [ "$(hash_extent $RB/p25.bin "$P25_SIZE")" = "$oldb" ] || { log "backup p25 does not match the pending record"; return 1; }
    [ "$(hash_extent $RB/p26.bin "$rsize")" = "$oldr" ] || { log "backup p26 does not match the pending record"; return 1; }
    write_verify $RB/p26.bin "$P26" "$rsize" "$oldr" "backup rootfs" || return 1
    write_verify $RB/p25.bin "$P25" "$P25_SIZE" "$oldb" "backup boot" || return 1
    log "backup pair restored"
}

# /proc /sys /run /dev /data exist because the initramfs cpio carries them
# (update_image_build.sh stages the tree); here we only mount what matters.
mount -t devtmpfs devtmpfs /dev 2>/dev/null || log "devtmpfs already up"
mount -t proc proc /proc 2>/dev/null || true
mount -t sysfs sysfs /sys 2>/dev/null || true

log "update kernel /init started (phase 2)"

# /init runs as soon as the initramfs is unpacked - the mmc devices may
# still be probing (the slot-A cmdline carries rootwait for exactly this
# board). Wait for p46 before touching /data; the loop is bounded and its
# exhaustion is the same "no verifiable targets" path as any other failure.
i=0
while [ ! -e "$P46" ] && [ "$i" -lt 30 ]; do
    sleep 1
    i=$((i + 1))
done
mkdir -p "$DATA"
if ! mount -t ext4 "$P46" "$DATA" 2>/dev/null; then
    log "/data will not mount; trying fsck -y once"
    fsck -y "$P46" >/dev/console 2>&1 || true
    mount -t ext4 "$P46" "$DATA" 2>/dev/null || die_reboot "/data unmountable"
fi
mkdir -p "$UPD" 2>/dev/null || true

PENDING=$UPD/pending
if [ ! -f "$PENDING" ]; then
    # No job. Someone may have written this kernel to p25 by hand: if a
    # verified bundle sits staged, put its boot.img back so the box returns
    # to a normal slot-A boot; otherwise reboot and let LK's counter fall
    # back to the vendor slot, which is the documented recovery entry.
    log "no pending job"
    if [ -f "$UPD/bundle/manifest" ] && [ -f "$UPD/bundle/manifest.sig" ] \
        && "$USIGN" -V -q -p "$PUBKEY" \
            -m "$UPD/bundle/manifest" -x "$UPD/bundle/manifest.sig" 2>/dev/null; then
        bimg=$(get "$UPD/bundle/manifest" boot_img)
        bsize=$(get "$UPD/bundle/manifest" boot_size)
        bsha=$(get "$UPD/bundle/manifest" boot_sha256)
        if [ -n "$bimg" ] && [ "$(hash_extent "$UPD/bundle/$bimg" "$bsize")" = "$bsha" ]; then
            log "restoring p25 from the staged bundle ($bimg)"
            write_verify "$UPD/bundle/$bimg" "$P25" "$bsize" "$bsha" "boot" || true
        fi
    fi
    die_reboot "nothing to apply"
fi

# This kernel has no RTC and no network: without this, everything phase 2
# writes is dated 1970 and loses every mtime-ordered eviction contest at
# the next boot (v5disk deleted pending and init.log first, measured
# 2026-11-19). Phase 1 staged the job with a live, synced clock - use it.
mode=$(get "$PENDING" mode)
staged=$(get "$PENDING" staged_utc)
case "$staged" in
    [0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T[0-9][0-9]:[0-9][0-9]:[0-9][0-9]Z)
        # busybox date -s wants "YYYY-MM-DD HH:MM:SS", not ISO's 'T'/'Z'
        staged_fmt=$(printf '%s' "$staged" | sed 's/T/ /; s/Z$//')
        if date -u -s "$staged_fmt" >/dev/null 2>&1; then
            log "clock set from the job's staged_utc ($staged)"
        else
            log "clock set from $staged failed; writes carry the boot clock"
        fi
        ;;
    *) log "no usable staged_utc in the job ($staged); writes carry the boot clock" ;;
esac
nbsize=$(get "$PENDING" new_boot_size)
nbsha=$(get "$PENDING" new_boot_sha256)
nrsize=$(get "$PENDING" new_rootfs_size)
nrsha=$(get "$PENDING" new_rootfs_sha256)
log "pending job: mode=$mode boot=$nbsize B rootfs=$nrsize B"

targets_ok=1
if [ "$mode" = "apply" ]; then
    m=$UPD/bundle/manifest
    bimg=$UPD/bundle/$(get "$m" boot_img)
    rimg=$UPD/bundle/$(get "$m" rootfs_img)
    # bimg/rimg are absolute by now (bundle files or the backup pair)
    [ -n "$bimg" ] && [ -n "$rimg" ] || targets_ok=0
    [ "$(hash_extent "$rimg" "$nrsize")" = "$nrsha" ] || { log "staged rootfs fails its hash"; targets_ok=0; }
    [ "$(hash_extent "$bimg" "$nbsize")" = "$nbsha" ] || { log "staged boot fails its hash"; targets_ok=0; }
else
    # rollback: targets are the backup pair, already recorded in new_*
    bimg=$RB/p25.bin; rimg=$RB/p26.bin
    [ -f "$bimg" ] && [ -f "$rimg" ] || targets_ok=0
    [ "$(hash_extent "$bimg" "$nbsize")" = "$nbsha" ] || { log "backup p25 fails its hash"; targets_ok=0; }
    [ "$(hash_extent "$rimg" "$nrsize")" = "$nrsha" ] || { log "backup p26 fails its hash"; targets_ok=0; }
fi

if [ "$targets_ok" != 1 ]; then
    log "targets did not verify; putting a known-good pair back"
    if [ "$mode" = "apply" ]; then
        restore_backup_pair || log "backup restore failed too"
    fi
    die_reboot "no verifiable targets"
fi

# p26 first, p25 last: the commit point is the p25 write (ADR-0025). bimg and
# rimg are absolute paths already - bundle files when applying, the backup
# pair when restoring.
write_verify "$rimg" "$P26" "$nrsize" "$nrsha" "rootfs" \
    || { restore_backup_pair || true; die_reboot "rootfs write failed"; }
write_verify "$bimg" "$P25" "$nbsize" "$nbsha" "boot" \
    || { restore_backup_pair || true; die_reboot "boot write failed"; }

# Mark done before clearing TRY_A: a crash between the two merely replays a
# finished job, and the replay's writes are no-ops that verify again.
printf '%s\n' "$(grep -v '^phase=' "$PENDING")" > $UPD/pending.new
printf 'phase=done\n' >> $UPD/pending.new
sync
mv $UPD/pending.new "$PENDING"
sync

clear_try_a || log "TRY_A clear failed; S98v5boot clears it on a good boot anyway"
log "phase 2 complete; rebooting into the new pair"
sync
reboot -f
exit 0
