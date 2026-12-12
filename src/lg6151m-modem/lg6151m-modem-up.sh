#!/bin/sh
# lg6151m-modem-up.sh - bring the 5G data path up without any vendor userspace.
#
# The dial is V5's own: /usr/sbin/lg6151m-modemd speaks MIPC 0x0203 (deactivate),
# 0x0305/0x0301 (register) and 0x0201 (activate), decodes the 0x0202 answer
# and prints one dial.* plan per field. Nothing here runs mipc_wan_cli or
# mounts the vendor rootfs for its own sake; the fields and message ids were
# measured against the vendor client on 2026-11-11/12
# (docs/investigations/mipc-wan-cli-behavior.md). The one read of p39 is the
# operator data the modem asks for by name (section 1, ADR-0049).
#
# The CCCI services the modem needs are V5's own as of 2026-11-13: lg6151m-mdboot
# (bootstrap, replaced ccci_mdinit), lg6151m-rpcd (RPC responder, replaces
# ccci_rpcd_com) and lg6151m-mdfs (file service, replaces ccci_fsd). The vendor
# binaries under /data/v5/modem stay on disk as the comparison and the
# fallback; /data/v5/etc/modem.env can select them with LG_DAEMONS=vendor.
#
# Exit codes: 0 up, 1 no APN acquired (the auto dial refused and nothing named
# one), 2 modem never reached md1:4, 3 dial failed, 4 the modem answered
# without an interface.
set -u

# The directory the image installs its own daemons in, fixed HERE - before
# modem.env is sourced - because the cell guard's second rule is "is this role
# running the binary the image ships" (see the guard below). A file under /data
# that could move that answer would let a device decide its own judgment, and
# the only reader that may move it is a host test, which passes it in the
# environment (tests/unit/test_modem_up.py). Nothing else here treats an image
# path as a knob.
IMAGE_BIN=${LG_IMAGE_BIN:-/usr/sbin}

# modem.env is sourced BEFORE any V5_* knob is consumed: the overrides in
# /data/v5/etc/modem.env (LG_DAEMONS, LG_RPCD_ARGS, LG_NVRAM_SHIM, ...) must
# be able to redirect every default below. Sourcing it late made LG_NVRAM_SHIM
# dead on 2026-11-13 - the marker-withhold boot never withheld.
# Fallback safe-mode (ADR-0050 P1): when this slot booted via Preloader
# fallback (peer TRY >= 4 or /run/v5/slot.fallback != none), skip sourcing
# /data/v5/etc/modem.env so an experimental override in shared /data cannot
# break the healthy fallback slot.
_v5_in_fallback=0
if [ -f /run/v5/slot.fallback ]; then
    _fb=$(cat /run/v5/slot.fallback 2>/dev/null | head -1)
    [ -n "$_fb" ] && [ "$_fb" != "none" ] && _v5_in_fallback=1
elif [ -b /dev/mmcblk0p1 ] && [ -r /proc/cmdline ]; then
    _poff=""
    case " $(cat /proc/cmdline 2>/dev/null) " in
        *" bootslot=a "*) _poff=2066 ;;
        *" bootslot=b "*) _poff=2061 ;;
    esac
    if [ -n "$_poff" ]; then
        _ptry=$(dd if=/dev/mmcblk0p1 bs=1 skip="$_poff" count=1 2>/dev/null | hexdump -v -e '1/1 "%02x"')
        _pdec=$(printf '%d' "0x${_ptry:-00}" 2>/dev/null || echo 0)
        [ "${_pdec:-0}" -ge 4 ] && _v5_in_fallback=1
    fi
fi
if [ "$_v5_in_fallback" = "0" ] && [ -f /data/v5/etc/modem.env ]; then
    . /data/v5/etc/modem.env
fi

M=${LG_MODEM_DIR:-/data/v5/modem}
LOG=${LG_MODEM_LOG:-/data/v5/logs/modem-up.log}
CONF=${LG_MODEM_CONF:-/data/v5/etc/modem.conf}
MODEMD=${LG_MODEMD:-/usr/sbin/lg6151m-modemd}
[ -x "$MODEMD" ] || MODEMD=/data/v5/bin/lg6151m-modemd
NVRAM=${LG_NVRAM_SHIM:-/usr/sbin/lg6151m-modem-nvram}
[ -x "$NVRAM" ] || NVRAM=/data/v5/bin/lg6151m-modem-nvram
mkdir -p "${LOG%/*}" 2>/dev/null

say() { printf '%s %s\n' "$(date -u +%H:%M:%S 2>/dev/null || echo -)" "$*" | tee -a "$LOG"; }
md1() { awk -F: '{print $2}' /sys/kernel/ccci/boot 2>/dev/null | awk '{print $1}' | head -1; }
at() { "$MODEMD" --port wwan --query at --at-cmd "$1" 2>&1 | sed -n 's/^at\.rsp=//p'; }

# The keep producer (lg6151m-modemd --keep, supervised) stands down while this
# script owns the MIPC channel: the marker is removed for the whole bring-up
# and written back once the route is in, so the dial and the AT oneshots
# above never contend with a second channel holder (ADR-0018 rule 4).
# The keep loop notices a vanished marker within 200 ms and closes its port;
# one second of settle makes that certain before the first port open here.
# The EXIT trap writes the marker even when the dial fails, so a boot that
# never got a bearer still leaves the keep producer able to watch for the
# card coming back - its supervised redial is what recovers that box.
KEEP_MARKER=/run/v5/modem.keep
rm -f "$KEEP_MARKER" 2>/dev/null || true
trap 'touch "${KEEP_MARKER:-/run/v5/modem.keep}" 2>/dev/null || true' EXIT
sleep 1

say "== start, md1=$(md1)"

# --- 0. the log budget ----------------------------------------------------
# lg6151m-mdfs writes one line per request while the modem runs its NVRAM pass, and
# a boot's share was 18 MB in six minutes (measured 2026-11-16). /data has
# about 150 MB of headroom and an unbounded log already filled it once, which
# breaks devput, the health loop and every service that writes a lease. Each
# daemon log is therefore truncated in place once it passes LOG_MAX, keeping
# the last LOG_KEEP bytes as <log>.1. The daemon holds its descriptor with
# O_APPEND, so truncation keeps it appending at the new end - no restart, no
# reopened file, nothing to get out of step.
LOG_MAX=${LG_LOG_MAX:-8388608}
LOG_KEEP=${LG_LOG_KEEP:-1048576}
LOG_EVERY=${LG_LOG_EVERY:-30}
trim_log() {
    f=$1
    [ -f "$f" ] || return 0
    sz=$(wc -c < "$f" 2>/dev/null || echo 0)
    [ "${sz:-0}" -gt "$LOG_MAX" ] 2>/dev/null || return 0
    tail -c "$LOG_KEEP" "$f" > "$f.1" 2>/dev/null
    : > "$f" 2>/dev/null
    say "log $f passed $LOG_MAX B at $sz: kept the tail as $f.1"
}
log_guard() {
    while :; do
        sleep "$LOG_EVERY"
        trim_log /data/v5/logs/lg6151m-mdfs.log
        trim_log /data/v5/logs/lg6151m-rpcd.log
        trim_log /data/v5/logs/lg6151m-mdboot.log
    done
}
trim_log /data/v5/logs/lg6151m-mdfs.log
trim_log /data/v5/logs/lg6151m-rpcd.log
trim_log /data/v5/logs/lg6151m-mdboot.log
if [ "${LG_LOG_GUARD:-1}" != "0" ]; then
    guard_pid=$(cat /run/v5/modem.logguard.pid 2>/dev/null || echo)
    if [ -n "$guard_pid" ] && kill -0 "$guard_pid" 2>/dev/null; then
        say "log guard already up pid $guard_pid"
    else
        log_guard >/dev/null 2>&1 &
        echo $! > /run/v5/modem.logguard.pid
        say "log guard up: cap $LOG_MAX B, check every ${LOG_EVERY}s"
    fi
fi

# --- 1. the views the vendor daemons expect -------------------------------
# They read the modem NVRAM through these mounts; without them the MD asserts
# in dev_fs.c. p39 is mounted read-only for one bind - the modem's operator
# data, below - and released at once; nothing else under it is read.
# /mnt lives on the read-only rootfs, so it needs a tmpfs before any mount
# point can exist (missing this cost one boot on 2026-11-12: every mount
# failed, the daemons started blind and the modem parked at md1:5).
mountpoint -q /mnt || mount -t tmpfs tmpfs /mnt 2>/dev/null
mkdir -p /dev/block /mnt/vendor/nvcfg /mnt/vendor/nvdata /mnt/vendor/protect_f /mnt/vendor/protect_s 2>/dev/null
# qraw is not a filesystem: the kernel's DRDI answer opens /dev/block/qraw by
# name (port_rpc.c, lg6851f_qraw_get_drdi_setidx) and returns 0 silently when
# the open fails, so a missing link hands the modem RF set index 0 instead of
# the 12 the partition carries. Measured 2026-11-12: the bytes at 0xc9 of p42
# are correct ("QLDRDISETIDX" + 0x0c) while the kernel logged
# "qraw return value=0x0" and the node did not exist.
# Active slot from LK's cmdline token (ADR-0050): defaults to "a" when absent
# (host test venues without bootslot=). Both slots carry their own B0 modem
# partitions (a: p15/p16/p7/p8; b: p28/p29/p9/p10).
SLOT=a
case " $(cat "${LG_CMDLINE:-/proc/cmdline}" 2>/dev/null) " in
    *" bootslot=b "*) SLOT=b ;;
    *" bootslot=a "*) SLOT=a ;;
esac
if [ "$SLOT" = b ]; then
    SLOT_PAIRS="28:md1img_b 29:md1dsp_b 9:mcf1_b 10:mcf2_b"
else
    SLOT_PAIRS="15:md1img_a 16:md1dsp_a 7:mcf1_a 8:mcf2_a"
fi
for pair in "3:nvcfg" "4:nvdata" "5:protect1" "6:protect2" "13:nvram" $SLOT_PAIRS "12:para" "1:proinfo" "42:qraw"; do
    n=${pair%%:*}; name=${pair##*:}
    [ -e "/dev/block/$name" ] || ln -sfn "/dev/mmcblk0p$n" "/dev/block/$name" 2>/dev/null
done
ln -sfn "/dev/block/md1img_$SLOT" /dev/block/md1img 2>/dev/null
ln -sfn "/dev/block/md1dsp_$SLOT" /dev/block/md1dsp 2>/dev/null
for pair in "nvcfg:nvcfg" "nvdata:nvdata" "protect1:protect_f" "protect2:protect_s"; do
    dev=${pair%%:*}; mnt=${pair##*:}
    mountpoint -q "/mnt/vendor/$mnt" || mount -n -t ext4 -o rw "/dev/block/$dev" "/mnt/vendor/$mnt" 2>/dev/null
done
# The modem's configuration databases are two partitions of their own, where
# the vendor fstab puts them: mcf1 -> mdota, mcf2 -> mdota2. At every modem
# start MD1 asks the file service for mdota2/mtk_default|custom/MTK_OPOTA_
# SBPID_388.mcfopota, MTK_NWOTA_SBPID_388.mcfnwota and mdota2/misc_data
# (IMS certificates, PLMN tables). Until 2026-11-29 none was mounted: every
# one of those opens answered -9 and the modem ran on its built-in defaults,
# with no operator customisation, and its IMS stack never registered. Both
# are read-only and mounted noload: nothing in V5 writes them, and a
# read-only mount must not replay a journal the vendor left behind.
for pair in "mcf1_$SLOT:mdota" "mcf2_$SLOT:mdota2"; do
    dev=${pair%%:*}; mnt=${pair##*:}
    mkdir -p "/mnt/vendor/$mnt" 2>/dev/null
    mountpoint -q "/mnt/vendor/$mnt" || mount -n -t ext4 -o ro,noload "/dev/block/$dev" "/mnt/vendor/$mnt" 2>/dev/null
done
mcf=$(grep -c "/mnt/vendor/mdota" /proc/mounts 2>/dev/null)
views=$(grep -c /mnt/vendor /proc/mounts 2>/dev/null)
say "views=${views:-0} mcf=${mcf:-0} slot=$SLOT"
# The modem's operator data, the file service's R: drive: vendor/etc/md
# (768 files, 132 KB) - the per-PLMN APN table, PLMN names and CA stores MD1
# reads at SIM ready (ADR-0049, amended by ADR-0050). Prefer the decoupled
# read-only squashfs archive on /data so slot B (p39) can carry V5; fall back
# to mounting p39 read-only only when the archive is absent. Not a boot gate.
MD_SQ=${LG_MD_SQ:-/data/v5/firmware/vendor-md.sq}
MD_OVERRIDE=${LG_MD_OVERRIDE:-/data/v5/etc/md}
P39=${LG_P39_DEV:-/dev/mmcblk0p39}
P39MNT=${LG_P39_MNT:-/mnt/p39}
MD_DIR=${LG_MD_DIR:-/vendor/etc/md}
opdata=absent
mkdir -p "$MD_DIR" 2>/dev/null
mount_md_sq() {
    local sq=$1 dir=$2 dev
    # BusyBox losetup -f looks for devfs /dev/loop/0 while devtmpfs creates
    # /dev/loop0..7; attach explicitly when /dev/loop0 exists, else fall back
    # to mount -o ro,loop (host tests and standard util-linux).
    if [ -b /dev/loop0 ] && which losetup >/dev/null 2>&1; then
        for dev in /dev/loop0 /dev/loop1 /dev/loop2 /dev/loop3 /dev/loop4 /dev/loop5 /dev/loop6 /dev/loop7; do
            [ -b "$dev" ] || continue
            if losetup -r "$dev" "$sq" 2>/dev/null; then
                if mount -n -t squashfs -o ro "$dev" "$dir" 2>/dev/null; then
                    return 0
                fi
                losetup -d "$dev" 2>/dev/null || true
            fi
        done
    fi
    mount -n -t squashfs -o ro,loop "$sq" "$dir" 2>/dev/null
}
if [ -d "$MD_DIR" ]; then
    if mountpoint -q "$MD_DIR" 2>/dev/null; then
        opdata=served
    elif [ -d "$MD_OVERRIDE/apncfg" ] && mount -n -o bind "$MD_OVERRIDE" "$MD_DIR" 2>/dev/null; then
        opdata=served
    elif [ -d "$MD_DIR/apncfg" ]; then
        opdata=served
    elif [ -f "$MD_SQ" ] && mount_md_sq "$MD_SQ" "$MD_DIR"; then
        opdata=served
    else
        mkdir -p "$P39MNT" 2>/dev/null
        if mount -n -t squashfs -o ro "$P39" "$P39MNT" 2>/dev/null; then
            if [ -d "$P39MNT/vendor/etc/md" ] && mount -n -o bind "$P39MNT/vendor/etc/md" "$MD_DIR" 2>/dev/null; then
                opdata=served
            fi
            umount "$P39MNT" 2>/dev/null
        fi
    fi
fi
say "operator data (R:) $opdata"
if [ "${views:-0}" -lt 4 ]; then
    say "FAIL vendor NVRAM views not mounted; the modem would assert blind"
    exit 2
fi
if [ "${mcf:-0}" -lt 2 ]; then
    # Not a boot-killer: the modem boots without its databases, as every V5
    # image before this one did. Said, because it is why IMS would be missing.
    say "WARN modem configuration databases (mcf1, mcf2) not mounted; the modem runs unconfigured"
fi

# --- 2. the CCCI bootstrap chain ------------------------------------------
# Bench override, never required (sourced at the top): one KEY=value per
# line. It may select the vendor daemons (LG_DAEMONS=vendor) or pass extra
# arguments to V5's ones (LG_RPCD_ARGS, LG_MDFS_ARGS) without rebuilding
# the image.
# A role's default is its own, because the substitution protocol proves one
# component at a time (docs/archive/reference/substitution-protocol.md section 5). Both
# roles are proved now: the RPC responder since round forty-seven, and the file
# service since round sixty, whose third part - an in-situ boot that holds - is
# one cold boot to md1:4, 2,602 requests with none failed, a modem trace
# identical to a vendor boot's for 15,322 lines, a bearer and eighteen samples
# eleven minutes apart (docs/investigations/ccci-rpcd-fsd.md). LG_DAEMONS still
# overrides both roles at once and LG_RPCD_IMPL / LG_MDFS_IMPL one each.
DAEMONS=${LG_DAEMONS:-}
# The pair this image ships, named once: the two defaults, the guard's test for
# "is this a cell" and the guard's revert all read these, so the proved pair has
# one owner. "vendor vendor" is a selection too - the fallback - and the guard
# must not arm on it.
SHIPPED_RPCD=v5
SHIPPED_MDFS=v5
RPCD_DEFAULT=${DAEMONS:-$SHIPPED_RPCD}
MDFS_DEFAULT=${DAEMONS:-$SHIPPED_MDFS}

start_one() {
    name=$1; shift
    if [ -n "$(pidof "$name" 2>/dev/null)" ]; then
        say "$name already running"
        return
    fi
    [ -x "$M/$name" ] || { say "FAIL $name missing"; return; }
    LD_LIBRARY_PATH="$M/lib:$M" "$M/$name" "$@" >> "/data/v5/logs/$name.log" 2>&1 &
    say "started $name $*"
}
start_v5() {
    name=$1; shift
    if [ -n "$(pidof "$name" 2>/dev/null)" ]; then
        say "$name already running"
        return
    fi
    "$@" >> "/data/v5/logs/$name.log" 2>&1 &
    say "started $name $*"
}

# The RPC client is load-bearing by presence: closing /dev/ccci_rpc stops the
# modem (measured 2026-11-12), and the file service is what the modem waits for
# while it boots. Both are therefore started before the modem and held for the
# life of the boot.
# The image's own copy of each daemon, under the IMAGE_BIN fixed at the top of
# this file: the defaults below and the guard's "is this binary the image's"
# test both read it, so a role cannot be judged by a path this file disagrees
# with.
RPCD=${LG_RPCD:-$IMAGE_BIN/lg6151m-rpcd}
[ -x "$RPCD" ] || RPCD=/data/v5/bin/lg6151m-rpcd
MDFS=${LG_MDFS:-$IMAGE_BIN/lg6151m-mdfs}
[ -x "$MDFS" ] || MDFS=/data/v5/bin/lg6151m-mdfs
# The substitution protocol tests one component at a time, so each of the two
# daemons can be chosen on its own: LG_RPCD_IMPL / LG_MDFS_IMPL override
# LG_DAEMONS for that one role. Anything that is not exactly "v5" means vendor -
# a typo must fall back to the measured pair, never to an untested binary.
RPCD_IMPL=${LG_RPCD_IMPL:-$RPCD_DEFAULT}
MDFS_IMPL=${LG_MDFS_IMPL:-$MDFS_DEFAULT}
[ "$RPCD_IMPL" = v5 ] || RPCD_IMPL=vendor
[ "$MDFS_IMPL" = v5 ] || MDFS_IMPL=vendor

# A cell that panics the kernel never reaches the end of this script, so a file
# is the only memory of the attempt that survives the reset. Two attempts is the
# budget: LK falls back to the vendor slot above four slot-A boots that never
# completed, and that fallback restores p25/p26 (board-facts section 2), which
# costs a bench session. A cell that merely fails - md1:5, a dial the modem
# refuses - returns normally, rcS finishes and S98 clears TRY_A, so it costs
# nothing and does not need the guard. Cleared below, once the bearer is up.
#
# A cell is a bench selection that differs from what this image ships, and there
# are two ways to differ: a different implementation, or the same implementation
# out of a different binary. The second one is what a name cannot see - the
# promotion runbook stages /data/v5/bin/lg6151m-rpcd and leaves the role at "v5", so a
# v5 role whose binary is not the image's own is an experiment too (AGENTS
# section 7: a name is not an identity). A boot that runs the shipped pair is not
# a test of anything: if it never gets a bearer, the SIM, the antenna or the APN
# is the suspect, and swapping the proved responder for the vendor's on the
# second such boot would regress the release silently (the alpha.19 release note
# left exactly that question open). The vendor pair is excluded as well - it is
# the floor this guard reverts to and the control a bench measures against, so a
# boot on it that never gets a bearer is evidence about the modem, not about our
# code. The guard arms on a cell only, and it reverts TO the shipped pair, never
# away from it.
ATT=${LG_CELL_ATTEMPTS:-/data/v5/run/cell-attempts}
CELL=0
if [ "$RPCD_IMPL" != "$SHIPPED_RPCD" ] || [ "$MDFS_IMPL" != "$SHIPPED_MDFS" ]; then CELL=1; fi
# The two tests below need the image to carry a copy before "not the image's"
# can mean anything: on a rootfs with none under IMAGE_BIN - an alpha.<n>.dev
# image staged and run out of /data - there is no shipped binary to be, and
# arming would revert the boot to a path the image does not have; the role's
# alive check would then hand it to the vendor binary on every second boot,
# which is not a decision the counter should make. So the rule is "differs from
# a shipped copy that exists", and a boot that has none is left alone.
if [ "$RPCD_IMPL" = v5 ] && [ -e "$IMAGE_BIN/lg6151m-rpcd" ] && [ "$RPCD" != "$IMAGE_BIN/lg6151m-rpcd" ]; then CELL=1; fi
if [ "$MDFS_IMPL" = v5 ] && [ -e "$IMAGE_BIN/lg6151m-mdfs" ] && [ "$MDFS" != "$IMAGE_BIN/lg6151m-mdfs" ]; then CELL=1; fi
if [ "$RPCD_IMPL" = vendor ] && [ "$MDFS_IMPL" = vendor ]; then CELL=0; fi
if [ "$CELL" = 1 ]; then
    tries=$(cat "$ATT" 2>/dev/null || echo 0)
    case "$tries" in ''|*[!0-9]*) tries=0 ;; esac
    if [ "$tries" -ge 2 ]; then
        say "cell guard: $tries attempts recorded without a bearer, running the shipped pair"
        RPCD_IMPL=$SHIPPED_RPCD
        MDFS_IMPL=$SHIPPED_MDFS
        # The revert restores the image's binaries too. A staged binary under
        # /data is most of what made the boot an experiment, so reverting the
        # role name and keeping the staged path would revert nothing - and
        # falling back to that path because the image's copy is not executable
        # would revive the experiment silently. These are the image's paths; if
        # one cannot run, the role's alive check below takes the vendor binary
        # in this same boot and keeps the counter.
        RPCD=$IMAGE_BIN/lg6151m-rpcd
        MDFS=$IMAGE_BIN/lg6151m-mdfs
    else
        mkdir -p "${ATT%/*}" 2>/dev/null || true
        echo $((tries + 1)) > "$ATT" 2>/dev/null || true
        say "cell attempt $((tries + 1)) of 2"
    fi
fi
# Set when a v5 role fell back to its vendor binary in this boot: the attempt
# counter is then kept, so the guard parks on the shipped pair instead of
# retrying a cell that cannot even start its daemon on every reboot.
CELL_FALLBACK=0
# The binary is named beside the role: "v5" is a name, and which binary answers
# to it is what a cell is about (the promotion stages one under /data).
say "daemons: rpcd=$RPCD_IMPL mdfs=$MDFS_IMPL (rpcd_bin=$RPCD mdfs_bin=$MDFS)"
# A cell that cannot keep its daemon alive is not a cell: the modem would get no
# service at all, which is the one outcome worse than the measured vendor pair.
# Measured 2026-11-13 (E13): a wrapper named ccci_fsd took the role, its shebang
# needed /usr/bin/env, the binary never started, and the boot still recorded
# itself as a trial. A log file is not an identity either - /proc/PID/exe is, so
# the record says which binary took the role, not which one was meant to.
alive() { [ -n "$(pidof "$1" 2>/dev/null)" ]; }
ident() {
    for p in $(pidof "$1" 2>/dev/null); do
        say "ident $1 pid=$p exe=$(readlink "/proc/$p/exe" 2>/dev/null || echo '?')"
    done
}
if [ "$RPCD_IMPL" = vendor ]; then
    start_one ccci_rpcd_com 0
else
    # shellcheck disable=SC2086
    start_v5 lg6151m-rpcd "$RPCD" ${LG_RPCD_ARGS:-}
fi
sleep 2
if [ "$MDFS_IMPL" = vendor ]; then
    start_one ccci_fsd 0 0 100
else
    # The file service answers only with --serve: it is the flag that makes the
    # daemon wait for the modem's own boot stage and open the port after it,
    # instead of opening at t=0 and reading nothing. The boot path used to start
    # it without the flag and only warn - measured on the 2026-11-14 cold cell,
    # where the daemon logged "serve=0", served 0 requests while the modem went
    # md1:2 -> 3 -> 5, and the warning sat in a log nobody reads before the modem
    # gives up. The flag belongs here, not in every modem.env.
    case " ${LG_MDFS_ARGS:-} " in
        *" --serve "*) MDFS_ARGS="${LG_MDFS_ARGS}" ;;
        *) MDFS_ARGS="--serve ${LG_MDFS_ARGS:-}" ;;
    esac
    # shellcheck disable=SC2086
    start_v5 lg6151m-mdfs "$MDFS" $MDFS_ARGS
fi
sleep 2
if [ "$RPCD_IMPL" = v5 ]; then
    if alive lg6151m-rpcd; then
        ident lg6151m-rpcd
    else
        say "FAIL lg6151m-rpcd did not stay up; falling back to the vendor rpcd"
        RPCD_IMPL=vendor
        CELL_FALLBACK=1
        start_one ccci_rpcd_com 0
    fi
fi
if [ "$MDFS_IMPL" = v5 ]; then
    if alive lg6151m-mdfs; then
        ident lg6151m-mdfs
    else
        say "FAIL lg6151m-mdfs did not stay up; falling back to the vendor fsd"
        MDFS_IMPL=vendor
        CELL_FALLBACK=1
        start_one ccci_fsd 0 0 100
    fi
fi
say "roles: rpcd=$RPCD_IMPL mdfs=$MDFS_IMPL fallback=$CELL_FALLBACK"
sleep 1
rpc_client_up() {
    [ -n "$(pidof lg6151m-rpcd 2>/dev/null)" ] && return 0
    [ -n "$(pidof ccci_rpcd_com 2>/dev/null)" ] && return 0
    return 1
}

# The NVRAM readiness marker used to come from the vendor nvram_daemon. It is
# now V5's own fail-closed shim: it reads the evidence it is given, refuses if
# any gate is missing, and only then writes the one byte the CCCI daemons wait
# for. The vendor daemon stays as the fallback until the shim has more field
# time, and nothing here fabricates readiness.
md1_now=$(md1)
nvram_ok=0
if [ -x "$NVRAM" ]; then
    set -- --check
    [ -d /mnt/vendor/nvdata/md ] && set -- "$@" --nvram-view-present
    [ -d /mnt/vendor/protect_f/md ] && set -- "$@" --protect-view-present
    { [ -e /dev/ccci_ioctl0 ] || [ -e /dev/ccci_fs ]; } && set -- "$@" --ccci-device-present
    [ -e /dev/block/md1img ] && set -- "$@" --image-evidence
    rpc_client_up && set -- "$@" --rpcd-ready
    [ -n "$md1_now" ] && set -- "$@" --md1-state "$md1_now"
    if "$NVRAM" "$@" --emit-marker /tmp/nvram_init --allow-write; then
        say "nvram marker written by lg6151m-modem-nvram (md1=$md1_now)"
        nvram_ok=1
    else
        say "lg6151m-modem-nvram refused; falling back to the vendor nvram_daemon"
    fi
fi
[ "$nvram_ok" = 1 ] || start_one nvram_daemon
sleep 1

# The CCCI bootstrap is V5's own as of 2026-11-12. lg6151m-mdboot sets the boot data,
# starts the MD, waits for the NVRAM marker, declares the image and polls for
# md1:4 (docs/investigations/ccci-mdinit-behaviour.md). The vendor daemon stays
# only as a fallback for an image that does not carry the binary.
MDBOOT=${LG_MDBOOT:-/usr/sbin/lg6151m-mdboot}
[ -x "$MDBOOT" ] || MDBOOT=/data/v5/bin/lg6151m-mdboot
if [ -x "$MDBOOT" ]; then
    # lg6151m-mdboot owns /dev/ccci_monitor. The node is single-opener and its release
    # path stops the modem, so the daemon stays in the background for the life of
    # the boot; the wait loop below is what decides success.
    "$MDBOOT" --start --marker /tmp/nvram_init --state-timeout 60 \
        >> "/data/v5/logs/lg6151m-mdboot.log" 2>&1 &
    say "lg6151m-mdboot started pid=$!"
else
    start_one ccci_mdinit 0
fi

i=0
while [ "$i" -lt 20 ]; do
    [ "$(md1)" = "4" ] && break
    sleep 2
    i=$((i + 1))
done
[ "$(md1)" = "4" ] || { say "FAIL modem stuck at md1=$(md1)"; exit 2; }
say "md1=4 after $((i * 2))s"
[ -n "$(pidof lg6151m-mdboot 2>/dev/null)" ] && say "modem owner pid=$(pidof lg6151m-mdboot)"

# --- 3. radio and SIM ------------------------------------------------------
at "AT+CFUN=1" >/dev/null 2>&1
sleep 3
say "csq=$(at 'AT+CSQ' | head -1)"

# --- 4. the dial, V5-owned ------------------------------------------------
# The APN ladder. Nothing in git ever carries an APN literal; the value is
# the device's to know:
#   1. the apn key in modem.conf, unless it is empty or the word auto - the
#      operator's override, dialled exactly as written;
#   2. the AUTO dial: an all-zero APN field in the same vendor-shaped 0x0201,
#      leaving the modem to pick the default bearer APN itself. The answer's
#      context names its choice (dial.apn below); the empty field is a
#      measurement this image makes once, on the box, not an assumption;
#   3. if the modem refuses the empty field, the first provisioned PDP
#      context on the AT port (AT+CGDCONT?) that carries a non-empty APN -
#      one read, then one dial with what it said;
#   4. exit 1: the auto dial was refused and nothing named an APN.
APN=$(sed -n 's/^apn=//p' "$CONF" 2>/dev/null | head -1)
AUTO=0
case "$APN" in
    ''|auto) AUTO=1; APN= ;;
esac
if [ "$AUTO" = 1 ]; then
    say "no APN key in $CONF: auto dial, the modem chooses (AT+CGDCONT? as the fallback)"
fi
# IPv4 is the default the vendor client and the phone use on this carrier.
# A v4v6 request can return result 0 while the IPv4 context does not forward
# (measured 2026-11-23); modem.conf may set ip_type=2 or 3 when a venue needs
# it, but the absence of the key means IPv4.
IP_TYPE=$(sed -n 's/^ip_type=//p' "$CONF" 2>/dev/null | head -1)
case "$IP_TYPE" in
    1|2|3) ;;
    *) IP_TYPE=1 ;;
esac
dial() {
    "$MODEMD" --port mipc_wan_cli --register mipc_wan_cli --vendor-shape --dial --apn "$1" --ip-type "$IP_TYPE" 2>&1
}
PLAN=$(dial "$APN")
RC=$?
if [ "$RC" != 0 ] && [ "$AUTO" = 1 ]; then
    say "auto dial refused (rc=$RC); asking the modem for a provisioned context"
    # AT+CGDCONT? answers one line per context, the third quoted field being
    # the APN: +CGDCONT: <cid>,"<pdp_type>","<apn>",... A context without one
    # captures empty and is dropped by the grep; the first named context wins.
    GUESS=$(at 'AT+CGDCONT?' | tr -d '\r' \
        | sed -n 's/^+CGDCONT: [0-9][0-9]*,"[^"]*","\([^"]*\)".*/\1/p' \
        | grep -v '^$' | head -1)
    if [ -n "$GUESS" ]; then
        say "a provisioned context named one; dialling it"
        APN=$GUESS
        PLAN=$(dial "$APN")
        RC=$?
    else
        say "FAIL no apn: the modem chose none and no context carried one; set the key in $CONF"
        exit 1
    fi
fi
say "dial rc=$RC"
[ "$RC" = 0 ] || { say "FAIL dial: $(echo "$PLAN" | tail -2 | tr '\n' ' ')"; exit 3; }
get() { echo "$PLAN" | sed -n "s/^dial\.$1=//p" | head -1; }
# The auto answer names the APN the modem dialled for itself. Recorded in the
# device-local log only; a manual override already knows its own value.
if [ "$AUTO" = 1 ]; then
    GOT_APN=$(get apn)
    if [ -n "$GOT_APN" ]; then
        say "auto APN: the modem chose $GOT_APN"
    else
        say "auto APN: the bearer is up but the modem did not name one"
    fi
fi
IF=$(get ifname); ADDR=$(get v4_addr); PREFIX=$(get v4_prefix)
GW=$(get v4_gw); ALT=$(get v4_alt); MTU=$(get mtu); DNS1=$(get v4_dns1)
[ -n "$IF" ] && [ -n "$ADDR" ] || { say "FAIL dial answer has no interface"; exit 4; }
[ -n "$MTU" ] || MTU=1500
say "bearer $IF $ADDR/$PREFIX gw=$GW mtu=$MTU dns=$DNS1"
# The cell produced a bearer, so it is not a boot-killer: forget the attempts so
# the next boot of the same cell starts from zero. A boot in which a v5 role
# fell back to its vendor binary is not that boot - the cell never carried the
# modem - and clearing the counter there would retry the same broken cell once
# per reboot until the guard ran out.
if [ "$CELL_FALLBACK" = 0 ]; then
    rm -f "$ATT" 2>/dev/null || true
elif [ "$CELL" = 1 ]; then
    say "cell fell back to vendor; attempt counter kept at $(cat "$ATT" 2>/dev/null || echo 0)"
else
    # The shipped pair spends nothing, so there is no counter to keep; saying
    # "cell fell back" here would attribute an experiment to the release.
    say "a v5 role fell back to its vendor binary; the shipped pair spends no attempt"
fi

# --- 5. configure it ------------------------------------------------------
# The netdev keeps its identity across a rename, but the modem keeps answering
# with the name it created (ccmni<N>). /run/v5/wan.map remembers the pair, so a
# second dial on a live system reuses the renamed device instead of renaming a
# name that no longer exists (that mistake cost one bearer on 2026-11-12).
MAP=/run/v5/wan.map
ORIG=$IF
LAST_ORIG=; LAST_NAME=
[ -f "$MAP" ] && read -r LAST_ORIG LAST_NAME < "$MAP" 2>/dev/null

# The modem's data interface is one netdev, and a previous bring-up renamed
# it to wwan0. A later data call then answers "ccmniN" but no such netdev
# appears: the call is on the renamed wwan0. Treating that as a failed dial
# leaves the old address on wwan0 and the new one unapplied - measured
# 2026-11-23, second dial on one boot: ping died while the modem was online.
# Resolve the bearer by what exists, never by the answer's name alone. The
# short wait also covers a netdev that the kernel creates just after 0x0202.
if [ ! -d "/sys/class/net/$IF" ]; then
    i=0
    while [ "$i" -lt 3 ] && [ ! -d "/sys/class/net/$IF" ]; do
        sleep 1
        i=$((i + 1))
    done
fi
if [ ! -d "/sys/class/net/$IF" ]; then
    if [ -n "$LAST_NAME" ] && [ -d "/sys/class/net/$LAST_NAME" ]; then
        IF=$LAST_NAME
        say "modem's $ORIG has no netdev; using $IF from wan.map"
    elif [ -d /sys/class/net/wwan0 ]; then
        IF=wwan0
        say "modem's $ORIG has no netdev; using the renamed bearer $IF"
    else
        say "FAIL dial answered $ORIG but no bearer netdev exists"
        exit 4
    fi
elif [ "$IF" != "wwan0" ]; then
    if [ -d /sys/class/net/wwan0 ]; then
        if [ -n "$LAST_ORIG" ] && [ "$LAST_ORIG" != "wwan0" ] && [ ! -d "/sys/class/net/$LAST_ORIG" ]; then
            stale=$LAST_ORIG
        else
            stale=wwan-old; n=1
            while [ -d "/sys/class/net/$stale" ]; do stale="wwan-old$n"; n=$((n + 1)); done
        fi
        # The stale address must not survive the move: two wwan* addresses
        # make lg6151m-modemd's one-wwan fallback refuse the live bearer as
        # ambiguous (2026-11-23).
        ip link set wwan0 down 2>/dev/null
        ip addr flush dev wwan0 2>/dev/null
        if ip link set wwan0 name "$stale" 2>/dev/null; then
            say "moved stale wwan0 -> $stale"
        else
            # A netdev that refuses the move is still the one the modem's
            # data call is on; reuse it rather than lose the bearer.
            say "could not move wwan0 aside; reusing it for $ORIG"
            IF=wwan0
        fi
    fi
    if [ "$IF" != "wwan0" ] && ip link set "$IF" name wwan0 2>/dev/null; then
        say "renamed $IF -> wwan0"
        IF=wwan0
    elif [ "$IF" != "wwan0" ]; then
        say "could not rename $IF; reusing wwan0"
        IF=wwan0
    fi
fi
for n in 0 1 2 3 4 5 6 7; do
    [ -d "/sys/class/net/ccmni$n" ] || continue
    ip route flush dev "ccmni$n" 2>/dev/null
    ip addr flush dev "ccmni$n" 2>/dev/null
done
mkdir -p /run/v5 2>/dev/null
printf '%s %s\n' "$ORIG" "$IF" > "$MAP" 2>/dev/null
ip route flush dev "$IF" 2>/dev/null
ip addr flush dev "$IF" 2>/dev/null
ip addr replace "$ADDR/$PREFIX" dev "$IF" 2>/dev/null
ip link set "$IF" mtu "$MTU" up 2>/dev/null
if [ -n "$DNS1" ]; then
    printf 'nameserver %s\n' "$DNS1" > /run/resolv.conf 2>/dev/null
fi

# --- 6. prove it, and pick the gateway that works -------------------------
# The answer carries no gateway. The vendor client uses address + 1, which is
# right whenever that stays inside the subnet (measured on /26, /27, /28, /29).
# A /30 breaks it: address + 1 is the broadcast address, the kernel refuses it
# ("Nexthop has invalid gateway", with or without onlink; 2026-11-12, and
# again on a host kernel 6.18 on 2026-11-26), so the subnet-side address from
# tag 0x8121 is the fallback. onlink bypasses the subnet check; reachability
# decides.
#
# Two things make a candidate the gateway, and both are checked: the kernel
# took the route, and the bearer itself forwards through it. Until 2026-11-26
# neither was. route_via swallowed the refusal, and the probe was an unbound
# ping that leaves by whichever default route wins - with the wire up, eth1's.
# So on the 24 h soak boot the dial named 10.99.22.3 for 10.99.22.2/30 (that
# /30's broadcast), the route was never installed, the probe went out on the
# wire and answered, and the log said "internet ok via 10.99.22.3 after 1s".
# The bearer then had no default route for 6 h 25 min - the cellular standby
# was not armed - until an operator's SIM swap dialled 10.67.227.249/30, whose
# +1 is a host (docs/investigations/soak24-alpha38.md, finding A). The probe
# is bound to the bearer now, so a candidate only counts when wwan0 itself
# carries the packet.
#
# The bearer is not forwarding the moment the dial answers. Measured on the
# alpha.22 release, 2026-11-16: four boots in a row logged "internet FAILED"
# 18 s after the dial and carried traffic a minute later, and that line read
# like a defect for a day. So the check waits instead of guessing once, says
# what it is waiting for, and names how long it waited. LG_MODEM_WAIT is the
# window in seconds (default 120); a bench shortens it, 0 means one round.
WAIT=${LG_MODEM_WAIT:-120}
route_via() {
    ip route replace default via "$1" dev "$IF" onlink >/dev/null 2>&1
}
probe() {
    i=0
    while [ "$i" -lt 3 ]; do
        ping -I "$IF" -c 1 -W 2 8.8.8.8 >/dev/null 2>&1 && return 0
        i=$((i + 1))
        sleep 1
    done
    return 1
}
up=no
t0=$(date +%s)
end=$((t0 + WAIT))
round=0
window() {
    while :; do
        round=$((round + 1))
        for g in "$GW" "$ALT"; do
            [ -n "$g" ] || continue
            if ! route_via "$g"; then
                say "the kernel refused $g as a gateway for ${ADDR:-?}/${PREFIX:-?}; next candidate"
                continue
            fi
            if probe; then
                up=yes; GW=$g
                return 0
            fi
        done
        now=$(date +%s)
        left=$((end - now))
        [ "$left" -gt 0 ] || return 1
        say "no traffic yet via $GW ${ALT:-} (round $round, ${left}s left)"
        sleep 5
    done
}
conclude() {
    if [ "$up" = yes ]; then
        # Two statements, not `$(( $(date +%s) - t0 ))`: a command
        # substitution inside the arithmetic expansion is a corner some shells
        # get wrong (bash 5.3.20 runs the real date there, not the harness's
        # function), and the conclusion has to be a number everywhere.
        t1=$(date +%s)
        say "internet ok via $GW after $(( t1 - t0 ))s"
    else
        say "internet FAILED after ${WAIT}s via $GW ${ALT:-}"
    fi
    say "== done"
}
# The window proves the bearer; it does not get to hold the boot chain behind
# it. `S30modem` runs this script under `timeout`, and the wrapper is what
# ended the first hardware boot of the window (alpha.23.dev.1, 2026-11-16): it
# printed four rounds and was killed at 120 s, so the one line that matters -
# the conclusion - never appeared. The route goes in now (route_via writes it
# before the first probe, so the LAN can forward the moment rcS gets there) and
# the proving runs detached by default. LG_MODEM_BLOCK=1 keeps it synchronous
# for the bench and for the unit test that compares the lines; that path is also
# what the exit code describes - a detached window has nobody to report to but
# the log.
#
# The first candidate the kernel takes is the one installed here, so a /30
# that puts address + 1 on its broadcast does not leave the bearer routeless
# until the detached window gets to the second candidate.
if ! route_via "$GW"; then
    say "the kernel refused $GW as a gateway for ${ADDR:-?}/${PREFIX:-?}; installing the subnet-side one"
    route_via "$ALT" || true
fi
# The bearer is configured and the chain is done with the MIPC channel: hand
# it to the keep producer, whose facts the health plane judges. (The default
# matters because the window block is executed standalone by the unit test,
# which starts halfway through this script; and touch, not ": >", because a
# failed redirection on a special builtin exits the shell.)
touch "${KEEP_MARKER:-/run/v5/modem.keep}" 2>/dev/null || true
# The cellular document (ADR-0032) is NOT applied here, after the bearer is up.
# A doc apply opens a second MIPC channel for its read-back even when every
# value already matches; measured 2026-11-23, that killed a working data call
# within one ping. The control plane applies the document and then runs
# `lg6151m-modemd reattach`, whose CFUN cycle ends by running this bring-up again;
# the boot path only has to dial.
if [ "${LG_MODEM_BLOCK:-0}" = "1" ]; then
    window || :
    conclude
    [ "$up" = yes ] || exit 5
else
    ( window || :; conclude ) >/dev/null 2>&1 &
fi
exit 0
