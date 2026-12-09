#!/bin/sh
# v5wifi-bringup - the WiFi side of the LAN: the AP netdevs, the MLO
# composition, the guest BSS (ADR-0035 rule 3).
#
# What this script owns: everything nl80211 on this box. It creates the AP
# netdevs (v5wifid - source, over generic netlink), groups the MLD over both
# radios or falls back to dual-BSS, and starts the guest plane's own BSS.
# Every kernel write holds /run/v5/net.lock (ADR-0035 rule 2) - ap-mld0 is a
# declared model object, so the netdev teardown and rebuild are one locked
# window each against the resident reconcile.
#
# Who runs it: S35lan at boot (it is the LAN script's WiFi half, split out
# so a band or topology change re-runs *this* and not the bridge repair),
# and v5wifi-apply.sh when the operator's document asks for a different
# topology. Nothing else re-runs boot scripts (ADR-0035).
#
# Every failure logs and returns 0: a WiFi fault must not cost the LAN, the
# management channel or the boot.
set -u

LOG=${V5_LOG:-/tmp/v5-boot.log}
log() { printf '%s %s
' "$(date -u +%H:%M:%S 2>/dev/null || echo '-')" "$*" >> "$LOG" 2>/dev/null || true; }

BR=br-lan
AP=wlan0
AP5=wlan1
# The AP netdevs are created by v5wifid (source: nl80211 over generic netlink).
# The image carries no vendor iw since alpha.24 (legal-review.md section 3), so
# there is nothing to fall back to: a missing v5wifid is a build defect, and it
# is said out loud instead of being covered by a vendor tool that would make the
# AP work for the wrong reason. v5wifid keeps iw's argument shapes, so every
# call site below is the same as it was.
IW=/usr/sbin/v5wifid
if [ ! -x "$IW" ]; then
    log "error: $IW is missing or not executable; the AP cannot be created"
fi
RUN=/run/v5
WIFI_KEY_FILE=/data/v5/secrets/wifi_psk
# The operator's WiFi document, rendered by the GUI's control plane (ADR-0030).
# The boot chain reads the same file the control writes, so a reboot keeps the
# SSID and the passphrase a control set instead of reverting to the template.
WIFI_ENV=/data/v5/etc/wifi.env
# ADR-0035 rule 2: netdev writes share v5netd's lock.
NETLOCK=$RUN/net.lock
mkdir -p "$RUN" /data/v5/run /data/v5/logs 2>/dev/null || true

# start_hostapd <pidfile> <src> <hostapd> [args...]
# v5hostapd.sh owns the pidfile and forwards hostapd's stdout/stderr to
# v5logd; this waits only for the wrapper to publish the pidfile, never for
# hostapd to daemonize (there is no -B any more).
start_hostapd() {
    _pf=$1
    _src=$2
    shift 2
    if [ ! -x /usr/sbin/v5hostapd.sh ]; then
        log "wifi: FAIL /usr/sbin/v5hostapd.sh is missing"
        return 1
    fi
    # /data survives a reboot, and so does a pidfile whose wrapper was killed:
    # the wait below would then see the stale file at once, read a dead pid and
    # kill the wrapper before it could write its own - which is how every boot
    # after 2026-11-13 took the dual-BSS fallback while the document asked for
    # the MLD (measured 2026-11-25: hostapd-mld.pid still held pid 1675 from a
    # previous boot, and the MLD path failed at 00:00:25 with no log line).
    rm -f "$_pf"
    /usr/sbin/v5hostapd.sh --pidfile "$_pf" --src "$_src" -- "$@" >>"$LOG" 2>&1 &
    _hp=$!
    _i=0
    while [ ! -s "$_pf" ] && [ "$_i" -lt 50 ]; do
        sleep 0.1
        _i=$((_i + 1))
    done
    if [ -s "$_pf" ] && kill -0 "$(cat "$_pf")" 2>/dev/null; then
        sleep 0.5
        if kill -0 "$(cat "$_pf")" 2>/dev/null; then
            return 0
        fi
    fi
    kill "$_hp" 2>/dev/null || true
    return 1
}

# --- 3. WiFi AP -------------------------------------------------------------
if [ -r "$WIFI_ENV" ]; then
    # shellcheck disable=SC1090
    if . "$WIFI_ENV" 2>/dev/null; then
        export V5_WIFI_SSID="${WIFI_SSID:-}"
        export V5_WIFI_GUEST_SSID="${WIFI_GUEST_SSID:-}"
        export V5_WIFI_SECURITY="${WIFI_SECURITY:-wpa2}"
        # The document's topology (ADR-0032): a band is on or off, and MLO is
        # one MLD over both - so it needs both. Absent keys leave the shipped
        # behaviour (both bands, MLO on), which is what an image without a
        # wifi.json renders.
        export V5_WIFI_2G="${WIFI_2G:-1}"
        export V5_WIFI_5G="${WIFI_5G:-1}"
        export V5_WIFI_MLO="${WIFI_MLO:-${V5_WIFI_MLO:-1}}"
        # The channel and width are read by the renderer, which runs as its own
        # process: a variable that '.' merely sets is invisible to it, so these
        # four have to be exported. They were not until 2026-11-20, which is why
        # the document's channel never reached hostapd and both bands fell back
        # to ACS - an AP that scans forever never beacons.
        export WIFI_2G_CHANNEL="${WIFI_2G_CHANNEL:-}"
        export WIFI_2G_WIDTH="${WIFI_2G_WIDTH:-}"
        export WIFI_5G_CHANNEL="${WIFI_5G_CHANNEL:-}"
        export WIFI_5G_WIDTH="${WIFI_5G_WIDTH:-}"
        log "wifi: read $WIFI_ENV (ssid=${WIFI_SSID:-?} security=${WIFI_SECURITY:-wpa2} ch=${WIFI_2G_CHANNEL:-auto}/${WIFI_5G_CHANNEL:-auto})"
    else
        log "wifi: FAIL cannot source $WIFI_ENV; the template's SSID stands"
    fi
fi
# The source-built mt7996e is the only build that registers on this board (the
# tree build in the base image failed probe with -EINVAL, 2026-11-11). Stage the
# board's factory calibration from fh_data via firmware_class.path when valid,
# falling back cleanly to the built-in mt7992_eeprom_23.bin otherwise.
if [ ! -s "$WIFI_KEY_FILE" ]; then
    mkdir -p /data/v5/secrets 2>/dev/null
    if (umask 077; tr -dc 'a-z0-9' < /dev/urandom | head -c 16 > "$WIFI_KEY_FILE") 2>/dev/null; then
        chmod 600 "$WIFI_KEY_FILE" 2>/dev/null
        log "wifi: no key found, generated a random WPA2 passphrase in $WIFI_KEY_FILE: $(cat "$WIFI_KEY_FILE" 2>/dev/null)"
    else
        log "wifi: FAIL could not create $WIFI_KEY_FILE; AP stays down"
    fi
fi

if ! grep -q '^mt7996e ' /proc/modules 2>/dev/null; then
    if [ -x /usr/sbin/v5wifi-eeprom.sh ]; then
        /usr/sbin/v5wifi-eeprom.sh >>"$LOG" 2>&1 || true
    fi
    modprobe mt7996e 2>>"$LOG" && log "wifi: loaded mt7996e"
fi
i=0
while [ ! -d "/sys/class/net/$AP" ] && [ "$i" -lt 20 ]; do
    sleep 1
    i=$((i + 1))
done
if [ -d "/sys/class/net/$AP" ]; then
    log "wifi: $AP present after ${i}s"
    base=$(cat "/sys/class/net/$AP/address" 2>/dev/null)
    last=${base##*:}
    case "$last" in
        [0-9a-fA-F][0-9a-fA-F]) ;;
        *) last=00 ;;
    esac
    n=$((0x$last + 1))
    [ "$n" -gt 255 ] && n=1
    mac5=$(printf '%s:%02x' "${base%:*}" "$n")

    # --- 3m. MLO: one MLD (ap-mld0), two links, one hostapd --------------
    # The OpenWrt ap-mld patch set (in /usr/sbin/hostapd.mlo) groups an MLD by
    # interface name: both link configs bind the same netdev ap-mld0 with
    # explicit mld_link_id 0/1, and mac80211 places the links on the two
    # radios of the multi-radio wiphy (measured 2026-11-13: link 0 AP-ENABLED
    # on 2.4 GHz, client frames on link 1 at 5 GHz). wlan0/wlan1 do not exist
    # in this mode; ap-mld0 is the bridge port. V5_WIFI_MLO=0 falls back to
    # the dual-BSS mode below.
    mlo=no
    # One MLD needs both links (a single-link MLD is an AP with extra setup and
    # no benefit), so a disabled band takes the dual-BSS path.
    if [ "${V5_WIFI_MLO:-1}" = 1 ] && [ "${V5_WIFI_2G:-1}" = 1 ] && \
       [ "${V5_WIFI_5G:-1}" = 1 ] && [ -x /usr/sbin/hostapd.mlo ] && \
       [ -n "$base" ] && [ -x "$IW" ]; then
        for b in 2g 5g; do
            p=$(cat "/data/v5/run/hostapd-$b.pid" 2>/dev/null || echo)
            [ -n "$p" ] && kill "$p" 2>/dev/null
        done
        p=$(cat /data/v5/run/hostapd-mld.pid 2>/dev/null || echo)
        [ -n "$p" ] && kill "$p" 2>/dev/null
        # The wrapper's trap kills hostapd and removes the pidfile; give it a
        # bounded window instead of a fixed sleep that can race the netdev.
        _n=0
        while [ "$_n" -lt 50 ]; do
            _alive=0
            for _b in 2g 5g mld; do
                _p=$(cat "/data/v5/run/hostapd-$_b.pid" 2>/dev/null || echo)
                [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null && _alive=1
            done
            [ "$_alive" = 0 ] && break
            sleep 0.1
            _n=$((_n + 1))
        done
        # The netdev teardown and the rebuild each hold the write lock as one
        # window (ADR-0035 rule 2): ap-mld0 is a declared model object, so the
        # resident reconcile would otherwise re-create or re-enslave a netdev
        # this path is in the middle of deleting. The sleeps stay outside.
        flock "$NETLOCK" sh -c 'IW="$1"; AP="$2"; AP5="$3"
            ip link set "$AP" down 2>/dev/null || true
            "$IW" dev "$AP" del 2>/dev/null || true
            [ -d "/sys/class/net/$AP5" ] && "$IW" dev "$AP5" del 2>/dev/null
            "$IW" dev ap-mld0 del 2>/dev/null || true' netlock "$IW" "$AP" "$AP5" >>"$LOG" 2>&1
        sleep 1
        if flock "$NETLOCK" sh -c 'IW="$1"; base="$2"
            "$IW" phy phy0 interface add ap-mld0 type __ap addr "$base" 2>/dev/null &&
            ip link set ap-mld0 up 2>/dev/null' netlock "$IW" "$base" >>"$LOG" 2>&1; then
            if V5_WIFI_ROOT=/data/v5 V5_WIFI_TEMPLATES=/etc/v5/wifi \
               V5_WIFI_SECRET="$WIFI_KEY_FILE" V5_WIFI_IFACE=ap-mld0 \
               /usr/sbin/wifi-runtime-conf.sh 2g >>"$LOG" 2>&1 && \
               V5_WIFI_ROOT=/data/v5 V5_WIFI_TEMPLATES=/etc/v5/wifi \
               V5_WIFI_SECRET="$WIFI_KEY_FILE" V5_WIFI_IFACE=ap-mld0 \
               /usr/sbin/wifi-runtime-conf.sh 5g >>"$LOG" 2>&1; then
                printf 'ieee80211be=1\nmld_ap=1\nmld_link_id=0\nbssid=%s\n' "$base" \
                    >> /data/v5/run/hostapd-2g.conf
                printf 'mld_ap=1\nmld_link_id=1\nbssid=%s\n' "$mac5" \
                    >> /data/v5/run/hostapd-5g.conf
                if start_hostapd /data/v5/run/hostapd-mld.pid hostapd-mld \
                   /usr/sbin/hostapd.mlo /data/v5/run/hostapd-2g.conf /data/v5/run/hostapd-5g.conf; then
                    log "wifi: MLD up (ap-mld0 = $base, links 2g+5g)"
                    mlo=yes
                else
                    log "wifi: FAIL hostapd.mlo start; falling back to dual-BSS"
                fi
            else
                log "wifi: FAIL MLD config generation; falling back to dual-BSS"
            fi
        else
            log "wifi: FAIL could not create ap-mld0; falling back to dual-BSS"
        fi
        if [ "$mlo" = no ]; then
            flock "$NETLOCK" "$IW" dev ap-mld0 del 2>/dev/null || true
            sleep 1
            flock "$NETLOCK" sh -c 'IW="$1"; AP="$2"; base="$3"
                "$IW" phy phy0 interface add "$AP" type __ap 2>/dev/null &&
                ip link set "$AP" address "$base" 2>/dev/null; ip link set "$AP" up 2>/dev/null' \
                netlock "$IW" "$AP" "$base" >>"$LOG" 2>&1
        fi
    fi

    if [ "$mlo" = yes ]; then
        :
    elif [ "${V5_WIFI_2G:-1}" != 1 ]; then
    log "wifi: 2.4 GHz is off in the document; $AP stays down"
    rc=2
    else
    V5_WIFI_ROOT=/data/v5 V5_WIFI_STAGE=/usr/sbin \
    V5_WIFI_HOSTAPD=/usr/sbin/hostapd \
    V5_WIFI_CONFGEN=/usr/sbin/wifi-runtime-conf.sh \
    V5_WIFI_TEMPLATES=/etc/v5/wifi V5_WIFI_SECRET="$WIFI_KEY_FILE" V5_WIFI_IFACE="$AP" \
    timeout 40 /usr/sbin/wifi-ap.sh up 2g >>"$LOG" 2>&1
    rc=$?
    case $rc in
        0) log "wifi: ap up on $AP" ;;
        1) log "wifi: ap already running" ;;
        *) log "wifi: FAIL ap start rc=$rc" ;;
    esac

    # --- 3b. second band (5 GHz) -------------------------------------------
    # mac80211 refuses two AP interfaces with the same address (-ENOTUNIQ,
    # measured 2026-11-11), and the interface tool creates the new netdev with
    # the wiphy's permanent address. Give wlan1 its own address (last octet
    # + 1) before opening it; hostapd's bridge= then adds it to br-lan.
    if [ "${V5_WIFI_5G:-1}" != 1 ]; then
        log "wifi: 5 GHz is off in the document; $AP5 stays down"
    elif [ "$rc" = 0 ] || [ "$rc" = 1 ]; then
        if [ ! -d "/sys/class/net/$AP5" ] && [ -x "$IW" ]; then
            if flock "$NETLOCK" sh -c 'IW="$1"; AP5="$2"; mac5="$3"
                "$IW" phy phy0 interface add "$AP5" type __ap 2>/dev/null &&
                ip link set "$AP5" address "$mac5" 2>/dev/null &&
                ip link set "$AP5" up 2>/dev/null' netlock "$IW" "$AP5" "$mac5" >>"$LOG" 2>&1; then
                log "wifi: $AP5 address $mac5 (locked window)"
            else
                log "wifi: FAIL could not create/address $AP5"
            fi
        fi
        if [ -d "/sys/class/net/$AP5" ]; then
            V5_WIFI_ROOT=/data/v5 V5_WIFI_STAGE=/usr/sbin \
            V5_WIFI_HOSTAPD=/usr/sbin/hostapd \
            V5_WIFI_CONFGEN=/usr/sbin/wifi-runtime-conf.sh \
            V5_WIFI_TEMPLATES=/etc/v5/wifi V5_WIFI_SECRET="$WIFI_KEY_FILE" V5_WIFI_IFACE="$AP5" \
            timeout 40 /usr/sbin/wifi-ap.sh up 5g >>"$LOG" 2>&1
            rc5=$?
            case $rc5 in
                0) log "wifi: ap up on $AP5 (5 GHz)" ;;
                1) log "wifi: ap already running on $AP5" ;;
                *) log "wifi: FAIL 5 GHz ap start rc=$rc5" ;;
            esac
        fi
    fi
    fi
else
    log "wifi: FAIL $AP did not appear after ${i}s; AP stays down"
fi


# --- 3d. guest plane (ADR-0022) ---------------------------------------------
# br-guest is the model's: S16netd -> v5netd creates the bridge, its MAC and
# its two addresses. What is here is what a model cannot express - the isolated
# BSS that feeds it and its own secret - plus the verdict.
#
# The guest is one more AP interface on the 2.4 GHz radio, started from its own
# hostapd process and not as a third link of the LAN's MLD: extra links would
# put guest traffic on the same MLD (and the same roaming state) as the LAN's,
# and the isolation this exists for is a bridge question, not a radio one.
#
# One wall stands between a guest and the box: the nft guest zone drops
# br-guest -> br-lan/usb0, which is a routed hop across two bridges. The box's
# own services are unreachable from the guest because the guest zone's input
# allow-list is dhcp/dhcpv6/dns/icmp - no ssh, no http. Guests may talk to each
# other, so the guest profile carries no ap_isolate (ADR-0022, 2026-11-26):
# the isolation is between the guest network and the main network, not among
# the guests.
GBR=br-guest
GAP=ap-guest
GKEY=/data/v5/secrets/wifi_guest_psk
guest_ok=no
if [ "${WIFI_GUEST:-1}" != 1 ]; then
    # ADR-0022's guest plane has an off switch in the document (ADR-0032);
    # turning it off leaves br-guest and its firewall zone in place, so the
    # isolation is still there when the BSS comes back.
    log "guest: off in the document"
elif [ "${V5_WIFI_2G:-1}" != 1 ]; then
    # The guest BSS rides the 2.4 GHz radio (its own hostapd, one more BSS on
    # that band); with the band off there is nowhere to put it.
    log "guest: skipped (2.4 GHz is off in the document)"
elif [ ! -d "/sys/class/net/$GBR" ]; then
    log "guest: FAIL $GBR is missing (the model did not create it)"
elif [ ! -x "$IW" ]; then
    log "guest: FAIL $IW is missing; no guest BSS"
else
    if [ ! -s "$GKEY" ]; then
        mkdir -p /data/v5/secrets 2>/dev/null
        if (umask 077; tr -dc 'a-z0-9' < /dev/urandom | head -c 16 > "$GKEY") 2>/dev/null; then
            chmod 600 "$GKEY" 2>/dev/null
            log "guest: no key found, generated the guest passphrase in $GKEY"
        else
            log "guest: FAIL could not create $GKEY"
        fi
    fi
    gbase=$(cat "/sys/class/net/ap-mld0/address" 2>/dev/null)
    [ -n "$gbase" ] || gbase=$(cat "/sys/class/net/$AP/address" 2>/dev/null)
    glast=${gbase##*:}
    case "$glast" in
        [0-9a-fA-F][0-9a-fA-F]) ;;
        *) glast=00 ;;
    esac
    # A third BSS on the same radio needs its own address: mac80211 refuses two
    # AP interfaces with one address (-ENOTUNIQ). base+2 sits next to the MLD's
    # two links (base, base+1) and clear of both.
    gn=$((0x$glast + 2))
    [ "$gn" -gt 255 ] && gn=2
    gmac=$(printf '%s:%02x' "${gbase%:*}" "$gn")
    if [ ! -d "/sys/class/net/$GAP" ]; then
        flock "$NETLOCK" "$IW" phy phy0 interface add "$GAP" type __ap addr "$gmac" \
            >>"$LOG" 2>&1 || log "guest: FAIL could not create $GAP"
    fi
    if [ -d "/sys/class/net/$GAP" ]; then
        flock "$NETLOCK" sh -c 'ip link set "$1" address "$2" 2>/dev/null || true
            ip link set "$1" up 2>/dev/null || true' sh "$GAP" "$gmac"
        if V5_WIFI_ROOT=/data/v5 V5_WIFI_TEMPLATES=/etc/v5/wifi \
           V5_WIFI_SECRET="$GKEY" V5_WIFI_IFACE="$GAP" V5_WIFI_BRIDGE="$GBR" \
           /usr/sbin/wifi-runtime-conf.sh guest >>"$LOG" 2>&1; then
            if start_hostapd /data/v5/run/hostapd-guest.pid hostapd-guest \
                 /usr/sbin/hostapd /data/v5/run/hostapd-guest.conf; then
                guest_ok=yes
                log "wifi: guest BSS up on $GAP ($gmac, ssid V5-WiFi-Guest, bridge $GBR)"
            else
                log "guest: FAIL hostapd refused the guest BSS"
            fi
        else
            log "guest: FAIL guest config generation"
        fi
        # hostapd owns the membership (bridge= in the profile); this only
        # watches for it, because a BSS that started but never joined the
        # bridge is a guest network with no address and no DHCP.
        if [ "$guest_ok" = yes ]; then
            i=0
            while [ ! -e "/sys/class/net/$GBR/brif/$GAP" ] && [ "$i" -lt 10 ]; do
                sleep 1
                i=$((i + 1))
            done
            if [ -e "/sys/class/net/$GBR/brif/$GAP" ]; then
                log "guest: $GAP joined $GBR after ${i}s"
            else
                guest_ok=no
                log "guest: FAIL $GAP did not join $GBR"
            fi
        fi
    fi
fi

# The AP netdev differs by mode: ap-mld0 on the MLO path, wlan0/wlan1 on the
# dual-BSS fallback. Report whichever exists *and* is a bridge member, so the
# verdict cannot say "ap=down" on a boot whose access point is up (alpha.16
# logged ap=down mld=up on every MLO boot).
wifi=down
for a in ap-mld0 "$AP" "$AP5"; do
    if [ -d "/sys/class/net/$a" ] && brctl show "$BR" 2>/dev/null | grep -qw "$a"; then
        wifi=$a
        break
    fi
done
# A hostapd that was killed leaves its control socket on /data, and the health
# plane's wifi.ap judges every socket whose netdev exists - a stale one for an
# interface this boot did not build would read as an AP that stopped answering
# (measured 2026-11-25: three ap-mld0 sockets outlived the failed MLD attempt
# and the AP read 0 while both BSSes were beaconing).
for _s in /data/v5/run/hostapd/*; do
    [ -S "$_s" ] || continue
    _n=${_s##*/}
    [ -d "/sys/class/net/$_n" ] || rm -f "$_s"
done

log "wifi: done ap=$wifi guest=$guest_ok"
exit 0
