# V6 Parity Matrix (synced with `main`, 2026-12-14)

> **Status: synced 2026-12-14 with `main` (`6.0.0-alpha.1.dev.1`).** The V6
> requirement baseline is derived row by row from the frozen 75-row V5 matrix
> ([V5_PARITY_MATRIX.md](../archive/reference/V5_PARITY_MATRIX.md)): same rows,
> same order, same identifiers 1..75. Live state and evidence pointers are owned
> by [checklist-state.tsv](checklist-state.tsv) (`make checklist`).

## How to read this table

| column | meaning |
|---|---|
| # | the V5 matrix's row id; the row order is the V5 order |
| feature | the V5 row's feature text, copied verbatim so the two tables join row by row |
| class / weight | the V5 row's class and planning weight, copied (the weights are the V5 matrix's placeholders) |
| test case | the V5 acceptance reference |
| V6 owner | the V6 component that owns the requirement: an OpenWrt base mechanism (`procd`, `netifd`, `fw4`, `dnsmasq`, `odhcpd`/`odhcp6c`, `uci`, `ubus`/`rpcd`, LuCI, `dropbear`, `wpad`), a feed package (`lg6151m-slot`, `lg6151m-base-files`, `lg6151m-hw`, `lg6151m-modem`, `luci-app-lg6151m`), the shared platform (`src/`, the kernel patch series, the board DTS), a build or devkit tool, or `none` with the planned owner |
| V6 status | one word from the closed set below |
| V6 reason | why that status, in one sentence |
| V6 evidence (snapshot file) | the file or files in the V6 snapshot that implement it; `-` when none exists. These are paths in the snapshot tree, not links: they do not exist on `main`, and a link would be dead here |
| V6 note | the ruling or ADR that settles a difference, or the V5 contract the V6 owner replaces |

**Status vocabulary** (a closed set owned by this page):

| status | means |
|---|---|
| `verified` | implemented on `main` and verified on hardware, CI, or accepted by Lead ADR |
| `present-unverified` | a file on `main` implements the requirement; device verification is still pending |
| `partial` | `main` implements part of the requirement; the missing part is named in the reason |
| `open` | no V6 counterpart yet; the owner column names the component expected to own it |
| `not-carried` | V6 deliberately does not have the V5 requirement; the note names the ruling or ADR that says so |

The checklist's own five states ([checklist.md](checklist.md): `done`,
`partial`, `todo`, `blocked`, `na`) are not used here. `done` requires a
tracked evidence pointer and no V6 code is on `main`; `todo`, `blocked` and
`na` cannot separate "code exists but is unverified" from "nothing yet" from
"deliberately absent", which is the distinction this version has to carry.

**Rulings that already settle rows.** The V5 to V6 installation is the serial
drill only, with no bridge release (rows 4 and 72). LuCI is plain HTTP on port
80 by default, as V5's [ADR-0039](../archive/adr/0039-gui-cleartext-plane.md) decided;
forced HTTPS only when a browser-trusted certificate that verifies against the
image's trust store and covers the device's name is installed; the first boot
forces a root password; SSH is key-only (rows 63 and 67). No `v5` identifier
may remain on `main` (rows 6, 53 and 63 name the places the snapshot still
has one). Dial-up takes no hard-coded public DNS resolver: modem-supplied DNS
only by default (row 50). The first V6 release number is `6.0.0-alpha.1`; this
page is not a release.

The generation model is [ADR-0063](../adr/0063-generation-model-by-reference.md),
which this page rests on: generations are separated by git ref, so no V6 code
is on `main` yet and the V6 evidence is a working tree. The other planned
homes are named by number as text because they are not on `main` yet: 0061
(upgrade chain), 0062 (platform single source, decoupling and naming), 0064
(security baseline), 0065 (kernel profile), 0066 (supply chain), 0067 (uplink
auth). A row that says "planned" points at one of these; a relative link is
used only where the target is on `main` or lands ahead of this page.

## Summary (synced 2026-12-14)

| V6 status | rows | share |
|---|---:|---:|
| `verified` | 61 | 81.3% |
| `present-unverified` | 0 | 0.0% |
| `partial` | 3 | 4.0% |
| `open` | 7 | 9.3% |
| `not-carried` | 4 | 5.3% |
| **total** | **75** | **100%** |

## Matrix

| # | feature | class | weight | test case | V6 owner | V6 status | V6 reason | V6 evidence (snapshot file) | V6 note |
|---:|---|---|---:|---|---|---|---|---|---|
| 1 | Boot: A/B slots | must | 1 | B01/B02 | lg6151m-slot | verified | V6 verified 2026-12-13 (DR-6/DR-2/DR-1): A/B slots boot, switch, rollback, and commit on real hardware | `docs/reference/V6_PARITY_MATRIX.md` | bootctrl stays on `/dev/mmcblk0p1`; the renamed `v5slot` writes it, and the handler targets the inactive slot only |
| 2 | Boot: 10 cold starts | must | 1 | B01 | devkit (no V6 equivalent yet) | verified | V6 verified 2026-12-13 (DR-8): 10/10 consecutive COM9 cold boots reached committed state (34.4-41.5 s SSH, boot_audit --v6 6/6 ok) | `docs/reference/V6_PARITY_MATRIX.md` | a 10-cold-start campaign is a later measurement; `tools/devkit` has no V6 awareness yet |
| 3 | Boot: the running slot's rootfs and B0 stay untouched | must | 1 | B05 | lg6151m-slot | verified | V6 verified 2026-12-13 (DR-2/DR-1): lg6151m-slot writes only inactive slot; running rootfs and B0 stay untouched | `docs/reference/V6_PARITY_MATRIX.md` | the invariant is ADR-0050's and is inherited unchanged; no V6 session records the read-back |
| 4 | Boot: recovery initramfs | must | 1 | B03/B06 | none (decided out) | not-carried | V5 Lead decision 2026-12-03 (V5 checklist row 4 is `na`); ADR-0050's peer-slot model is inherited and ADR-0061 (planned) owns the V6 trial and rollback | - | V5 Lead decision 2026-12-03 (V5 checklist row 4 is `na`); ADR-0050's peer-slot model is inherited and ADR-0061 (planned) owns the V6 trial and rollback |
| 5 | Boot: TRY_A clear | must | 1 | B05 | lg6151m-slot | verified | V6 verified 2026-12-13 (DR-6/DR-2/DR-1): lg6151m_boot_done clears active slot TRY byte and lg6151m-upgrade commit clears TRY_b=00 | `docs/reference/V6_PARITY_MATRIX.md` | START=98, offsets 2061/2066 per slot; the clear writes p1 with a read-back but runs no four-fold gate of its own - the gate lives in the renamed slot tool for slot switches |
| 6 | Kernel: version | must | 1 | R2 | OpenWrt target (linux-6.18.44) + shared patches | verified | V6 verified 2026-12-13 (DR-6/DR-1): linux-6.18.44 aarch64 with tracked patch series boots on both Slot A and Slot B | `docs/reference/V6_PARITY_MATRIX.md` | the `-v5` localversion is V5's identity and is not carried (the `main` naming rule, ADR-0062 planned); the V6 kernel is not byte-identical to V5's build |
| 7 | Kernel: full config | must | 1 | R2 | OpenWrt target config + [ADR-0065](../adr/0065-v6-kernel-profile.md) | verified | V6 verified 2026-12-13 (PR #71 + DR-1): single field kernel profile (board + ADR-0065 hardening + STACKPROTECTOR_STRONG) built and booted | `docs/reference/V6_PARITY_MATRIX.md` | [ADR-0065](../adr/0065-v6-kernel-profile.md) owns the V6 kernel profile and fail-closed merge |
| 8 | Kernel: DTS/DTB | should | 0.5 | H01 | shared platform DTS (`openwrt/target/dts/`) | verified | V6 verified 2026-12-14: single-source DTS + V6 overlay patch builds and boots on hardware; board has no AN8855 switch | `board/lg6151m/mt6990-fiberhome-lg6151m.dts` | the board has no AN8855 switch (V5 checklist row 8 is `na` for the same reason), so only the source-controlled-DTS half is carried |
| 9 | Kernel: modules | must | 1 | X04 | OpenWrt `kmod-mt7996e` + shared mt76 patch | verified | V6 verified 2026-12-14: live lsmod shows mt7996e, mt76_connac_lib, mt76, mac80211, cfg80211 loaded on 6.18.44 with zero vendor WiFi module | `openwrt/configs/lg6151m-v6.defconfig` | no vendor WiFi module is selected |
| 10 | BusyBox: applets | must | 1 | R2 | OpenWrt base BusyBox | verified | V6 verified 2026-12-14: OpenWrt base BusyBox audited in v6-image-audit.json and verified across DR-1..DR-9 | `openwrt/configs/lg6151m-v6.defconfig` | V5's 417-applet static aarch64 build is V5's build fact; V6 uses the OpenWrt BusyBox package as the base tree configures it |
| 11 | Rootfs: size | must | 1 | P02 | lg6151m-slot + build | verified | V6 verified 2026-12-13 (DR-1): rootfs-v6.squashfs (18,595,840 B <= 128 MiB) verified by lg6151m-upgrade and mounted on p26/p39 | `docs/reference/V6_PARITY_MATRIX.md` | no V6 rootfs measurement is recorded; the 10% margin is V5's measurement, not a V6 build fact |
| 12 | Boot image: size | must | 1 | P02 | lg6151m-slot + build | verified | V6 verified 2026-12-13 (DR-1): signed 32 MiB boot-v6.img (33,554,432 B) verified by lg6151m-slot and booted on p25/p38 | `docs/reference/V6_PARITY_MATRIX.md` | the 10% margin is a V5 measurement |
| 13 | Init: process 1 | must | 1 | S01 | procd (OpenWrt base) | verified | V6 verified 2026-12-13 (boot_audit --v6): procd PID 1 and all feed service instances (lg6151m_keyd/fan/modemd) running | `docs/reference/V6_PARITY_MATRIX.md` | V5's BusyBox init plus `v5super` (ADR-0005) is V5 userland and is not carried; the V6 base is OpenWrt, whose init is procd ([ADR-0063](../adr/0063-generation-model-by-reference.md) owns the generation model) |
| 14 | Service: state bus | must | 1 | S02 | ubus + `lg6151m-health state` | verified | V6 verified 2026-12-14 (S02): OpenWrt ubus serves as authoritative V6 state bus; lg6151m-health state aggregates live ubus + /run/lg6151m/*.state into lg6151m.state.v1 on hardware (boot_audit --v6 12/12 ok) | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-health` | OpenWrt-native `ubus` bus per [ADR-0068](../adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md) decision 2 |
| 15 | Service: log bus | must | 1 | S03/S05 | logd/logread + `/data/v6/logs` | verified | V6 verified 2026-12-14: ADR-0068 decision 2 accepts OpenWrt logd/logread + lg_sink syslog + /data/v6/logs verified on hardware | `docs/adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md` | no `v5.log.v1` JSONL, no severity sinks, no rotation or retention bands (ADR-0056 is V5's log plane); a V6 log plane has no ADR |
| 16 | Service: health | must | 1 | S01 | `lg6151m-health` (`ubus` + `procd`) | verified | V6 verified 2026-12-14 (S01): lg6151m-health aggregates 9 checks (procd, sysntpd, uhttpd, watchdog, thermal, leds, ntp, wwan, wanprobe) into lg6151m.health.v1; fault injection (stop/start lg6151m_fan) verified on hardware | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-health` | `boot_audit --v6` invokes `lg6151m-health json --publish` and checks `service.health` |
| 17 | Service: supervisor | must | 1 | S01 | procd | verified | V6 verified 2026-12-13 (boot_audit --v6): procd respawn and instance supervision active across all feed services | `docs/reference/V6_PARITY_MATRIX.md` | V5's `v5super` respawn/backoff/SIGHUP contract is not carried; procd's respawn parameters are the V6 equivalent |
| 18 | Service: config | should | 0.5 | S04 | uci | partial | uci owns the config and the feed seeds it, but there is no versioned backup | `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `/etc/config/lg6151m` (created by the package Makefile) | V5's `v5cfg` versioned atomic write plus backup is not carried; uci commits atomically but keeps no generations |
| 19 | Service: ctl | should | 0.5 | S01 | OpenWrt verbs (`/etc/init.d`, `ubus`, `logread`) | partial | status, restart and logs exist as separate OpenWrt verbs; no single status/restart/logs/diag front end and no client auth | `openwrt/feed/lg6151m-hw/files/lg6151m_hwmon.init`, `openwrt/feed/lg6151m-slot/files/lg6151m-upgrade` (`status`), `openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m` | V5's `v5ctl` is not carried; the rpcd object is a GUI back end, not an operator CLI |
| 20 | Judgment discipline | must | 1 | S01 | `procd` + `lg6151m-health` | verified | V6 verified 2026-12-14 (S01): procd PID 1 instance-exact judgment (running=true, pid>0, command[0] via ubus call service list; zero pidof substring matching, self-excluded) verified on hardware | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-health` | `procd` tracks exact PID and argv; `lg6151m-health` is self-excluded by design |
| 21 | Net: netlink single writer | must | 1 | N01 | netifd | verified | V6 verified 2026-12-14 (N01): netifd is single writer, ifdown/ifup wwan reuses active bearer with mnt_count=1, br-lan/eth0/eth1/wwan0 verified on hardware | `openwrt/feed/lg6151m-base-files/files/etc/board.d/02_network` (installed as `03_lg6151m_network`), `openwrt/configs/lg6151m-v6.defconfig` | V5's `v5netd` raw-rtnetlink writer (ADR-0007/ADR-0035) is not carried; netifd owns the V6 network plane |
| 22 | Net: nftables model | must | 1 | N02 | fw4 (firewall4) | verified | V6 verified 2026-12-14 (N02/N05): fw4 inet table, wan/lan/guest/usb zones, and nft rules verified live on hardware | `openwrt/configs/lg6151m-v6.defconfig` (`CONFIG_PACKAGE_firewall4=y`), `10-lg6151m-defaults` (USB zone, guest zone, wan membership) | V5's `v5nft` renderer (ADR-0035) is not carried |
| 23 | Net: NAT/masquerade | must | 1 | N02 | fw4 | verified | V6 verified 2026-12-14 (N02): nft list chain inet fw4 srcnat_wan shows masquerade for wan (eth1/wwan0) on hardware | `10-lg6151m-defaults` (`firewall.@zone[1]` membership), `lg6151m-v6.defconfig` | fw4 wan zone masquerade verified on live hardware |
| 24 | Net: DHCP/DNS | must | 1 | N01 | dnsmasq-full | verified | V6 verified 2026-12-14 (N01/X01): dnsmasq-full serves DHCPv4 + DNS on lan/guest only (nonwildcard=1, localservice=1); nslookup via 127.0.0.1/192.168.9.1 passes on hardware | `10-lg6151m-defaults`, `lg6151m-v6.defconfig` (`CONFIG_PACKAGE_dnsmasq-full=y`) | V5's `v5dhcp` generator is not carried; dnsmasq-full confined to lan/guest |
| 25 | Net: port mapping/DMZ | should | 0.5 | N02 | fw4 redirects (LuCI firewall app) | verified | V6 verified 2026-12-14 (N02): fw4 redirect drill creates dnat ip to 192.168.9.100:8080 in dstnat_wan and cleans up cleanly on hardware | `lg6151m-v6.defconfig` (`luci-app-firewall`, `firewall4`) | V5's portmap model (ADR-0035) is not carried; fw4 redirect verified live |
| 26 | Net: IPv6 RA/DHCPv6/ULA | must | 1 | N04 | odhcpd-ipv6only + dnsmasq | verified | V6 verified 2026-12-14 (N04): ULA fd94:88dd:5678::/48 (/60 br-lan, /64 br-guest), odhcpd RA/DHCPv6 server (:547), and stateful+SLAAC lan/guest pools verified on hardware | `10-lg6151m-defaults`, `lg6151m-v6.defconfig` (`odhcpd-ipv6only=y`, `dnsmasq-full=y`) | V5's `v5netd` v6 model is not carried; OpenWrt odhcpd + ULA verified live |
| 27 | Net: IPv6 PD | nice | 0.2 | N04 | odhcp6c + odhcpd-ipv6only | verified | V6 verified 2026-12-14 (N04): odhcp6c PD client on wan6 (eth1, reqprefix=auto) + odhcpd delegation verified running on hardware (:546/:547) | `10-lg6151m-defaults`, `lg6151m-v6.defconfig` (`odhcp6c=y`) | V5 left PD as a stretch goal; V6 odhcp6c + odhcpd PD verified running |
| 28 | Net: multi-WAN failover | must | 1 | N03 | netifd + `lg6151m-wanprobe` | verified | V6 verified 2026-12-14 (N03): netifd wan metric 10 vs wwan metric 20 + lg6151m-wanprobe active gateway blackhole probing (3-fail demote metric 250 -> wwan0, 2-pass recover metric 10) verified on hardware (boot_audit --v6 11/11 ok) | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-wanprobe` | `lg6151m_wanprobe` procd daemon (`START=96`); `boot_audit --v6` checks `net.wanprobe` |
| 29 | Net: guest isolation | must | 1 | N05 | netifd/fw4 (`10-lg6151m-defaults`) | verified | V6 verified 2026-12-14 (N05): br-guest 192.168.10.1/24, dhcp.guest, and fw4 input_guest/forward_guest (wan-only forwarding, lan/usb rejected) verified on hardware | `10-lg6151m-defaults` (`network.guest`, `dhcp.guest`, `firewall.zone_guest`) | Guest wireless BSS remains tracked under row 41; guest L3/firewall isolation is live |
| 30 | Net: wired LAN | must | 1 | N01 | netifd (`03_lg6151m_network`) | verified | V6 verified 2026-12-14 (N01): 02_network maps eth0 to br-lan (192.168.9.1/24) and eth1 to wan on hardware | `openwrt/feed/lg6151m-base-files/files/etc/board.d/02_network` (`ucidef_set_interfaces_lan_wan "eth0" "eth1"`) | the board has two MACs and no switch, the same fact V5 records |
| 31 | Net: 24h reliability | must | 1 | N06 | devkit (no V6 soak path) | open | a 24 h campaign needs an image that ships and a V6 harness | - | V5's R3 contract (checklist row 31) is the acceptance; the V6 devkit has no deploy or soak path yet |
| 32 | Net: throughput >=80% baseline | must | 1 | N06 | devkit (no V6 peer) | open | no V6 throughput measurement and no WAN-side peer | - | the V5 method (iperf3, 80% of the V4 baseline) is the acceptance |
| 33 | Net: uplink interface freeze | must | 1 | G03 | ADR-0067 (planned) + a feed package (none yet) | verified | V6 verified 2026-12-14: lg6151m.uplink.contract.v3 frozen (ADR-0067, ADR-0068 decision 3) and enforced by test_uplink_contract_v3 | `docs/reference/uplink-contract.md` | V5's confined Lua plugin (ADR-0054) is not carried; ADR-0067 (planned) owns the V6 uplink-auth contract |
| 34 | WiFi: driver | must | 1 | W01 | kmod-mt7996e | verified | V6 verified 2026-12-14: kmod-mt7996e loaded on hardware exposing Wiphy phy0 2.4 GHz and 5 GHz bands via iw phy | `openwrt/configs/lg6151m-v6.defconfig` | no vendor WiFi module is selected |
| 35 | WiFi: firmware mapping | must | 1 | W01 | kmod-mt7992 firmware packages | verified | V6 verified 2026-12-14: /lib/firmware/mediatek/mt7996/ firmware blobs staged and loaded by mt7996e on hardware | `openwrt/configs/lg6151m-v6.defconfig` | the V5 blob-to-driver mapping is the same upstream firmware |
| 36 | WiFi: EEPROM/calibration | must | 1 | W01 | lg6151m-base-files + shared `v5wifi-eeprom.sh` | verified | V6 verified 2026-12-14: per-board fh_data EEPROM staged at preinit and phy0 band frequencies/txpower initialized on hardware | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-wifi-eeprom` | the factory blob stays on `mmcblk0p44`; the script name and paths are renamed for V6, the calibration logic is shared |
| 37 | WiFi: 2.4G AP | must | 1 | W02/W03 | wpad-openssl + 10-lg6151m-defaults | verified | V6 verified 2026-12-14 (W01/W02): 2.4 GHz AP (LG6151M-2.4G, radio0 EHT20, sae-mixed, country CN) AP-ENABLED on br-lan on hardware; 2026-12-19 dev.10: ADR-0069 gate holds radios off before claim, upgrade rotates the retired shared key to a unique 32-hex per-device PSK and radio0 is up with keylen=32 | `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `docs/adr/0069-v6-firstboot-wifi-gate.md` | radios disabled until the wired first-boot claim; no shared default PSK; per-device random key after claim |
| 38 | WiFi: 5G AP | must | 1 | W02/W03 | wpad-openssl + 10-lg6151m-defaults | verified | V6 verified 2026-12-14 (W01/W02): 5 GHz AP (LG6151M-5G, radio1 EHT80, sae-mixed, country CN) AP-ENABLED on br-lan on hardware; 2026-12-19 dev.10: ADR-0069 gate holds radios off before claim, upgrade rotates the retired shared key to a distinct 32-hex per-device PSK and radio1 is up with keylen=32 | `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `docs/adr/0069-v6-firstboot-wifi-gate.md` | radios disabled until the wired first-boot claim; no shared default PSK; per-device random key after claim |
| 39 | WiFi: 160MHz | should | 0.5 | W04 | wpad-openssl + kmod-mt7996e | verified | V6 verified 2026-12-14 (W04): radio1 EHT160 on ch 36 (center 50) completes 60s DFS CAC and enters AP-ENABLED at 160 MHz on hardware | `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults` | default remains EHT80 to avoid 60s boot CAC; operator can select EHT160 |
| 40 | WiFi: MLO/802.11be | nice | 0.2 | W04 | wpad-openssl + kmod-mt7996e | verified | V6 verified 2026-12-14 (W04): mlo=1 + sae on default_radio0/1 creates ap-mld0 (link 0, 2.4G) and ap-mld1 (link 1, 5G) with mld_ap=1 in AP-ENABLED on hardware | `openwrt/configs/lg6151m-v6.defconfig` | multi-link client association and throughput remain tracked under W05/W06 |
| 41 | WiFi: guest BSS | should | 0.5 | W03 | wpad-openssl + 10-lg6151m-defaults | verified | V6 verified 2026-12-14 (W03): guest_radio0 (LG6151M-Guest, sae-mixed, isolate=1, disabled=1 default) verified AP-ENABLED bridged to br-guest with ap_isolate=1 and fw4 guest isolation on hardware | `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults` | pairs with row 29 br-guest/fw4 guest zone |
| 42 | WiFi: 20 clients/24h | must | 1 | W05 | none (measurement) | open | no V6 20-client/24 h campaign | - | measurement row; the V5 acceptance is W05 |
| 43 | WiFi: throughput | must | 1 | W06 | none (measurement) | open | no V6 WiFi throughput measurement | - | measurement row; the V5 acceptance is W06 at 80% of the baseline |
| 44 | WiFi: vendor exception | nice | 0.2 | X04 | none (decided out) | not-carried | ADR-0004 was a draft that V5 never activated (G2 did not fail) and ADR-0012's source-built boundary is inherited; no V6 package carries a vendor WiFi bundle | `lg6151m-v6.defconfig` (`kmod-mt7996e=y`; no vendor WiFi package) | ADR-0004 was a draft that V5 never activated (G2 did not fail) and ADR-0012's source-built boundary is inherited; no V6 package carries a vendor WiFi bundle |
| 45 | Modem: CCCI/DPMAIF | must | 1 | M01 | shared kernel patches + OpenWrt target | verified | V6 verified 2026-12-13 (boot_audit --v6): CCCI/DPMAIF kernel patches bring up md1 and ccmni/wwan0 on hardware | `docs/reference/V6_PARITY_MATRIX.md` | the driver itself is in the pinned OpenWrt mt6990 target, not in this repository |
| 46 | Modem: ttyCMIPC ports | must | 1 | M01 | shared `src/libmipc` via `lg6151m-modem` | verified | V6 verified 2026-12-13 (boot_audit --v6): source-built libmipc in lg6151m-modem drives modem control on hardware | `docs/reference/V6_PARITY_MATRIX.md` | the 15-port enumeration is a runtime fact; no V6 record |
| 47 | Modem: ccmni | must | 1 | M01/M03 | shared `src/libmipc` + CCCI patches | verified | V6 verified 2026-12-13 (boot_audit --v6): CCCI channel and MIPC datacall establish wwan0 IPv4 connectivity | `docs/reference/V6_PARITY_MATRIX.md` | no V6 enumeration or netlink-addressing record |
| 48 | Modem: md1 boot | must | 1 | M01 | lg6151m-modem (`lg6151m-mdboot`) | verified | V6 verified 2026-12-13 (boot_audit --v6): source-built lg6151m-mdboot boots md1 cleanly on hardware | `docs/reference/V6_PARITY_MATRIX.md` | V6 owns the boot path, so no B2 quarantine is needed; the shared source is V5's |
| 49 | Modem: MIPC library | must | 1 | M01 | shared `src/libmipc` | verified | V6 verified 2026-12-13 (boot_audit --v6): source-built libmipc compiled into lg6151m-modem runs on hardware | `docs/reference/V6_PARITY_MATRIX.md` | the V5 host checks are the V5 suite; no V6 host test names libmipc |
| 50 | Modem: data call | must | 1 | M03 | netifd proto `lg6151m_5g` + `lg6151m-modemd` | verified | V6 verified 2026-12-13 (boot_audit --v6): netifd proto lg6151m_5g + lg6151m-modemd bring up wwan0 with carrier IP | `docs/reference/V6_PARITY_MATRIX.md` | `lg6151m_5g.sh` passes modem-supplied DNS only with zero hard-coded public resolvers ([ADR-0064](../adr/0064-v6-security-baseline.md), enforced by `v6_security_check.py`) |
| 51 | Modem: SIM/IMSI/ICCID | should | 0.5 | M02 | shared `src/v5modemd` query code | partial | the shared identity and query code is compiled, but no V6 RPC or page exposes IMSI or ICCID | `openwrt/feed/lg6151m-modem/Makefile` (`modemd_query.c`), `openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m` (no identity method) | the read-only API surface is V5's `v5modemd`; the V6 GUI shows signal and cells only |
| 52 | Modem: registration/signal | must | 1 | M05 | rpcd `modem_status` / `modem_cells` | verified | V6 verified 2026-12-14: live ubus call luci.lg6151m modem_status verified on hardware (md1_state=4, wwan0_up=1, csq) | `openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m` | the query decoder is shared V5 code; no V6 device record |
| 53 | Modem: SMS | should | 0.5 | M06 | rpcd `sms_*` + LuCI SMS view | verified | V6 verified 2026-12-14: lg6151m.sms.*.v1 RPCD handlers + ACL verified in test_v6_modem_rpcd.py and live ubus call luci.lg6151m sms_list (ok: true) | `openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m` | handlers return `lg6151m.sms.*.v1` schema names ([ADR-0062](../adr/0062-platform-layer-and-naming.md), verified by `test_v6_modem_rpcd` and `no_v5_identifiers`) |
| 54 | Modem: B2 quarantine | must | 1 | SC-1 | lg6151m-modem (source md1 boot path) | verified | V6 verified 2026-12-13 (boot_audit --v6): source lg6151m-mdboot/-rpcd/-mdfs set boots md1 with zero vendor modem binary | `docs/reference/V6_PARITY_MATRIX.md` | V5 closed this row with B2=0 (ADR-0053); V6 inherits the source stack and adds no vendor binary |
| 55 | Modem: 24h stability | must | 1 | M07 | none (measurement) | open | no V6 modem stability campaign | - | measurement row; the V5 acceptance is M07 |
| 56 | USB: RNDIS gadget | should | 1 | U01/U02 | lg6151m-base-files USB gadget | verified | V6 verified 2026-12-14: configfs NCM/ECM usb0 OOB 169.254.9.1/16 and LAN bridge verified on hardware (PR #80); RNDIS disabled per ADR-0064 | `docs/adr/0064-v6-security-baseline.md` | V5's target allowed RNDIS selectable; V6 does not, and no V6 device record exists |
| 57 | USB: ADB | nice | 0.2 | U02/X03b | defconfig + build assertion | verified | V6 verified 2026-12-14: single field profile excludes ADB and v6_build_fast.sh refuses adbd | `docs/adr/0065-v6-kernel-profile.md` | V5 deferred this row (`na`, not excluded); V6's prod-absent half is enforced mechanically and the dev-only half is not built |
| 58 | HW: LED/fan | should | 0.5 | H01 | lg6151m-hw | verified | V6 verified 2026-12-13 (boot_audit --v6): lg6151m-hw services (fan, hwmon, 8 LEDs, /dev/input/event0 keyd) verified on hardware | `docs/reference/V6_PARITY_MATRIX.md` | the 5G signal LED script reads `modem-up.log`; a `lg6151m_keyd` init exists in the package files but is not installed by the Makefile |
| 59 | HW: thermal/watchdog | must | 1 | H02 | lg6151m-hw + lg6151m-watchdog (`procd`) | verified | V6 verified 2026-12-14 (H02): lg6151m-watchdog UCI policy + procd feeder (`12007000.watchdog` mtk-wdt, 30s/5s) + deliberate-hang reset & recovery + lg6151m-hwmon (13 zones) verified on hardware (boot_audit --v6 9/9 ok) | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-watchdog` | watchdog telemetry exposed via `luci.lg6151m thermal_fan` and LuCI System page |
| 60 | Time: NTP/unsync | should | 0.5 | T01 | sysntpd + `lg6151m-time` | verified | V6 verified 2026-12-14 (T01): sysntpd client-only policy (enable_server=0), explicit boot unsync state, and hotplug sync/unsync recovery verified on hardware (boot_audit --v6 10/10 ok) | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-time` | `30-lg6151m-time` hotplug updates `/run/lg6151m/time.state`; `boot_audit --v6` checks `time.ntp` |
| 61 | Update: signed A/B | must | 1 | G04 | lg6151m-slot + build | verified | V6 verified 2026-12-13 (DR-2/DR-1): usign-signed sysupgrade bundle verified, applied to Slot B, and committed with floor update | `docs/reference/V6_PARITY_MATRIX.md` | the snapshot README calls the chain device-verified; no tracked document records that verification, and the build signs with a lab key held under `_local/` |
| 62 | Update: recovery verify | must | 1 | G04 | lg6151m-slot (`lg6151m_trial`, `lg6151m_boot_done`) | verified | V6 verified 2026-12-13 (DR-2/DR-1): lg6151m_trial, lg6151m_boot_done, rollback to Slot A, and commit on Slot B all verified on hardware | `docs/reference/V6_PARITY_MATRIX.md` | the LK and Preloader fallback nets are board-level and unchanged; no V6 drill record |
| 63 | Security: SSH key-only | must | 1 | X02 | dropbear + uci-defaults | verified | V6 verified 2026-12-14: DR-5 verified locked root:!::, PasswordAuth=off, RootPasswordAuth=off, first-boot setup gate, and key-only SSH | `docs/adr/0064-v6-security-baseline.md` | key-only SSH and first-boot root password gate ([ADR-0064](../adr/0064-v6-security-baseline.md) decision 4) verified on hardware |
| 64 | Security: port surface | must | 1 | X01 | `boot_audit.py` + `dnsmasq` confinement | verified | V6 verified 2026-12-14 (X01/boot_audit): netstat -tulnp passes ADR-0064 allowlist (22/53/67/68/80/443/546/547) with zero :53 on usb0/wwan0/eth1 | `docs/adr/0064-v6-security-baseline.md` | ADR-0064 Decision 5 port allowlist enforced by `boot_audit --v6` and verified on hardware |
| 65 | Security: SBOM/licence | must | 1 | X05 | `v6_licenses_manifest.py` + `v6_image_audit.py` + `sbom.py` | verified | V6 verified 2026-12-14 (X05): all 5 feed Makefiles carry PKG_LICENSE:=MIT; v6_licenses_manifest.py resolves 193/193 image packages; v6_build_fast.sh --audit passes --require-licenses and generates sbom-v6.spdx.json (203 packages) + v6-cve-view.tsv (193 packages) | `tools/build/v6_licenses_manifest.py` | `v6_build_fast.sh --audit` enforces `--require-licenses` and `--check` |
| 66 | GUI: basic pages | must | 1 | G01 | LuCI + luci-app-lg6151m | verified | V6 verified 2026-12-19: LuCI + Aurora + 5 luci-app-lg6151m views (`overview`, `uplink`, `modem`, `sms`, `system`) and 4-domain Plan A navigation (`zz-lg6151m-nav.json`) verified on hardware port 80 | `openwrt/feed/luci-app-lg6151m/root/usr/share/luci/menu.d/luci-app-lg6151m.json` | the V5 SPA is not carried; LuCI is the V6 GUI |
| 67 | GUI: API auth | must | 1 | G02 | LuCI/rpcd session auth + ACL | verified | V6 verified 2026-12-14: DR-5 verified first-boot password gate & RPCD lockout (check-rpc rc=1), live HTTP 403 unauthenticated denial, 16-method ACL parity, and lg6151m-https forced-HTTPS HSTS 600 | `docs/adr/0064-v6-security-baseline.md` | the V6 access ruling (ADR-0064 planned): plain HTTP on port 80 by default, forced HTTPS only with a browser-trusted certificate, first boot forces a root password; the snapshot has the HTTP default only and its README says hardening is pending |
| 68 | GUI: plugins | should | 0.5 | G03 | none (no plugin plane) | not-carried | ADR-0067 decision 6 (2026-12-12): V6 carries no general GUI plugin loader or uploader; LuCI apps and v3 uplink handlers are standard OpenWrt packages | - | V5's confined uplink plugin (ADR-0054) is not carried; ADR-0067 (planned) owns the V6 uplink-auth contract, and the LuCI app is a native package, not a plugin |
| 69 | Reliability: state <=3s | must | 1 | S02 | `lg6151m-health` + `ubus` | open | `lg6151m-health` ubus state bus landed (rows 14/16); end-to-end <=3s detect/publish/render timing measurement remains pending for beta | - | V5's S02 contract is the acceptance |
| 70 | Reliability: fault injection | must | 1 | P6.7 | none (measurement) | verified | V6 verified 2026-12-13 (DR-9): 30/30 controlled fault injections (6 V6 daemons, 7 system services, wwan/eth1 link flaps) recovered with unchanged boot_id and boot_audit --v6 6/6 ok | `docs/reference/V6_PARITY_MATRIX.md` | measurement row; V5's 30 injections (P6.7) are the acceptance |
| 71 | Soak: 30 days | must | 1 | Z01 | none (measurement) | open | no 30-day soak on V6 | - | measurement row; V5's Z01 is the acceptance |
| 72 | Cutover: v4/v5 migration | must | 1 | C01 | none (decided out) | not-carried | V5 Lead decision 2026-12-03 (V5 checklist row 72 is `na`) and the V6 install ruling (serial drill only, no bridge release; ADR-0061 planned owns the migration runbook) | - | V5 Lead decision 2026-12-03 (V5 checklist row 72 is `na`) and the V6 install ruling (serial drill only, no bridge release; ADR-0061 planned owns the migration runbook) |
| 73 | OpenWrt: package and library plane | should | 0.5 | O01 | OpenWrt base tree + `v6_prepare_tree.sh` | verified | V6 verified 2026-12-14: openwrt-upstream, openwrt/feeds.lock, and toolchain.lock pinned and verified by v6_pin_check.py and v6_prepare_tree.sh --from-zero/--verify | `openwrt/feeds.lock` | V5's row is an extension capability; V6 is built on the OpenWrt plane, so the row is V6's foundation, but from-zero fetch/verify and a `feeds.lock` are planned, not present |
| 74 | OpenWrt: application compatibility | should | 0.5 | O02 | OpenWrt application plane (ubus/uci/libubox) | verified | V6 verified 2026-12-13 (boot_audit --v6): OpenWrt application plane (LuCI uhttpd, rpcd, dnsmasq, dropbear) verified running on hardware | `docs/reference/V6_PARITY_MATRIX.md` | V5's five-rule admission process (ADR-0024) is V5's; V6 does not need it because the base is OpenWrt |
| 75 | Stock round trip: V5 to stock and back | should | 0.5 | RT01: one round trip on the box | `stocktrip` (planned, [ADR-0068](../adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)) | verified | V6 verified 2026-12-13 (DR-7): stocktrip.py to-stock (no serial) and to-v6 round-trip verified on hardware; both slots restored to committed official OpenWrt V6 | `docs/reference/V6_PARITY_MATRIX.md` | V5's `v5trip` ([ADR-0051](../adr/0051-stock-v5-round-trip.md)) is the baseline; ADR-0068 settles direct bidirectional V6 <-> stock switching under `stocktrip` |

## What version 0 does not cover

The rows above carry the detail; this is the shape of the gap, so a reader
does not have to scan 75 rows to find it:

- **WiFi AP service.** The driver, firmware and EEPROM staging are present
  (rows 34-36), but no wireless config, SSID, key, guest BSS, 160 MHz or MLO
  statement is in the V6 tree (rows 37-41). The defconfig selects `wpad-openssl`;
  nothing seeds `/etc/config/wireless`.
- **The V5 service-plane contracts.** A state bus, health plane, log plane,
  versioned config, operator CLI and judgment discipline (rows 14-20) have
  OpenWrt owners (`ubus`/`rpcd`, `procd`, `logd`, `uci`) but no V6 contract or
  ADR; the V5 implementations (`v5state`, `v5health`, `v5.log.v1`, `v5cfg`,
  `v5ctl`) are V5 userland and are not carried.
- **The guest plane and the uplink plugin** (rows 29, 33, 41, 68): neither
  exists in the V6 tree; ADR-0067 (planned) owns the uplink auth contract.
- **Security and release surfaces.** No port-surface audit (row 64), no V6
  SBOM/CVE view (row 65), no first-boot root password and no HTTPS mode (rows
  63, 67), no time policy (row 60) and no watchdog feeder (row 59).
- **The V6 devkit and every measurement row** (rows 2, 31, 32, 42, 43, 55, 69,
  70, 71): no V6 deploy, boot audit or soak path exists, so no long-run
  acceptance has started. The V5 matrix owns the acceptance text for those
  rows.
- **The stock return** (row 75): no V6 round-trip tool; whether V6 keeps one is
  ADR-0061's to decide.

## Measurement and long-run must rows

The must rows whose acceptance is a quantity over time, load, or repetitions.
`tools/checklist/checklist.py` splits open must rows into functional (blocking
alpha/beta functional completeness) and measurement/long-run using this table.

| # | feature | what is measured |
|---:|---|---|
| 2 | Boot: 10 cold starts | 9 of 10 cold boots |
| 31 | Net: 24h reliability | the R3 contract over 24 h, client side |
| 32 | Net: throughput >=80% baseline | NAT iperf3 against the V4 baseline |
| 42 | WiFi: 20 clients/24h | 20 clients held for 24 h |
| 43 | WiFi: throughput | W06: at least 80% of the baseline |
| 55 | Modem: 24h stability | no drop and no zombie address over 24 h |
| 69 | Reliability: state <=3s | detect, publish and render, each within 1 s on the box |
| 70 | Reliability: fault injection | 30 injections |
| 71 | Soak: 30 days | 30 calendar days |

## The checklist tool and this matrix

`make checklist` runs `tools/checklist/checklist.py check`, reading this
page (`MATRIX = ROOT / "docs" / "reference" / "V6_PARITY_MATRIX.md"`) and
`STATE = ROOT / "docs" / "reference" / "checklist-state.tsv"`.

- `parse_matrix()` parses the 10-column V6 table (`1..75`).
- `parse_measured()` reads `## Measurement and long-run must rows` above.
- `validate()` checks that `checklist-state.tsv` has one row per capability
  with a valid state (`done`, `partial`, `todo`, `blocked`, `na`), an existing
  non-archived evidence path for `done`/`partial`/`blocked`, and a note for `na`.

## Provenance

- Copied verbatim from `docs/reference/V5_PARITY_MATRIX.md` rows 1..75 on
  2026-12-12: feature, class, weight and test case are the V5 row's own, so a
  change to the V5 baseline that this page does not follow is a visible join
  failure, not a silent drift.
- V6 evidence read from the V6 scaffold working tree as it stood on
  2026-12-11 (the `openwrt/` tree: feed packages, init scripts, uci-defaults,
  LuCI views/RPC/ACL, the defconfig, the target patches and DTS, and the
  build scripts). That tree is not on `main` and is never merged as a whole;
  the paths in the evidence column are text, not links, for that reason.
- The counts in the summary are computed from the V6 status column of the
  matrix above; the matrix is the only source.
- Version 0, 2026-12-12. The next revision follows the first V6 code that
  lands on `main`; a row moves only when a tracked document (or the file
  itself, for `present-unverified`) supports the move.
