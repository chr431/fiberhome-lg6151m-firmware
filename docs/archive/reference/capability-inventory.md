# Capability inventory: the vendor image, V4 and V5

> **Retired on main (2026-12-13).** Authoritative copy: branch `release/5.0` at `docs/reference/capability-inventory.md`.

> **What this page owns:** one row per capability, read three ways - what the
> shipped FiberHome image (RP0103) does, what the V4 firmware does, and what
> V5 does **today** - with the evidence for the V5 cell. It is the three-way
> companion of [the parity matrix](V5_PARITY_MATRIX.md) (frozen at alpha.7,
> V4-against-V5 only, 75 rows) and it never overrules
> [the checklist](checklist-state.tsv), which owns the word "done".
>
> **What it does not own:** any decision. The boot contract is
> [ADR-0003](../adr/0003-p39-disaster-restore.md), the service plane
> [ADR-0005](../adr/0005-service-supervisor.md), the update chain
> [ADR-0025](../adr/0025-update-chain.md), the GUI plane
> [ADR-0026](../archive/adr/0026-gui-plane.md), the control plane
> [ADR-0030](../archive/adr/0030-control-plane.md). This page indexes behaviour; where
> a behaviour has an owner, the owner is named in the evidence column.
>
> **Sources, and their limits.** The vendor column comes from what V5 measured
> on this hardware: [the binary inventory](binary-inventory.tsv),
> [the vendor registry](vendor-components.md) and the investigations that
> audited the stock image. The V4 column comes from the V4 workspace (a
> sibling repository, deliberately not linked from this tree): its
> `FEATURE_MATRIX.md`, `VENDOR_MAP.md` and `CONCLUSIONS.tsv`, written while the
> V4 image ran on the same board. The V5 column is this tree at `main` after
> the G5 merge, and the box on `5.0.0-alpha.35.dev.4` wherever a device fact
> is cited with a date.

## 1. How to read a row

| column | meaning |
|---|---|
| vendor (RP0103) | what the stock image does, as measured on this board |
| V4 | what the V4 firmware does, from the V4 audit |
| V5 today | a state word, then the fact |
| V5/vendor, V5/V4 | the judgement, in one glyph |
| evidence | the file that owns the fact; `c<N>` is row N of [checklist-state.tsv](checklist-state.tsv) |

State words, first token of the V5 cell:

| word | meaning |
|---|---|
| `shipped` | in the image and exercised on the box |
| `partial` | works, with a named part missing or unmeasured |
| `unproven` | implemented or planned, nothing measured |
| `absent` | not implemented |
| `refused` | deliberately not offered, reason recorded |
| `n/a` | the board cannot have it |

Verdict glyphs, in both judgement columns:

| glyph | meaning |
|---|---|
| `=` | the same job, the same outcome |
| `▲` | V5 does more |
| `▼` | V5 does less |
| `✗` | not offered, by decision |
| `·` | not applicable on this board |
| `?` | no measurement either way |

**The join rule `capcheck` enforces.** A row that cites a `todo` or `blocked`
checklist row may not claim `=` or `▲`; a row citing `na` may only claim `·`
or `✗`; a row citing `partial` may not claim `▲`. That is the whole point of
the page: the list cannot outrun the evidence it points at.

## 2. Boot, update and recovery

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 1 | A/B slot selection | LK reads `misc[2060..2069]`; slot B holds the vendor fallback | same LK contract; a slot switch was readback-verified 2026-11-10 | `shipped` symmetric dual-V5 A/B via `v5slot`/`v5update` on live Linux (`lk_bootctrl.py` for LK recovery) through p1[2060..2069] with readback gates | ▲ | ▲ | [ADR-0050](../adr/0050-dual-v5-ab-slots.md) c1 |
| 2 | Boot-success handshake | S99zmtk_boot_done clears the try flag as the last rcS step | the same vendor step | `shipped` slot-aware `S98v5boot` clears active `TRY_A`/`TRY_B` after four-fold gate & trial commit | = | = | [ADR-0050](../adr/0050-dual-v5-ab-slots.md) c5 |
| 3 | Cold-start reliability | not documented by the vendor | baseline captured | `unproven` 9 of 10 not yet run; cold boot via power-cycle and `serial_boot` records the markers | ? | ? | [recovery](../runbooks/recovery.md) c2 |
| 4 | Recovery entry | LK raw shell over the serial port | the same raw shell | `partial` recovery is the peer slot since ADR-0050 (three hung boots, the fourth attempt on the other; a trial that does not hold returns by itself), with `lk_flash` and the LK raw shell drilled. The `usb0` and boot-key entries are not run on the box. A `/data` rollback initramfs is not to be built (the Lead, 2026-12-03: matrix row 4, c4 `na`) | = | = | [lk-raw-shell](../runbooks/lk-raw-shell.md), [recovery](../runbooks/recovery.md) c62 |
| 5 | Recovery image verification | `/lib/upgrade` checks a gzip magic and an md5, never a signature | hard-gated flash.sh, bootctrl A/B, build-time password injection | `partial` `update_bundle.py verify` / `v5slot` check signatures, hashes, and four-fold gate before any `p25`/`p26` or `p38`/`p39` write - drilled on the box for the update chain 2026-12-02; the WPS-key switch through the same gate was refused until #209 and has not been run since, nor have `usb0` and the boot keys | = | = | [recovery](../runbooks/recovery.md) c62 |
| 6 | Update transport | FOTA push from the cloud; a pushed image replaces the local one | deploy.py: version registry, md5 pre-check, drift doctor | `shipped` symmetric A/B `v5update` (`v5.update.v2`, `deploy.py` default, ~75 s 1 soft reboot + `v5trial` auto-rollback; `--legacy-v1` kept for older images) | ▲ | ▲ | [ADR-0050](../adr/0050-dual-v5-ab-slots.md) c61 |
| 7 | Anti-rollback | none | none; a version registry only | `shipped` a signed ledger floor: deploy refuses a version at or below it, commit raises it | ▲ | ▲ | [ADR-0025](../adr/0025-update-chain.md) c61 |
| 8 | Image size budgets | p25 32 MiB, p26 128 MiB squashfs | the vendor rootfs plus a shell overlay | `shipped` p26 18,685,952 B on dev.4, p25 32 MiB signed, the 10 percent margin held | = | = | [config-matrix](config-matrix.md) c11 c12 |
| 9 | Boot orchestration shape | 56 rc.d scripts, then the FiberHome rcS layer, then a 26-entry dependency DAG | zz_data_hook into rc.extend into v3_rc10, about 15 daemons | `shipped` 10 rc.d scripts and 16 supervised units, ordered by number, no DAG | ▼ | = | `rootfs/etc/rc.d/S35lan` c13 |

## 3. Kernel, drivers and firmware

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 10 | Kernel | 5.15.134, OpenWrt 23.05 r23497 | the same vendor kernel | `shipped` 6.18.44-v5, source-built from the pinned tree | = | = | [config-matrix](config-matrix.md) c6 |
| 11 | Kernel configuration | vendor defconfig; kmodloader loads 169 modules | the same | `shipped` dev and prod fragments merged fail-closed, p1check gates the merge | ▲ | ▲ | [config-matrix](config-matrix.md) c7 |
| 12 | Out-of-tree driver load | 19 fhdrv modules and 14 vendor WiFi modules; the fhdrv chain never loaded on this unit | the same set, nothing added | `shipped` zero vendor .ko; the WiFi and Ethernet drivers are in-tree source | ▲ | ▲ | [p4-wifi](../investigations/p4-wifi.md) c9 |
| 13 | Wired switch and DSA | gsw@0 and mt753x in the DTS, never binds; br-lan over two MACs | two MACs, no switch | `n/a` this board has no AN8855: eth0 is the LAN port, eth1 the uplink; the DSA patch is signed, never flown | · | · | [dsa-an8855](../investigations/dsa-an8855.md) c8 c30 |
| 14 | WiFi and modem blobs | vendor blobs on p39 | the same blobs | `shipped` the official _23 pair mapped to driver names, B0 variants hashed, probe 440 ms | = | = | [p4-wifi](../investigations/p4-wifi.md) c35 |
| 15 | Device tree | the stock DTB | the stock DTB | `partial` a source DTS with the eth1 SGMII path; the AN8855 patch has never flown | = | = | [dsa-an8855](../investigations/dsa-an8855.md) |

## 4. Service plane

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 16 | Process 1 and the boot path | procd, with a rcS scanner; the FiberHome layer starts last | procd plus the FiberHome rcS layer | `shipped` BusyBox init runs rcS; procd is deferred, never replaced, so there is no hotplug and no procd service model | ▼ | = | [ADR-0005](../adr/0005-service-supervisor.md) c13 |
| 17 | Supervision and respawn | procd respawn, a 300 s monitor, a 13 s process_check | watchdog v1.2, 17 invariants, atcid self-heal | `shipped` v5super respawn, backoff and SIGHUP for 16 units on exact argv | = | ▲ | [ADR-0005](../adr/0005-service-supervisor.md) c17 |
| 18 | State bus | ubus plus a 16 MB cfgmgr shared segment | ubus, the same | `shipped` v5state schema v1, atomic publish, generation counter, freshness | = | ▲ | [p2-service-plane](../investigations/p2-service-plane.md) c14 |
| 19 | Log bus | logmgr, eventmgr and mdlogger, three layers | syslog plus a watchdog log | `shipped` v5.log.v1 JSONL, a warn/error duplicate sink, 24 MiB of bounded rotation, a watermark, a producer spool, stream ingest and a stats verb; child stdout/stderr, hostapd stdout/stderr through v5hostapd.sh, and dmesg/pstore are captured | = | ▲ | [logging](logging.md), [p2-service-plane](../investigations/p2-service-plane.md) c15 |
| 20 | Health model | process_check liveness; aee catches crashes | selftest, 52 assertions in 7 classes | `shipped` v5health L1/L2/L3, 33 rows, SEV1 and SEV2 rows committed from the bus | ▲ | ▲ | [ADR-0018](../adr/0018-health-plane.md) c16 |
| 21 | Config store | cfgmgr tree, 24 branches, 16 MB of shared memory | v3 config plus api.sh | `partial` v5cfg atomic write, backup and validate; the schema file is informational only | ▼ | = | [p2-service-plane](../investigations/p2-service-plane.md) c18 |
| 22 | Operator CLI | vendor CLI and ubus calls | api.sh endpoints plus ubus | `partial` v5ctl status/restart/logs/health/config/diag/version; no client authentication | = | ▲ | [p2-service-plane](../investigations/p2-service-plane.md) c19 |
| 23 | Judgment discipline | pgrep-style checks; the observer sits inside the count | improved, still shell grep | `shipped` exact argv, manifest-exact `proc:<unit>`, the observer excluded, regression tests for the traps | ▲ | ▲ | [AGENTS.md](../../AGENTS.md) c20 |
| 24 | Storage budget | fhconf_flash_monitor at 95 percent every 10 s | log rotation only | `shipped` v5disk status, enforce, claim and pin, every deletion journalled | ▲ | ▲ | [storage-budget](storage-budget.md) |
| 25 | Time | sysntpd ships disabled; scd and ntpdate elsewhere | ntp_keeper, several servers, jumps verified | `shipped` v5timed SNTP, answers validated, no fake date, one step from 1970 to now | ▲ | = | [time-service](time-service.md) c60 |
| 26 | OpenWrt library plane | a full OpenWrt 23.05 rootfs and 56 rc.d scripts | the vendor rootfs, unchanged | `shipped` libubox, libubus, libuci and json-c from pinned forks; ubusd supervised; urngd is the first admitted application | = | ▲ | [ADR-0024](../archive/adr/0024-openwrt-package-source.md) c73 c74 |
## 5. Network: LAN, WAN and firewall

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 27 | Link, address and route ownership | netifd, but the ql_datacall proto never landed; the dial is mobilenetwork | shell scripts plus wan_agg | `shipped` v5netd speaks raw rtnetlink; plan, apply, diff and status; MAC set before enslave | ▲ | ▲ | [netd-device-adoption](../investigations/netd-device-adoption.md) c21 |
| 28 | Firewall model | firewalld and secmgr, ebtables and a CHAIN_SERVICE family | iptables written directly by a script | `shipped` v5nft renders a model into one atomic nft transaction; check, render, diff, apply, status | ▲ | ▲ | [p3-network-skeleton](../investigations/p3-network-skeleton.md) c22 |
| 29 | NAT and masquerade | HNAT in the kernel; the quecadp engine never loaded | iptables MASQUERADE | `shipped` nft NAT plus conntrack; a PC on the wire got TCP and DNS answers through it | = | = | [p3-network-skeleton](../investigations/p3-network-skeleton.md) c23 |
| 30 | DHCP and DNS server | dnsmasq carrying a private port-binding patch, plus udhcpd | one dnsmasq: pool, reservations, options | `shipped` v5dhcp renders dnsmasq.conf, runs `dnsmasq --test` before start, and supervises the daemon | = | = | [p3-network-skeleton](../investigations/p3-network-skeleton.md) c24 |
| 31 | IPv6 on the LAN | radvd, dhcp6s, dhcp6c and nding | ULA plus NAT66 plus radvd, no delegation | `shipped` dnsmasq RA and stateless DHCPv6 on fd00:9::/64, measured from two clients | = | ▲ | [p3-network-skeleton](../investigations/p3-network-skeleton.md) c26 |
| 32 | IPv6 prefix delegation | dhcp6c requests a prefix | not implemented | `n/a` an explicit non-goal for M3 | · | · | [roadmap](../roadmap.md) c27 |
| 33 | Guest network | wifiguest.sh isolation, type 1 and 2 | the same recipe in its own script | `shipped` br-guest plus ap-guest plus its own pool and nft zone; a phone took 192.168.10.199 and could not reach 192.168.9.1 | = | = | [ADR-0022](../adr/0022-guest-plane.md) c29 c41 |
| 34 | Wired LAN ports | lan1 to lan4 behind the switch that never binds | eth0 | `shipped` eth0 is the only br-lan member; eth1 is the uplink and is not bridged | = | = | [gateway-and-ap-bringup](../investigations/gateway-and-ap-bringup.md) c30 |
| 35 | Port mapping and DMZ | secmgr plus iptables, edited in the web UI | fw_apply.sh plus a GUI page | `partial` a v5nft dnat overlay, a Forwards page and a control domain; inbound reachability is unprovable at this venue | ▼ | = | [p3-network-skeleton](../investigations/p3-network-skeleton.md) c25 |
| 36 | Multi-WAN and failover | a quecadp kernel split that never loaded, plus link_detection | wan_agg: fwmark, weights, a 15 s probe | `shipped` v5wan profiles and plan; the bearer and wire arbiter moves the default route in 5 s, probes every 2 s, and since 2026-11-20 offers the five egress modes - the two `only` modes remove the other exit, `split` installs one weighted multipath default (measured 60/40 as 59/41 over 60 flows) | = | = | [ADR-0032](../archive/adr/0032-egress-cellular-and-radio-control.md), [wan-modes](../archive/reference/wan-modes.md) |
| 37 | Uplink login boundary | no such concept | a plugin socket (AUTHD_CMD) and a private authenticator | `shipped` v5uplink runs a Lua package in a confined host - own account, namespaces, seccomp, budgets - and the plan goes through v5netd; the private 802.1X package logged in on the real wire; the old AUTHD_CMD program is deleted | ▲ | = | [uplink-links-design](uplink-links-design.md) c33 |
| 38 | PPPoE | pppd and rp-pppoe for a home-broadband uplink | not implemented; DHCP on eth1 | `absent` no pppd in the image | ▼ | = | [config-matrix](config-matrix.md) |
| 39 | QoS and traffic shaping | tc, userlimit.ko and a flow ACL engine | none; traffic accounting only | `partial` v5qos applies the limits from `v5.qos.v1` and judges the kernel's own read-back every 15 s. Aggregate mode puts **one** queue on the upload path (the device carrying the default route) and **one** on the download path - an ingress redirect into ifb0, shaped once and re-injected - so every LAN port and every client shares it; per-device mode keeps a rate per port. Not offered: per-client classes (this kernel sets no packet classifier) and drop-based ingress policing (`NET_ACT_POLICE` unset). Since 2026-11-20 the GUI edits the same document through the control plane's `qos` domain (`#/qos`): it stages the file, has v5qos judge it, applies one pass and shows the kernel's read-back. | ▼ | ▲ | [qos-shaping](../archive/reference/qos-shaping.md) |
| 40 | UPnP IGD | upnpd on 1900 | refused, attack surface | `refused` no upnpd anywhere in the image | ✗ | = | [port-surface](port-surface.md) |
| 41 | Static routes and DNS split | wancc static routes and a domain forward list; dnsrelay bound to ports | dnsmasq with two upstreams, no route UI | `partial` routes live in net.json and dnsmasq has upstreams; neither has a page | ▼ | = | [p3-network-skeleton](../investigations/p3-network-skeleton.md) |
| 42 | Per-zone policy | CHAIN_SERVICE chains, one per interface | iptables chains written by name | `shipped` zones in nft.json (lan, guest, wan) with per-zone input policy and counters | = | ▲ | [p3-network-skeleton](../investigations/p3-network-skeleton.md) c22 c29 |

## 6. WiFi

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 43 | Driver | the mt_wifi7 vendor stack, 14 modules | the same stack plus a hostapd F3 security layer | `shipped` mt76 and mt7996e from source, zero vendor modules | = | ▲ | [p4-wifi](../investigations/p4-wifi.md) c34 |
| 44 | RF calibration | vendor efuse, per variant | the same | `partial` the radio runs the per-variant default `mt7992_eeprom_23.bin` (probe 440 ms), and since alpha.43.dev.5 the driver's own log says why (2026-12-03): the efuse's block 0 carries no device id - 23 free blocks, 0x470 reads 0 - so a per-board calibration is not in it, and what else the efuse holds is not mapped | ▼ | = | [p4-wifi](../investigations/p4-wifi.md) c35 c36 |
| 45 | 2.4 GHz access point | one SSID, WPA2 | hostapd F3, three BSS, PMK handed in | `shipped` hostapd 2.12, 11ax on ch6, WPA2-PSK plus PMF, link 0 of ap-mld0 | = | = | [p4-wifi](../investigations/p4-wifi.md) c37 |
| 46 | 5 GHz access point | one SSID, WPA2 and WPA3 | hostapd F3 | `shipped` ch36, 80 MHz (160 with CAC), link 1; a client associated and completed DHCP | = | = | [p4-wifi](../investigations/p4-wifi.md) c38 |
| 47 | 160 MHz | yes | yes, 2402 and 2882 Mbps PHY after the dat fix | `partial` the AP takes 160 MHz and CAC passed; no client-side 160 MHz throughput measured | ▼ | ▼ | [p4-wifi](../investigations/p4-wifi.md) c39 |
| 48 | MLO and 802.11be | wifimgr and libwifiadapter write MldGroup | usable, E1 to E4 measured | `partial` one AP MLD (ap-mld0) with both links from the boot chain; since 2026-11-20 MLO is a document field (`mlo.enabled`) and a band can be turned off; no client association completed in a probe window, and the radio did not probe on the dev.12 unit (`mt7996e: Failed to get patch semaphore`) | ▼ | ▼ | [wifi-dual-band-mlo](../investigations/wifi-dual-band-mlo.md) c40 |
| 49 | WPA3-SAE | yes | hostapd F3 owns the security layer; the V4 audit does not record SAE | `absent` the deployed ap-mld profile is WPA2-PSK plus PMF; SAE needs an openssl-class backend, which the 2026-08 snapshot dropped | ▼ | ? | [wifi-dual-band-mlo](../investigations/wifi-dual-band-mlo.md) |
| 50 | Guest BSS | wifiguest.sh, isolation type 1 and 2 | its own SSID, band and password plus ebtables | `shipped` ap-guest on 2.4 GHz, its own hostapd process and secret, bridged to br-guest | = | = | [ADR-0022](../adr/0022-guest-plane.md) c41 |
| 51 | Mesh and EasyMesh | map_master and map_slave over 1905 | refused, single AP | `refused` one AP, no 1905 stack | ✗ | = | [wifi-dual-band-mlo](../investigations/wifi-dual-band-mlo.md) |
| 52 | Twenty clients for 24 h | field-proven | not measured | `unproven` not attempted | ? | ? | [p4-wifi](../investigations/p4-wifi.md) c42 |
| 53 | WiFi throughput | baseline recorded | baseline captured | `unproven` not attempted | ? | ? | [p4-wifi](../investigations/p4-wifi.md) c43 |
| 54 | WiFi analysis UI | none | channel graph, rating, AP list and time graph on canvas | `refused` not carried over | ✗ | ▼ | [V5_PARITY_MATRIX](V5_PARITY_MATRIX.md) |
| 55 | WiFi control from the browser | yes, a wifimgr page | yes, in the eight-page SPA | `partial` SSID, passphrase, guest SSID, both bands on/off, each band's channel and width, MLO and the guest switch are controls (ADR-0032); a band or MLO change re-runs the AP bring-up. The channel has no live read-back yet (v5wifid has no freq getter) | = | = | [control-plane](control-plane.md) |
## 7. Modem and cellular

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 56 | CCCI enumeration | 15 ttyCMIPC nodes, 21 ccmni devices | the same enumeration | `shipped` 15 nodes with zero holders, 21 ccmni, the dialled one carries traffic | = | = | [p5-modem](../investigations/p5-modem.md) c46 c47 |
| 57 | Modem boot | ccci_mdinit sets the boot data, starts md1 and holds the monitor | the vendor daemon | `shipped` v5mdboot replaces it in the boot path | = | = | [vendor-components](vendor-components.md) c48 |
| 58 | NVRAM readiness marker | nvram_daemon writes the one byte the CCCI daemons gate on | the vendor daemon | `shipped` v5modem-nvram writes it | = | = | [vendor-components](vendor-components.md) c48 |
| 59 | RPC responder | ccci_rpcd_com copies the DRDI records into shared memory | the vendor daemon | `shipped` v5rpcd is the default for the role, promoted on a whole-baseline regression | = | = | [vendor-components](vendor-components.md) c48 |
| 60 | Modem file service | ccci_fsd serves the NVRAM views | the vendor daemon | `partial` v5mdfs serves the measured contract, but a cold boot with it never reaches md1:4, so the vendor binary remains the control | ▼ | = | [vendor-components](vendor-components.md) |
| 61 | MIPC library | libmipc_msg.so | the same library | `shipped` src/libmipc with host tests; AT over MIPC answered on the box | = | = | [p5-modem](../investigations/p5-modem.md) c49 |
| 62 | Data call | mipc_wan_cli drives the MIPC dial | the same vendor client | `shipped` v5modemd owns the dial since 2026-11-12 and returns ifname, address, mask, gateway, DNS and MTU | = | = | [p5-modem](../investigations/p5-modem.md) c50 |
| 63 | SIM identity | yes | AT plus the configuration tree, cross-checked | `partial` AT+CPIN answers READY after CFUN=1; the identity guard is implemented, a full read-back is not exercised | ▼ | ▼ | [p5-modem](../investigations/p5-modem.md) c51 |
| 64 | Registration and signal | yes | 16 neighbours decoded | `shipped` +C5GREG answers 0,1 and `modem.reg` is the modem's own word (home, roaming, searching, denied, none), `modem.registered` the claim (2026-12-03, on the box); +CSQ, the cells (19, serving N79) and the band (N79, 100 MHz, CQI 10) queries answer on NR; CREG and CEREG still answer 0,0 | = | = | [p5-modem](../investigations/p5-modem.md) c52 |
| 65 | SMS | receive and send | receive plus send over AT+EMGS | `partial` the AT channel works; no send path, because CMGS is toxic for ril | ▼ | ▼ | [p5-modem](../investigations/p5-modem.md) c53 |
| 66 | Band lock | libqlril `ql_nw_set_band_mode`, a 168-byte structure | mipc_cellular sends it directly, NR41 and NR79 live | `shipped` v5modemd sends MIPC `0x0433` with the three bitmaps (184 B of aligned TLV), a document field, read back by the modem's result plus the serving band - this modem has no mask getter (measured 2026-11-20) | = | = | [cellular-control](../archive/reference/cellular-control.md) |
| 67 | Cell lock | AT+EMMCHLCK | AT+EMMCHLCK | `shipped` `AT+EMMCHLCK=1,<act>,0,<arfcn>,<pci>,0` per cell, read back with `AT+EMMCHLCK?` (measured: `+EMMCHLCK: 1,11,7,533070,838,0`); exclusive with the band lock | = | = | [cellular-control](../archive/reference/cellular-control.md) |
| 68 | Network mode, SA and NSA | fh_set_endc, ql_nw_set_nr_disable_mode | mipc_cellular endc with automatic re-attach | `shipped` `AT+ERAT=` 19/15/3 for auto/5G-only/4G-only and MIPC `0x042d` 7/3/5 for both/SA/NSA, each read back, with the CFUN 0/1 re-attach the setting needs; `4g_preferred` is not offered (no proven AT value - V4's never worked either) | = | = | [cellular-control](../archive/reference/cellular-control.md) |
| 69 | PLMN scan | RIL_NW_NETWORK_SCAN | ql_nw_network_scan | `absent` | ▼ | ▼ | [modem-api](../archive/reference/modem-api.md) |
| 70 | Traffic accounting and quota | trafficmgr polls /proc/net/dev | ubus traffic_statistics plus daily and monthly limits plus a page | `partial` modem.bearer_rx and bearer_tx are published; no quota, no page | ▼ | ▼ | [modem-api](../archive/reference/modem-api.md) |
| 71 | PIN management | ubus update_pin_info | the same call | `absent` CPIN is read, never written | ▼ | ▼ | [modem-api](../archive/reference/modem-api.md) |
| 72 | Modem stability over 24 h | field-proven | measured | `unproven` not attempted | ? | ? | [p5-modem](../investigations/p5-modem.md) c55 |
| 73 | B2 quarantine budget | at most three vendor processes | not applicable | `shipped` B2 is 0 ([ADR-0053](../adr/0053-modem-vendor-exception-ends.md), 2026-12-03): no process of the boot runs a vendor binary and the image carries none, measured on `alpha.43.dev.4`; the vendor bundle stays on /data as the substitution cell's control | ▲ | · | [vendor-components](vendor-components.md) c54 |
## 8. Management plane

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 74 | Web interface | nginx with a Lua WAF, FastCGI into `webs`, a Vue2 SPA of about 90 components | v3httpd plus an eight-page SPA | `shipped` v5webd plus a fourteen-page SPA, 199,505 B, eight control pages (Home, Uplink, Cellular, WiFi, LAN, QoS, Ports, System) and six data pages | = | ▲ | [ADR-0026](../archive/adr/0026-gui-plane.md) c66 |
| 75 | Sign-in and roles | three user levels, node-level WAF whitelists, a bad-password lockout | one password plus a token | `shipped` one admin password (PBKDF2), an in-memory session, CSRF, a lockout; no roles | ▼ | ▲ | [ADR-0027](../archive/adr/0027-gui-password.md) c67 |
| 76 | Transport security | TLS 1.2 on 443 through nginx | plain HTTP on 80 | `shipped` 443 only, a self-signed leaf minted on the box; cleartext on 443 answers nothing | = | ▲ | [ADR-0028](../archive/adr/0028-gui-tls.md) c67 |
| 77 | HTTP API | CGI endpoints behind `webs` | api.sh, 876 lines | `shipped` 17 REST routes including the v5.control.v1 domains; 409 for a document the box will not consume | = | ▲ | [gui-plane](gui-plane.md) |
| 78 | Languages | zh, en and pl, 20+ resource files | zh only | `partial` en and zh-Hans, 344 and 340 keys | ▼ | ▲ | [gui-plane](gui-plane.md) c66 |
| 79 | Plugins | none; province and operator variants compiled in | a `/plugins.js` injection that adds pages at runtime | `refused` no code reaches the browser: a package is installed over SSH, the page renders only its declared settings and state, and `plugins.js` has no successor | ✗ | ▼ | [ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md) c68 |
| 80 | Remote management | TR-069 CWMP on 30005, a Kaa cloud channel, an NDMP app protocol | none; WAN-side ports dropped | `refused` no ACS, no cloud, no app channel | ✗ | = | [port-surface](port-surface.md) |
| 81 | Configuration backup and restore | cfgmgr export and import | a GUI export | `partial` v5ctl config backup and restore; the browser shows the config and refuses to write it | ▼ | = | [p2-service-plane](../investigations/p2-service-plane.md) c18 |
| 82 | Logs, facts and downloads | a logread page | diag_dump | `shipped` logs, facts, health and doc pages; `?download=1` on logs and facts | = | ▲ | [gui-plane](gui-plane.md) |
| 83 | Writes from the browser | yes | yes | `partial` four control domains plus reboot; nothing has been applied through the browser on the box yet, because the password belongs to the operator | = | = | [control-plane](control-plane.md) |

## 9. Security

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 84 | Shell access | dropbear with password login; telnet behind a switch | key-only SSH | `shipped` key-only, the agent key, a pinned host key, no password path in any tool | ▲ | = | [access](../access.md) c63 |
| 85 | Listening surface | 80, 443, 23, 53, 18996, 18998, 30005, 1900, 5683 and an internal 8840 pair | 80, 22, 53 | `shipped` 21 sockets from three owners, measured 2026-11-20: dnsmasq 18, v5webd 80 and 443, dropbear 22 | ▲ | = | [port-surface](port-surface.md) c64 |
| 86 | SBOM and advisory gate | none | none | `shipped` sources.lock joined against a committed advisory view; an open or unrated advisory fails the gate | ▲ | ▲ | [cve-gate](cve-gate.md) c65 |
| 87 | Credentials in the image | a superadmin constant, a telnet sandbox password, a built-in RSA key | one password | `shipped` one image default built from cred.c that dies at the first sign-in; no provisionable credential means no listener | ▲ | = | [ADR-0027](../archive/adr/0027-gui-password.md) c67 |
| 88 | ADB | adbd over FunctionFS, on by default | a switch, off by default | `refused` absent from the image; enabling it is an architecture decision, not a build flag | ✗ | = | [access](../access.md) c57 |

## 10. Hardware

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 89 | Front-panel LEDs | peripheral plus libLedState | led_mgr v2, absolute levels, self-heal | `shipped` v5led writes absolute levels from bus facts and reads each one back | = | = | [board-facts](board-facts.md) c58 |
| 90 | Fan | a userspace fan controller the device tree names (`lg6851f-fan-control`); the thermal governor is not bound to the fan | fan_mgr with two modes | `shipped` `v5fan` applies a ladder measured on this kernel in two modes - the vendor's five levels and two above them - with its beat, its read-back and its facts on the plane (2026-12-03; on the box since `alpha.43.dev.4`); v5hwmon reads the duty and the tach and judges fan-ok | ▲ | ▲ | [health-plane](../archive/reference/health-plane.md) c59 |
| 91 | Thermal telemetry | thermal_core, MIPC-linked | thermal_zone read | `shipped` 13 zones, hw.temp_max published, one health row | = | = | [board-facts](board-facts.md) c59 |
| 92 | Hardware watchdog | process_check is the watchdog; the WDT is not armed | the same | `partial` `v5wdog.svc` feeds `/dev/watchdog` (`mtk-wdt`, 31 s) based on `v5super`, `v5netd`, and TCP 22 health alongside `rcS` boot arming | = | = | [ADR-0050](../adr/0050-dual-v5-ab-slots.md) c59 |

## 11. Reliability and evidence

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 93 | Crash and incident records | aee plus mdlogger, with dumps | an incident ledger and a diag bundle | `partial` SEV1 and SEV2 rows commit to the state bus; no coredump capture, and the injection campaign is partial | ▼ | ▲ | [ADR-0018](../adr/0018-health-plane.md) c70 |
| 94 | 24 h soak | field-proven | an 8 h hold, 70 minutes before it | `unproven` blocked on a release window; soak_poll.py is ready | ? | ? | [reliability](reliability.md) c31 |
| 95 | Throughput against a baseline | recorded | recorded | `unproven` blocked: no WAN-side peer we control and no iperf3 in the image | ? | ? | [reliability](reliability.md) c32 |
| 96 | Automated tests | none; factory-test residue only | selftest, 50+ assertions | `shipped` 789 host tests, three C suites, twelve gate scripts | ▲ | ▲ | [dev-loop](../runbooks/dev-loop.md) |
| 97 | V4 to V5 cutover | not applicable | not applicable | `refused` V4 is retired (the Lead, 2026-12-03): no migration in either direction and no cutover rehearsal - roadmap C01-C03, P6.10, G7 and M8 are cancelled | ✗ | · | [V5_PARITY_MATRIX](V5_PARITY_MATRIX.md) c72 |

## 12. Not offered, by decision

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 98 | VoIP and SIP | sip, baresip and the SLIC driver chain | refused; no telephone hardware on this variant | `refused` | ✗ | = | [roadmap](../roadmap.md) |
| 99 | Dynamic DNS | four clients | refused | `refused` | ✗ | = | [roadmap](../roadmap.md) |
| 100 | VPN server | strongSwan, xl2tpd and pptpd | refused | `refused` | ✗ | = | [roadmap](../roadmap.md) |
| 101 | Factory test mode | META, slt2 and load_cli | refused; the LK serial entry stays | `refused` | ✗ | = | [access](../access.md) |
| 102 | WiFi roaming accelerator | roaming_accel.ko, ARP injection | refused; one AP, no roaming scene | `refused` | ✗ | = | [wifi-dual-band-mlo](../investigations/wifi-dual-band-mlo.md) |

## 13. Arrived since the inventory was first written

The numbering is contiguous, so a capability that arrives later is
appended here instead of being inserted into the section it belongs to
(the Reset key is hardware; that is rows 89-92).

| # | capability | vendor (RP0103) | V4 | V5 today | V5/vendor | V5/V4 | evidence |
|---:|---|---|---|---|:-:|:-:|---|
| 103 | Reset key | `peripheral` polls the board driver's `IN_SYS_RESET` (pio 110) every 100 ms and sorts a press into four tiers; the DT's own `RESTORE_KEY` (pio 6) has no reader | none | `partial` `v5keyd` reads `KEY_RESTART`: ten seconds ask `v5reset` for the image's defaults, a shorter press only acknowledges itself, a key down at the start is ignored - on the box 2026-11-27 a 6256 ms press only acknowledged and a 10019 ms hold restored the defaults; the stuck-key case and which pad the hole is on are not measured | = | ▲ | [ADR-0043](../adr/0043-reset-key.md) |
| 104 | POWER key | the PMIC's own: a long press is the vendor `powerkey_daemon`'s software shut-off, a hold while off powers on | none | `shipped` in `5.0.0-alpha.40.dev.1` (2026-11-28): `mt6361-pwrkey` polls the MT6361 `PWRKEY` into `KEY_POWER`, `S06v5pmic` loads it and its SPMI controller 4 s into the boot, and `v5keyd` runs `poweroff` after a 4 s hold while a shorter press does nothing; exercised on the box from that image - a 650 ms press, then a hold that shut it down. The PMIC's own hard cut at 8.2 s is measured and the threshold sits under it; unmeasured: how long the stop takes before that cut, and no long soak | = | ▲ | [ADR-0044](../adr/0044-power-key.md), (local workstation capture), (local workstation capture) |

## 14. What the three columns say

**Where V5 is ahead of both.** Signing and anti-rollback in the update
chain; a service plane that names the exact argv it judges; a firewall that
is a model with a diff, not an accumulated ruleset; browser sessions over TLS
with one credential that dies on first use; a control plane whose every write
is verified by the device answer; an SBOM joined to an advisory gate.

**Where V5 is behind V4.** The modem feature surface is the big one: V4
drove band lock, cell lock, SA and NSA switching, a PLMN scan, SMS send, PIN
write and traffic quotas through `mipc_cellular` and AT, and V5 today has the
dial, the AT channel and a read-only fact set. WiFi lost WPA3 when the AP
moved to one MLD process, and the analysis UI did not cross. Everything else
V4 had that V5 does not is either unmeasured (20 clients, throughput, the
24 h soak) or refused on purpose (EasyMesh, QoS, UPnP, the four cloud and
telephony families).

**Where the hardware decides.** No switch, so no `lan1..lan4` on any of the
three; an RTC that restarts at power-on
([rtc-hardware](../investigations/rtc-hardware.md)), so time still arrives
over the air or not at all; no telephone hardware, so the vendor SIP stack
was never alive to begin with.

## 15. How this list stays honest

- Every row cites the file that owns the fact, and the checklist row it joins
  where one exists. `python3 tools/check/capcheck.py` enforces the join rules
  in section 1, that the evidence links resolve, that the numbering is
  contiguous, and that no row claims more than its checklist state allows.
- `python3 tools/check/capcheck.py --stats` prints the count per verdict, per
  domain and per state word. Those counts are deliberately not written here:
  a number in this page would be a second copy of the table.
- This page is a map, not a certificate. It does not move a checklist row,
  it does not reopen the frozen parity matrix, and it does not claim M6.
