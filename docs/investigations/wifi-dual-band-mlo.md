# Dual-band and WiFi 7 on the source mt7996e: it works, and what it took

> **Answer:** 2.4 GHz and 5 GHz run **at the same time**, and since
> 2026-11-13 they are **one AP MLD** (cross-band MLO, `ap-mld0`, link 0 =
> 2.4 GHz, link 1 = 5 GHz at 160 MHz with DFS CAC) via the OpenWrt ap-mld
> hostapd build. A WiFi 7 client using both links at once was measured on
> 2026-11-25 (the MLD had been silently skipped for twelve days before that;
> see the last section). The original dual-band wall was `-ENOTUNIQ` from mac80211
> (second interface created with the first one's address), and the MLO wall
> was stock hostapd grouping MLDs by interface name.

## The measurement that settles it (2026-11-11, alpha.14)

```
Interface wlan1
    ssid V5-WiFi-5G
    type AP
    channel 36 (5180 MHz), width: 80 MHz, center1: 5210 MHz
Interface wlan0
    ssid V5-WiFi-2G
    type AP
    channel 6 (2437 MHz), width: 20 MHz, center1: 2437 MHz
```

Both hostapd processes run, both interfaces are `br-lan` ports, and the 5 GHz
BSS logs `Enabling beacon protection as IEEE 802.11be is enabled for this BSS`.

## What went wrong before

Creating the second interface with the vendor `iw`:

```
iw phy phy0 interface add wlan1 type __ap
cat /sys/class/net/wlan0/address   -> <wlan0-mac>
cat /sys/class/net/wlan1/address   -> <wlan0-mac>        (same)
ip link set wlan1 up               -> SIOCSIFFLAGS fails
```

A direct `SIOCSIFFLAGS` probe returns **errno 76 (ENOTUNIQ)**.
`net/mac80211/iface.c` returns `-ENOTUNIQ` when two interfaces with the same
address are not allowed to coexist (AP + AP). The vendor `iw` creates the new
interface with the wiphy's permanent address, which wlan0 already uses.

Fix: assign an address before opening.

```
ip link set wlan1 address <wlan0-mac, last octet + 1>
ip link set wlan1 up               -> ok
hostapd ... wlan1                  -> AP-ENABLED, ch36/80 MHz
```

## Why "one channel" was misleading

`iw phy` prints the **per-radio** interface combination:

```
#{ AP } <= 16, #{ managed } <= 19, total <= 19, #channels <= 1
```

That is correct for one radio and is not the chip's limit. The 6.18 driver
registers a multi-radio wiphy (`wiphy->radio`); each radio has one channel,
and the 7992 global combination allows two. Patching the per-radio
`num_different_channels` from 1 to 2 makes `wiphy_register` fail with
`-EINVAL`, which is the kernel enforcing that a radio has one channel - not a
statement about the chip.

## What is still open

**MLO association on air - closed 2026-11-25.** The MLD was not even running
between 2026-11-13 and that date (a stale pidfile skipped it; see the section at
the end), and the first boot that ran it again carried a WiFi 7 handset on both
links at once. Measured, not argued.

**160 MHz client throughput.** The AP side takes 160 MHz (CAC passed,
`bandwidth=160` set); an on-air 160 MHz client measurement is open.

**WPA3.** The ap-mld build is a WPA2-PSK profile: the 2026-08 upstream
snapshot dropped EC/bignum from the internal crypto backend, so SAE needs an
openssl-class backend built first. The deployed profile is WPA2-PSK either
way.

## MLO: how it actually works (2026-11-13)

Stock hostapd 2.12 groups an AP MLD **by interface name**
(`hostapd_bss_setup_multi_link`: `conf->iface` must equal `mld->name`), so two
netdevs can never join one MLD - that wall is what the OpenWrt ap-mld patch
set removes only partially; the working shape is different anyway:

- **one netdev** `ap-mld0` (created on phy0, address = the old wlan0 MAC);
- **one hostapd process, two config files**, both `interface=ap-mld0`, with
  explicit `mld_link_id=0` (2.4 GHz link) and `mld_link_id=1` (5 GHz link,
  160 MHz, `ieee80211h=1`), each with its own channel/width lines and
  `bssid=` (the wlan0/wlan1 MACs);
- mac80211's multi-radio wiphy places the links on the two radios
  (`NL80211_CMD_ADD_LINK`, `valid_links=0x3`);
- wlan0/wlan1 do not exist in this mode; `ap-mld0` is the br-lan port.

Measured on the device (probe v5, (local workstation capture)):
one MLD, link 0 `AP-ENABLED` on 2.4 GHz, management frames from client MACs
arriving on link 1 at 5 GHz. The build is `hostapd.git 831364bf` (the OpenWrt
master pin) + 148 of the 185 OpenWrt patches + the OpenWrt package `src/`
extras (ubus/ucode stubs); pinned in [sources.lock](../../sources.lock), the
applied-patch list sits beside the build script under `_local/work/wifi/`.
S35lan ships the mode (`V5_WIFI_MLO=0` falls back to the dual-BSS path).

Probing notes that cost time, recorded so they are not repeated: a failed MLD
setup leaves the per-band netdev wedged (`Could not set interface flags (UP)`;
recover with `iw dev <if> del` + re-add), and `mld_link_id=-1` is not a valid
config value - the netifd wrapper computes link ids itself, explicit 0/1 is
what works.

## 2026-11-25: why the MLD was not coming up, and what now watches it

The box booted into the **dual-BSS** fallback on every boot since 2026-11-13
while `/data/v5/etc/wifi.env` said `WIFI_MLO=1`. The cause was not the driver
or the binary:

```
00:00:21 v5wifid: added ap-mld0 (wiphy 0, type AP)
00:00:21 wifi: wrote /data/v5/run/hostapd-2g.conf (band=2g ... iface=ap-mld0)
00:00:21 wifi: wrote /data/v5/run/hostapd-5g.conf (band=5g ... iface=ap-mld0)
00:00:25 wifi: FAIL hostapd.mlo start; falling back to dual-BSS
```

`start_hostapd()` waits for the wrapper to publish a pidfile. `/data` survives
a reboot, so `hostapd-mld.pid` was still there from the previous boot (pid
1675, long dead): the wait returned at once, `kill -0` failed, and the wrapper
was killed before it could write its own pid. Every boot after the first
failure therefore skipped the MLD path - and nothing said so, because the AP
has no health row.

Fixed in `S20wifi`'s `v5wifi-bringup.sh`: the pidfile is removed before the
wrapper starts, and the control sockets of interfaces this boot did not build
are removed before the verdict line (a killed hostapd leaves them on /data,
and they made a probe read the AP as silent).

**And the open item closed on the same boot.** The first dev.9 boot (2026-11-25
20:44 local) came up as the MLD and a WiFi 7 handset joined it on both links:

```
00:00:29 ap-mld0: AP-ENABLED            # link 0, 2.4 GHz ch6
00:00:30 ap-mld0: AP-ENABLED            # link 1, 5 GHz ch36 160 MHz
00:00:34 ap-mld0: STA 26:80:6a:xx:xx:xx IEEE 802.11: associated (aid 1)
00:00:34 ap-mld0: AP-STA-CONNECTED 26:80:6a:xx:xx:xx auth_alg=open
00:00:34 ... RADIUS: starting accounting session E0EBC85F20BB81C1
00:00:34 ap-mld0: AP-STA-CONNECTED 26:80:6a:xx:xx:xx auth_alg=open
00:00:34 ... RADIUS: starting accounting session C70C47390DE68AA9
00:00:34 ... WPA: pairwise key handshake completed (RSN)
```

Two `AP-STA-CONNECTED` events and two accounting sessions for one MLD address
inside 6 ms, one 4-way handshake, no disconnect between them: the station is on
**both** links. The client is `a WiFi 7 handset (Magic7-class)` (Honor Magic7 Pro), it took
192.168.9.140 from dnsmasq and sent an RS. So "2.4 GHz and 5 GHz at the same
time from one client" is measured, not argued.

What is still not measured: per-link rate and airtime, link steering under load,
and more than one MLD client. `hostapd_cli` and `iw` are absent from the image,
so the per-link station table is not readable on the box; `wifi.mlo` says
which mode the AP is in, `wifi.clients` counts associated stations, and the
`wifi.ap` row turns red if the mode it chose stops beaconing
([health-plane](../archive/reference/health-plane.md)).

## Evidence

- (local workstation capture)
- device runtime: `/run/v5/h5dual.log`, `/run/v5/hostapd-5g.conf`
- `net/mac80211/iface.c` line 399 (`-ENOTUNIQ`), kernel tree
  `/root/lab-kernel/linux-6.18.44`
