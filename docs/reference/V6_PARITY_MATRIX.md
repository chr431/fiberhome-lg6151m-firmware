# V6 Parity Matrix (version 0, derived from the V5 baseline)

> **Status: version 0, written before V6 code lands on `main`.** The V6
> requirement baseline is derived row by row from the frozen 75-row V5 matrix
> ([V5_PARITY_MATRIX.md](V5_PARITY_MATRIX.md)): same rows, same order, same
> identifiers 1..75, so the two tables can be read side by side. Version 0
> records what the V6 tree holds today, read from the V6 scaffold working
> tree as it stood on 2026-12-11 (not on `main`). No V6 code is on `main`,
> so this page is a map of what the V6 work has to land and of what the
> snapshot already carries - never a claim about what the device runs.

> **What a status may claim.** A V6 row says `present-unverified` only when a
> file in the snapshot implements the requirement; it never means the
> capability was verified on a device. No tracked document records a V6
> device verification, so no row is verified. The snapshot's own README and
> `COMPATIBILITY.md` claims (a device-verified update chain, WPA3-SAE, EHT)
> are treated as claims to verify, not as evidence.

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
| `present-unverified` | a file in the V6 snapshot implements the requirement; no tracked document records a device verification |
| `partial` | the V6 snapshot implements part of the requirement; the missing part is named in the reason |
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

## Summary (version 0)

| V6 status | rows | share |
|---|---:|---:|
| `present-unverified` | 34 | 45.3% |
| `partial` | 14 | 18.7% |
| `open` | 24 | 32.0% |
| `not-carried` | 3 | 4.0% |
| **total** | **75** | **100%** |

48 rows have some V6 counterpart in the snapshot (34 present, 14 partial); 24
are open and 3 are deliberately not carried. The counts are computed from the
V6 status column of the table below and the table is the only source: 34 + 14
+ 24 + 3 = 75.

## Matrix

| # | feature | class | weight | test case | V6 owner | V6 status | V6 reason | V6 evidence (snapshot file) | V6 note |
|---:|---|---|---:|---|---|---|---|---|---|
| 1 | Boot: A/B slots | must | 1 | B01/B02 | lg6151m-slot | present-unverified | the A/B handler, the TRY clear and the sysupgrade hooks exist in the feed | `openwrt/feed/lg6151m-slot/files/lg6151m-upgrade`, `lg6151m_boot_done.init`, `openwrt/target/base-files/lib/upgrade/platform.sh` | bootctrl stays on `/dev/mmcblk0p1`; the renamed `v5slot` writes it, and the handler targets the inactive slot only |
| 2 | Boot: 10 cold starts | must | 1 | B01 | devkit (no V6 equivalent yet) | open | no V6 image boots from tracked code and no cold-start campaign is recorded | - | a 10-cold-start campaign is a later measurement; `tools/devkit` has no V6 awareness yet |
| 3 | Boot: the running slot's rootfs and B0 stay untouched | must | 1 | B05 | lg6151m-slot | present-unverified | the upgrade path writes only the inactive slot and never the running rootfs or B0 | `openwrt/feed/lg6151m-slot/files/lg6151m-upgrade` (target slot from `/proc/cmdline`) | the invariant is ADR-0050's and is inherited unchanged; no V6 session records the read-back |
| 4 | Boot: recovery initramfs | must | 1 | B03/B06 | none (decided out) | not-carried | V6 does not build a recovery initramfs either: recovery is the peer slot | - | V5 Lead decision 2026-12-03 (V5 checklist row 4 is `na`); ADR-0050's peer-slot model is inherited and ADR-0061 (planned) owns the V6 trial and rollback |
| 5 | Boot: TRY_A clear | must | 1 | B05 | lg6151m-slot | present-unverified | `lg6151m_boot_done` clears the active slot's TRY byte at late init and reads it back | `openwrt/feed/lg6151m-slot/files/lg6151m_boot_done.init` | START=98, offsets 2061/2066 per slot; the clear writes p1 with a read-back but runs no four-fold gate of its own - the gate lives in the renamed slot tool for slot switches |
| 6 | Kernel: version | must | 1 | R2 | OpenWrt target (linux-6.18.44) + shared patches | present-unverified | the target builds linux-6.18.44 aarch64 with the tracked patch series | `openwrt/scripts/v6_build_fast.sh` (KSRC_DIR `linux-6.18.44`), `openwrt/target/patches-6.18/` | the `-v5` localversion is V5's identity and is not carried (the `main` naming rule, ADR-0062 planned); the V6 kernel is not byte-identical to V5's build |
| 7 | Kernel: full config | must | 1 | R2 | OpenWrt target config + [ADR-0065](../adr/0065-v6-kernel-profile.md) | present-unverified | one `field` profile merges board and hardening fragments fail-closed via `v6_prepare_tree.sh`; no `dev`/`prod` split | `openwrt/target/config-6.18-lg6151m.fragment`, `openwrt/target/config-6.18-hardening.fragment`, `openwrt/scripts/v6_prepare_tree.sh` | [ADR-0065](../adr/0065-v6-kernel-profile.md) owns the V6 kernel profile and fail-closed merge |
| 8 | Kernel: DTS/DTB | should | 0.5 | H01 | shared platform DTS (`openwrt/target/dts/`) | partial | a tracked DTS and a DTB build exist; the AN8855 DSA half has no counterpart | `openwrt/target/dts/mt6990-fiberhome-lg6151m.dts`, `openwrt/scripts/v6_build_fast.sh` (`--dtb`) | the board has no AN8855 switch (V5 checklist row 8 is `na` for the same reason), so only the source-controlled-DTS half is carried |
| 9 | Kernel: modules | must | 1 | X04 | OpenWrt `kmod-mt7996e` + shared mt76 patch | present-unverified | the source mt76/mt7996e stack is selected and a tracked mt76 patch is applied | `openwrt/configs/lg6151m-v6.defconfig` (`CONFIG_PACKAGE_kmod-mt7996e=y`), `openwrt/target/mt76-patches/999-mt7996-drop-global-beacon-gcd.patch` | no vendor WiFi module is selected |
| 10 | BusyBox: applets | must | 1 | R2 | OpenWrt base BusyBox | partial | BusyBox is the base applet set; no V6 applet inventory or static-build decision exists | `openwrt/configs/lg6151m-v6.defconfig` (OpenWrt base system) | V5's 417-applet static aarch64 build is V5's build fact; V6 uses the OpenWrt BusyBox package as the base tree configures it |
| 11 | Rootfs: size | must | 1 | P02 | lg6151m-slot + build | present-unverified | the bundle verifier enforces the 128 MiB rootfs ceiling | `openwrt/feed/lg6151m-slot/files/lg6151m-upgrade` (`MAX_ROOTFS_SIZE=134217728`) | no V6 rootfs measurement is recorded; the 10% margin is V5's measurement, not a V6 build fact |
| 12 | Boot image: size | must | 1 | P02 | lg6151m-slot + build | present-unverified | the verifier requires the 32 MiB boot image and the packer signs to that partition size | `lg6151m-upgrade` (`MAX_BOOT_SIZE`), `openwrt/scripts/v6_build_fast.sh` (`--partition-size 33554432`) | the 10% margin is a V5 measurement |
| 13 | Init: process 1 | must | 1 | S01 | procd (OpenWrt base) | present-unverified | procd is PID 1 in the OpenWrt base and every feed service is a procd instance | `openwrt/feed/lg6151m-hw/files/lg6151m_hwmon.init`, `openwrt/feed/lg6151m-modem/files/lg6151m_modem.init` (`USE_PROCD=1`) | V5's BusyBox init plus `v5super` (ADR-0005) is V5 userland and is not carried; the V6 base is OpenWrt, whose init is procd ([ADR-0063](../adr/0063-generation-model-by-reference.md) owns the generation model) |
| 14 | Service: state bus | must | 1 | S02 | ubus/rpcd (planned state bus) | open | there is no V6 state bus: the RPC handlers read files and commands on demand | - | V5's `v5state` schema v1 is not carried; a structured state publish is planned in the platform-decoupling work and no ADR owns it yet |
| 15 | Service: log bus | must | 1 | S03/S05 | logd/logread + `/data/v6/logs` | partial | the base logs and the feed writes per-daemon files, but the V5 log contract is absent | `openwrt/feed/lg6151m-modem/files/lg6151m_5g.sh` (`/data/v6/logs/modem-up.log`), `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-usb-setup` (`usb.log`), `lg6151m_boot_done.init` (`logger -t`) | no `v5.log.v1` JSONL, no severity sinks, no rotation or retention bands (ADR-0056 is V5's log plane); a V6 log plane has no ADR |
| 16 | Service: health | must | 1 | S01 | procd respawn (no V6 health plane) | open | there is no V6 health registry, probe or verdict | - | V5's `v5health` L1/L2/L3 registry (ADR-0018) is not carried; `procd_set_param respawn` is the only liveness |
| 17 | Service: supervisor | must | 1 | S01 | procd | present-unverified | respawn and instance supervision are configured for every feed service | `openwrt/feed/lg6151m-hw/files/lg6151m_fan.init`, `.../lg6151m_led.init`, `openwrt/feed/lg6151m-base-files/files/etc/init.d/lg6151m_usb` (`procd_set_param respawn 3600 5 5`) | V5's `v5super` respawn/backoff/SIGHUP contract is not carried; procd's respawn parameters are the V6 equivalent |
| 18 | Service: config | should | 0.5 | S04 | uci | partial | uci owns the config and the feed seeds it, but there is no versioned backup | `openwrt/feed/lg6151m-base-files/files/etc/uci-defaults/10-lg6151m-defaults`, `/etc/config/lg6151m` (created by the package Makefile) | V5's `v5cfg` versioned atomic write plus backup is not carried; uci commits atomically but keeps no generations |
| 19 | Service: ctl | should | 0.5 | S01 | OpenWrt verbs (`/etc/init.d`, `ubus`, `logread`) | partial | status, restart and logs exist as separate OpenWrt verbs; no single status/restart/logs/diag front end and no client auth | `openwrt/feed/lg6151m-hw/files/lg6151m_hwmon.init`, `openwrt/feed/lg6151m-slot/files/lg6151m-upgrade` (`status`), `openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m` | V5's `v5ctl` is not carried; the rpcd object is a GUI back end, not an operator CLI |
| 20 | Judgment discipline | must | 1 | S01 | none (procd instance tracking only) | open | no V6 process-identity checks, exact-argv matching or self-exclusion | - | the V5 service plane's judgment discipline (AGENTS section 7) is not carried; the feed's checks are state checks (`ip addr show wwan0`) |
| 21 | Net: netlink single writer | must | 1 | N01 | netifd | present-unverified | netifd is the single writer and the port mapping is a board.d script | `openwrt/feed/lg6151m-base-files/files/etc/board.d/02_network` (installed as `03_lg6151m_network`), `openwrt/configs/lg6151m-v6.defconfig` | V5's `v5netd` raw-rtnetlink writer (ADR-0007/ADR-0035) is not carried; netifd owns the V6 network plane |
| 22 | Net: nftables model | must | 1 | N02 | fw4 (firewall4) | present-unverified | fw4 is selected and the feed edits its zones and rules through uci | `openwrt/configs/lg6151m-v6.defconfig` (`CONFIG_PACKAGE_firewall4=y`), `10-lg6151m-defaults` (USB zone, wan membership) | V5's `v5nft` renderer (ADR-0035) is not carried |
| 23 | Net: NAT/masquerade | must | 1 | N02 | fw4 | present-unverified | masquerade is the wan zone's job in the OpenWrt base and the feed keeps wwan in it | `10-lg6151m-defaults` (`firewall.@zone[1]` membership), `lg6151m-v6.defconfig` | the base `/etc/config/firewall` is OpenWrt's, not the feed's; no V6 NAT measurement is recorded |
| 24 | Net: DHCP/DNS | must | 1 | N01 | dnsmasq-full | present-unverified | dnsmasq-full is selected as the LAN DHCP and DNS server | `lg6151m-v6.defconfig` (`CONFIG_PACKAGE_dnsmasq-full=y`) | no LG6151M-specific pool, lease or resolver config exists in the V6 tree; V5's `v5dhcp` generator is not carried |
| 25 | Net: port mapping/DMZ | should | 0.5 | N02 | fw4 redirects (LuCI firewall app) | present-unverified | the native redirect mechanism is selected and exposed | `lg6151m-v6.defconfig` (`luci-app-firewall`, `firewall4`) | V5's portmap model (ADR-0035) is not carried; reachability from outside is measured in neither generation |
| 26 | Net: IPv6 RA/DHCPv6/ULA | must | 1 | N04 | odhcpd-ipv6only + dnsmasq | present-unverified | the IPv6 RA and DHCPv6 packages are selected | `lg6151m-v6.defconfig` (`odhcpd-ipv6only=y`, `dnsmasq-full=y`) | no ULA or RA policy is seeded in the V6 tree; V5's `v5netd` v6 model is not carried |
| 27 | Net: IPv6 PD | nice | 0.2 | N04 | odhcp6c + odhcpd-ipv6only | present-unverified | the PD client and server packages are selected | `lg6151m-v6.defconfig` (`odhcp6c=y`) | V5 left PD as a stretch goal; V6 gets it from the base packages, unconfigured and unmeasured |
| 28 | Net: multi-WAN failover | must | 1 | N03 | netifd route metrics | partial | the feed sets wan metric 10 and wwan metric 20, which gives preference and basic failover; nothing probes | `10-lg6151m-defaults` (`network.wan.metric`, `network.wwan.metric`) | V5's fwmark arbiter with a first-hop probe (ADR-0020/ADR-0021) is not carried; a carriered-but-dead wire is not demoted |
| 29 | Net: guest isolation | must | 1 | N05 | netifd/fw4 (planned) | open | no guest bridge, guest SSID or guest zone exists in the V6 tree | - | V5's guest plane (ADR-0022) is not carried |
| 30 | Net: wired LAN | must | 1 | N01 | netifd (`03_lg6151m_network`) | present-unverified | the board mapping puts eth0 in lan and eth1 in wan | `openwrt/feed/lg6151m-base-files/files/etc/board.d/02_network` (`ucidef_set_interfaces_lan_wan "eth0" "eth1"`) | the board has two MACs and no switch, the same fact V5 records |
| 31 | Net: 24h reliability | must | 1 | N06 | devkit (no V6 soak path) | open | a 24 h campaign needs an image that ships and a V6 harness | - | V5's R3 contract (checklist row 31) is the acceptance; the V6 devkit has no deploy or soak path yet |
| 32 | Net: throughput >=80% baseline | must | 1 | N06 | devkit (no V6 peer) | open | no V6 throughput measurement and no WAN-side peer | - | the V5 method (iperf3, 80% of the V4 baseline) is the acceptance |
| 33 | Net: uplink interface freeze | must | 1 | G03 | ADR-0067 (planned) + a feed package (none yet) | open | no uplink plugin package or manifest exists in the V6 tree | - | V5's confined Lua plugin (ADR-0054) is not carried; ADR-0067 (planned) owns the V6 uplink-auth contract |
| 34 | WiFi: driver | must | 1 | W01 | kmod-mt7996e | present-unverified | the source driver package is selected and a tracked mt76 patch applies | `lg6151m-v6.defconfig`, `openwrt/target/mt76-patches/999-mt7996-drop-global-beacon-gcd.patch` | no vendor WiFi module is selected |
| 35 | WiFi: firmware mapping | must | 1 | W01 | kmod-mt7992 firmware packages | present-unverified | both firmware packages are selected and the EEPROM is staged at preinit | `lg6151m-v6.defconfig` (`kmod-mt7992-firmware`, `kmod-mt7992-23-firmware`), `openwrt/feed/lg6151m-base-files/files/lib/preinit/79_lg6151m_overlay` | the V5 blob-to-driver mapping is the same upstream firmware |
| 36 | WiFi: EEPROM/calibration | must | 1 | W01 | lg6151m-base-files + shared `v5wifi-eeprom.sh` | present-unverified | preinit mounts fh_data and stages the per-board EEPROM through the shared script | `79_lg6151m_overlay`, `openwrt/feed/lg6151m-base-files/files/etc/init.d/lg6151m_wifi_eeprom`, `openwrt/feed/lg6151m-base-files/Makefile` (installs `v5wifi-eeprom.sh` as `lg6151m-wifi-eeprom`) | the factory blob stays on `mmcblk0p44`; the script name and paths are renamed for V6, the calibration logic is shared |
| 37 | WiFi: 2.4G AP | must | 1 | W02/W03 | wpad-openssl + LuCI wireless | open | the AP package is selected but no wireless config, SSID or key is seeded | `lg6151m-v6.defconfig` (`wpad-openssl=y`) | V5's hostapd 2.12 profiles are not carried; the LuCI overview links to the base wireless page, which has no LG6151M defaults |
| 38 | WiFi: 5G AP | must | 1 | W02/W03 | wpad-openssl + LuCI wireless | open | no 5 GHz AP configuration exists in the tree | - | WPA3-SAE is claimed in the snapshot README; no config or device record backs it |
| 39 | WiFi: 160MHz | should | 0.5 | W04 | none | open | no 160 MHz configuration or capability record | - | V5's row is DFS-bound; V6 has no statement |
| 40 | WiFi: MLO/802.11be | nice | 0.2 | W04 | none | open | no MLO/EHT configuration and no explicit exception statement | - | V5's target was an explicit unavailable/exception statement (mt76 lacks the vendor MLO events); the snapshot README claims EHT, which is a claim, not an MLO proof |
| 41 | WiFi: guest BSS | should | 0.5 | W03 | none | open | no guest BSS in the V6 tree | - | V5's guest plane (ADR-0022) is not carried |
| 42 | WiFi: 20 clients/24h | must | 1 | W05 | none (measurement) | open | no V6 20-client/24 h campaign | - | measurement row; the V5 acceptance is W05 |
| 43 | WiFi: throughput | must | 1 | W06 | none (measurement) | open | no V6 WiFi throughput measurement | - | measurement row; the V5 acceptance is W06 at 80% of the baseline |
| 44 | WiFi: vendor exception | nice | 0.2 | X04 | none (decided out) | not-carried | V6 carries the source mt7996e stack and no vendor WiFi exception | `lg6151m-v6.defconfig` (`kmod-mt7996e=y`; no vendor WiFi package) | ADR-0004 was a draft that V5 never activated (G2 did not fail) and ADR-0012's source-built boundary is inherited; no V6 package carries a vendor WiFi bundle |
| 45 | Modem: CCCI/DPMAIF | must | 1 | M01 | shared kernel patches + OpenWrt target | present-unverified | the tracked CCCI/DPMAIF patch series is applied by the build | `openwrt/target/patches-6.18/981-ccci-drdi-rf-set-idx.patch`, `982-ccci-dpmaif-deliver-without-ppe.patch`, `984-ccci-dpmaif-recycle-med-hnat-info.patch`, `985-ccci-flight-mode-wait-bounded.patch`, `992-ccci-dpmaif-fix-med-dl-ipi-wakeup-race-and-watchdog.patch` | the driver itself is in the pinned OpenWrt mt6990 target, not in this repository |
| 46 | Modem: ttyCMIPC ports | must | 1 | M01 | shared `src/libmipc` via `lg6151m-modem` | present-unverified | the modem package compiles the shared MIPC port layer | `openwrt/feed/lg6151m-modem/Makefile` (`src/libmipc/mipc_port.c`), `src/libmipc/mipc_port.c` | the 15-port enumeration is a runtime fact; no V6 record |
| 47 | Modem: ccmni | must | 1 | M01/M03 | shared `src/libmipc` + CCCI patches | present-unverified | the shared channel and datacall code is compiled and the CCCI patches carry the ccmni path | `openwrt/feed/lg6151m-modem/Makefile` (`mipc_chan.c`, `mipc_datacall.c`) | no V6 enumeration or netlink-addressing record |
| 48 | Modem: md1 boot | must | 1 | M01 | lg6151m-modem (`lg6151m-mdboot`) | present-unverified | the source md1 boot daemon is compiled and started by the modem-up wrapper | `openwrt/feed/lg6151m-modem/Makefile` (`src/lg6151m-mdboot/*`), `openwrt/feed/lg6151m-modem/files/lg6151m-modem-up` | V6 owns the boot path, so no B2 quarantine is needed; the shared source is V5's |
| 49 | Modem: MIPC library | must | 1 | M01 | shared `src/libmipc` | present-unverified | the MIPC library is compiled from source into the modem package | `openwrt/feed/lg6151m-modem/Makefile` | the V5 host checks are the V5 suite; no V6 host test names libmipc |
| 50 | Modem: data call | must | 1 | M03 | netifd proto `lg6151m_5g` + `lg6151m-modemd` | present-unverified | the netifd protocol handler dials, reads the address, gateway and DNS, and publishes the interface | `openwrt/feed/lg6151m-modem/files/lg6151m_5g.sh`, `lg6151m-modemd` (from `src/v5modemd`) | the proto hard-codes `223.5.5.5` and `119.29.29.29` after the modem-supplied resolver, which contradicts the V6 dial-up DNS ruling (modem-supplied DNS only by default; ADR-0064 planned); the fix belongs to the V6 modem and hardware work |
| 51 | Modem: SIM/IMSI/ICCID | should | 0.5 | M02 | shared `src/v5modemd` query code | partial | the shared identity and query code is compiled, but no V6 RPC or page exposes IMSI or ICCID | `openwrt/feed/lg6151m-modem/Makefile` (`modemd_query.c`), `openwrt/feed/luci-app-lg6151m/root/usr/libexec/rpcd/luci.lg6151m` (no identity method) | the read-only API surface is V5's `v5modemd`; the V6 GUI shows signal and cells only |
| 52 | Modem: registration/signal | must | 1 | M05 | rpcd `modem_status` / `modem_cells` | present-unverified | signal and cell/band queries are exposed through rpcd and the LuCI RF page | `luci.lg6151m` (`modem_status`, `modem_cells`), `openwrt/feed/luci-app-lg6151m/htdocs/luci-static/resources/view/lg6151m/modem.js` | the query decoder is shared V5 code; no V6 device record |
| 53 | Modem: SMS | should | 0.5 | M06 | rpcd `sms_*` + LuCI SMS view | present-unverified | list, send and delete handlers, an ACL and a page exist | `luci.lg6151m` (`sms_list`, `sms_send`, `sms_delete`), `.../view/lg6151m/sms.js`, `openwrt/feed/lg6151m-modem/Makefile` (`sms.c`, `sms_pdu.c`) | the handlers return `v5.sms.*.v1` schema names, a violation of the `main` naming rule (ADR-0062 planned) to fix before landing; no V6 device record |
| 54 | Modem: B2 quarantine | must | 1 | SC-1 | lg6151m-modem (source md1 boot path) | present-unverified | the modem boot is the source `lg6151m-mdboot`/`-rpcd`/`-mdfs` set, so no vendor modem binary is in the image | `openwrt/feed/lg6151m-modem/Makefile`, `openwrt/feed/lg6151m-modem/files/lg6151m-modem-up` | V5 closed this row with B2=0 (ADR-0053); V6 inherits the source stack and adds no vendor binary |
| 55 | Modem: 24h stability | must | 1 | M07 | none (measurement) | open | no V6 modem stability campaign | - | measurement row; the V5 acceptance is M07 |
| 56 | USB: RNDIS gadget | should | 1 | U01/U02 | lg6151m-base-files USB gadget | partial | NCM/ECM over configfs, the LAN-bridge/OOB apply and a LuCI toggle exist; RNDIS is explicitly disabled | `openwrt/feed/lg6151m-base-files/files/usr/sbin/lg6151m-usb-setup`, `lg6151m-usb-apply`, `openwrt/target/config-6.18-lg6151m.fragment` (`# CONFIG_USB_CONFIGFS_RNDIS is not set`) | V5's target allowed RNDIS selectable; V6 does not, and no V6 device record exists |
| 57 | USB: ADB | nice | 0.2 | U02/X03b | defconfig + build assertion | partial | the image excludes ADB and the build refuses `adbd` in the rootfs; no dev-only mode exists | `lg6151m-v6.defconfig` (`# CONFIG_PACKAGE_mt6990-adb-usb is not set`), `openwrt/scripts/v6_prepare_tree.sh` (forbidden packages), `openwrt/scripts/v6_build_fast.sh` (rootfs grep) | V5 deferred this row (`na`, not excluded); V6's prod-absent half is enforced mechanically and the dev-only half is not built |
| 58 | HW: LED/fan | should | 0.5 | H01 | lg6151m-hw | present-unverified | fan, hwmon and LED services are packaged with procd supervision, and the LED netdev triggers are seeded | `openwrt/feed/lg6151m-hw/Makefile`, `.../files/lg6151m_fan.init`, `.../files/lg6151m_led.init`, `10-lg6151m-defaults` (LED triggers) | the 5G signal LED script reads `modem-up.log`; a `lg6151m_keyd` init exists in the package files but is not installed by the Makefile |
| 59 | HW: thermal/watchdog | must | 1 | H02 | lg6151m-hw (hwmon) | partial | the thermal daemon is packaged and supervised; no V6 watchdog configuration or feeder exists | `openwrt/feed/lg6151m-hw/Makefile` (`src/v5hwmon`), `openwrt/target/dts/mt6990-fiberhome-lg6151m.dts` (`watchdog@12007000`) | V5's `v5wdog` feeder (checklist row 59) is not carried; the DTS node alone is not a watchdog policy |
| 60 | Time: NTP/unsync | should | 0.5 | T01 | OpenWrt time service (not selected) | open | no NTP client or time policy is selected or seeded | - | V5's `v5time` no-fake-date policy is not carried; the base's `sysntpd` is not in the defconfig |
| 61 | Update: signed A/B | must | 1 | G04 | lg6151m-slot + build | present-unverified | usign-signed bundles, an anti-rollback floor, trial and commit/rollback are implemented | `lg6151m-upgrade`, `openwrt/target/base-files/lib/upgrade/platform.sh`, `openwrt/scripts/v6_build_fast.sh` (`pack_sysupgrade`, usign sign and verify) | the snapshot README calls the chain device-verified; no tracked document records that verification, and the build signs with a lab key held under `_local/` |
| 62 | Update: recovery verify | must | 1 | G04 | lg6151m-slot (`lg6151m_trial`, `lg6151m_boot_done`) | present-unverified | the trial watchdog, the TRY clear and the rollback path exist; the image-side signature check is the verifier | `openwrt/feed/lg6151m-slot/files/lg6151m_trial.init`, `lg6151m_boot_done.init`, `lg6151m-upgrade` (`rollback`) | the LK and Preloader fallback nets are board-level and unchanged; no V6 drill record |
| 63 | Security: SSH key-only | must | 1 | X02 | dropbear + uci-defaults | partial | password auth is off for both dropbear paths and the key file is seeded from `/data/v5`; a fresh install with no key has no SSH path | `10-lg6151m-defaults` (`PasswordAuth=off`, `RootPasswordAuth=off`, authorized_keys copy) | the seeding path is a V5 interop surface kept on purpose; the V6 access ruling's first-boot root password (ADR-0064 planned) is not implemented, so a fresh box has no key and no password path |
| 64 | Security: port surface | must | 1 | X01 | none (base listeners only) | open | no V6 port-surface audit or allowlist | - | the base listens with OpenWrt defaults (dropbear, LuCI, dnsmasq, odhcpd); V5's X01 allowlist and audit are not carried |
| 65 | Security: SBOM/licence | must | 1 | X05 | planned V6 SBOM/CVE view | open | no V6 SBOM, licence manifest or CVE view | - | V5's `sbom.py` and `cvecheck` judge V5's package views; a V6 view is planned with the release engineering |
| 66 | GUI: basic pages | must | 1 | G01 | LuCI + luci-app-lg6151m | present-unverified | the base LuCI pages and four app views plus a status include exist | `openwrt/feed/luci-app-lg6151m/root/usr/share/luci/menu.d/luci-app-lg6151m.json`, `.../view/lg6151m/overview.js` (and `modem.js`, `sms.js`, `system.js`) | the V5 SPA is not carried; LuCI is the V6 GUI |
| 67 | GUI: API auth | must | 1 | G02 | LuCI/rpcd session auth + ACL | partial | the session and ACL deny unauthenticated calls, but no first-boot root password and no HTTPS mode exist | `openwrt/feed/luci-app-lg6151m/root/usr/share/rpcd/acl.d/luci-app-lg6151m.json` (read 8 / write 8, no unauthenticated), `10-lg6151m-defaults` (no password set) | the V6 access ruling (ADR-0064 planned): plain HTTP on port 80 by default, forced HTTPS only with a browser-trusted certificate, first boot forces a root password; the snapshot has the HTTP default only and its README says hardening is pending |
| 68 | GUI: plugins | should | 0.5 | G03 | none (no plugin plane) | open | no plugin loader or plugin API exists in the V6 tree | - | V5's confined uplink plugin (ADR-0054) is not carried; ADR-0067 (planned) owns the V6 uplink-auth contract, and the LuCI app is a native package, not a plugin |
| 69 | Reliability: state <=3s | must | 1 | S02 | none (depends on rows 14 and 16) | open | there is no V6 state plane, so no detect/publish/render budget | - | V5's S02 contract is the acceptance |
| 70 | Reliability: fault injection | must | 1 | P6.7 | none (measurement) | open | no V6 fault-injection campaign | - | measurement row; V5's 30 injections (P6.7) are the acceptance |
| 71 | Soak: 30 days | must | 1 | Z01 | none (measurement) | open | no 30-day soak on V6 | - | measurement row; V5's Z01 is the acceptance |
| 72 | Cutover: v4/v5 migration | must | 1 | C01 | none (decided out) | not-carried | there is no V4 cutover in V6: V4 is retired and the V5 to V6 install is the serial drill only | - | V5 Lead decision 2026-12-03 (V5 checklist row 72 is `na`) and the V6 install ruling (serial drill only, no bridge release; ADR-0061 planned owns the migration runbook) |
| 73 | OpenWrt: package and library plane | should | 0.5 | O01 | OpenWrt base tree + `v6_prepare_tree.sh` | partial | the base tree is pinned in `sources.lock` and prepared by a script, but the script neither fetches nor verifies the pin and the feeds are `src-git` without commits | `sources.lock` (`openwrt-mt6990` row), `openwrt/scripts/v6_prepare_tree.sh` (`feeds.conf` with unpinned `src-git` rows), `openwrt/configs/lg6151m-v6.defconfig` | V5's row is an extension capability; V6 is built on the OpenWrt plane, so the row is V6's foundation, but from-zero fetch/verify and a `feeds.lock` are planned, not present |
| 74 | OpenWrt: application compatibility | should | 0.5 | O02 | OpenWrt application plane (ubus/uci/libubox) | present-unverified | LuCI, rpcd and dnsmasq run as OpenWrt applications on the base's ubus and uci | `lg6151m-v6.defconfig` (`luci`, `luci-base`, `dnsmasq-full`; `rpcd` comes in as luci-base's dependency), `openwrt/feed/luci-app-lg6151m/Makefile` | V5's five-rule admission process (ADR-0024) is V5's; V6 does not need it because the base is OpenWrt |
| 75 | Stock round trip: V5 to stock and back | should | 0.5 | RT01: one round trip on the box | `stocktrip` (planned, [ADR-0068](../adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)) | open | no V6 stock round-trip tool or runbook yet | - | V5's `v5trip` ([ADR-0051](../adr/0051-stock-v5-round-trip.md)) is the baseline; ADR-0068 settles direct bidirectional V6 <-> stock switching under `stocktrip` |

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

## The checklist tool and this matrix

`make checklist` runs `tools/checklist/checklist.py check`. The tool reads
exactly two paths, both module constants:

- `MATRIX = ROOT / "docs" / "reference" / "V5_PARITY_MATRIX.md"`
- `STATE = ROOT / "docs" / "reference" / "checklist-state.tsv"`

`parse_matrix(path=MATRIX)` and `load_state(path=STATE)` accept a path
argument, but `main()` never passes one and the command line exposes only
`check`, `build`, `png`, `summary`, `all`, `--out-dir` and `--strict`. There
is no `--matrix`, no registry and no environment variable. So the tool cannot
read a second matrix today, and `make checklist` is unchanged by this page.

What a takeover takes, in the order the tool would refuse:

1. **A path into the tool.** A `--matrix`/`--state` pair (or a registry) and
   the argument plumbing through `parse_matrix`, `load_state`, `parse_measured`
   and `main`.
2. **A V6 column contract.** `parse_matrix` accepts only rows of exactly nine
   cells whose first cell is a digit and then requires the id set to be
   exactly 1..75. This page has ten columns, so the parser would skip every
   row and fail the inventory check loudly rather than misparse it - a
   deliberate property, not an accident. A takeover either gives the V6 table
   its own reader or teaches `parse_matrix` a second schema.
3. **A state source.** `validate()` demands one state row per matrix row, with
   a state from `done`/`partial`/`todo`/`blocked`/`na`, an evidence path that
   exists and is not under `docs/archive/`, and a note for `na`. The V6 status
   column is not that vocabulary, and its evidence names files that are not on
   `main`; a takeover must decide whether the V6 page's own status column is
   the state, or whether V6 gets a `checklist-state.tsv` of its own, and how
   the evidence rule treats snapshot paths.
4. **The measurement table.** `parse_measured` reads the
   `## Measurement and long-run must rows` table from the matrix to split the
   beta gate. This page does not duplicate that table - the V5 matrix owns the
   set - so a takeover must point `parse_measured` at the V5 table or add the
   V6 one.
5. **The quoted-figure check.** `quoted_figures()` compares the counts quoted
   in `AGENTS.md` section 3 and `project-state.md` with the computed ones. A
   second matrix with different counts would be judged against the same two
   prose files unless the check is parameterized.

The host tests pin the current shape: `tests/unit/test_checklist.py` asserts
`parse_matrix()` is exactly 1..75 with 75 unique features and
`tests/unit/test_checklist_figures.py` asserts the live tree agrees with the
computed figures. Both use the module defaults, so a second matrix does not
disturb them, and neither would prove a takeover works.

No row is added to `checklist-state.tsv`: the tool does not read this page, so
a state row would be an orphan, and `validate()` refuses orphans. When the
takeover happens, the V5 matrix and its state file move to `docs/archive/`
together and this page becomes the object - one change, not two half-read
tables.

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
