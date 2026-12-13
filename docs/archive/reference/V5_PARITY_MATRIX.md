# V5 Parity Matrix (frozen baseline, 75 rows)

> **Retired on main (2026-12-13).** Authoritative copy: branch `release/5.0` at `docs/reference/V5_PARITY_MATRIX.md`.

> Status: **frozen for v5.0.0-alpha.7** by Lead-signed acceptance, **extended
> by rows 73/74 at the v5.0.0-alpha.29 release review** (2026-11-18,
> Lead-signed) **and by row 75 on 2026-12-03 by Lead direction**; M6 is not
> claimed. Row 3's target follows
> [ADR-0050](../adr/0050-dual-v5-ab-slots.md) since 2026-12-02.
> **Reading this table today:** it is frozen at alpha.7 and judges V4 against
> V5 *targets*. For the current three-way view - the vendor image, V4 and V5
> today - read [the capability inventory](capability-inventory.md), whose rows
> cite the checklist and the owning file; where the two disagree about today,
> the inventory and the checklist win, and this table keeps its value as the
> frozen baseline.
>
> V4 facts come only from [the baseline snapshot](../archive/reference/baseline-v4.md),
> [the binary inventory](../archive/reference/binary-inventory.md) and [the config matrix](config-matrix.md).
> V5 facts come only from the night-window investigations linked below. Nothing
> here claims M6 completion: `must` coverage is not yet 100% and weighted
> should/nice is not yet >=90%. Alpha.7 freezes the 72-row inventory with
> planning weights and explicit hardware/time exceptions; M6 remains open.

> **Correction 2026-11-16 (read-only device probe).** Two cells carried a V4 or
> exception claim the hardware does not support. There is no Ethernet switch on
> this board: the DTS describes an empty `mdio-bus`, the vendor `gsw@0` node
> never binds, a 27-address scan of the switch bus times out, and `br-lan` has
> always been built over two MACs ([E10](../investigations/dsa-an8855.md),
> [checklist row 30](checklist-state.tsv)). Rows 29 and 30 are corrected in the
> table below;
> their IDs, classes and weights are unchanged, so the 72-row inventory and the
> checklist join are unaffected. Rows 48 ("0->3->5, nvram_init missing") and 50
> ("no data call") describe the alpha.7 measurement, not today: the 2026-11-16
> probe found the modem at `md1:4` with a bearer up. Current state is the
> [checklist](checklist-state.tsv)'s; this table stays the frozen baseline.

> **Inventory extension 2026-11-18.** Rows 73 and 74 are the first additions
> since the alpha.7 freeze: they are V5 *extension* capabilities with no
> vendor counterpart (the vendor firmware runs no OpenWrt applications
> either), added by Lead direction under
> [ADR-0024](../archive/adr/0024-openwrt-package-source.md) and were signed at the
> v5.0.0-alpha.29 release review (2026-11-18). Rows 1..72 are untouched.

> **Inventory extension 2026-12-03.** Row 75 is the second addition since the
> alpha.7 freeze: the stock ↔ V5 round-trip tools, again a V5 *extension*
> capability with no vendor counterpart (the vendor image is never left, so
> it carries no such tool), added by Lead direction under
> [ADR-0051](../adr/0051-stock-v5-round-trip.md) on the day both directions
> were walked on the box. Rows 1..74 are untouched.

> **Scope decision 2026-12-03.** Row 72, the V4 ↔ V5 cutover, is not to be
> built - the Lead's decision, V4 being retired. It is the first must row
> closed by decision rather than by work: the row keeps its id, class and
> weight as the frozen baseline's record, its exception cell says so, and the
> [checklist](checklist-state.tsv) row is `na` with the reason. A must row at
> `na` is closed for every gate the checklist judges
> ([charter](../charter.md) 5.1).

> **Scope decision 2026-12-03, the second.** Row 4, a recovery initramfs
> that restores from a `/data` rollback, is not to be built either - the
> Lead's decision, on the same terms. Since
> [ADR-0050](../adr/0050-dual-v5-ab-slots.md) the box has two V5 slots and
> recovery is the peer slot: a boot that hangs three times is started on
> the other at the fourth attempt, a trial that does not hold returns by
> itself, and `v5slot` and `lk_flash` are the way in when neither boots.
> There is nothing for an initramfs to roll back to. Its exception cell
> says so and the [checklist](checklist-state.tsv) row is `na`.

## Columns

| column | meaning |
|---|---|
| feature | capability being judged |
| V4 status | observed V4 behaviour (baseline) |
| V5 target | intended V5 behaviour |
| class | must / should / nice |
| weight | 1 (must), 0.5 (should), 0.2 (nice) - placeholder |
| test case | acceptance reference |
| V5 evidence | investigation / test matrix pointer |
| exception | known gap or Lead-signed exception |

## Matrix

| # | feature | V4 status | V5 target | class | weight | test case | V5 evidence | exception |
|---:|---|---|---|---|---:|---|---|---|
| 1 | Boot: A/B slots | A active, B fallback (p38/p39) | same + LK bootctrl only via p1@2061 | must | 1 | B01/B02 | p0-close-2026-11-08.md | TRY_A cleared only after four-fold gate |
| 2 | Boot: 10 cold starts | V4 baseline captured | 9/10 boots | must | 1 | B01 | p1-firstboot-2026-11-08.md | the 10-cold-start campaign has not been run; it is automatable since 2026-11-14 (power-cycle) |
| 3 | Boot: the running slot's rootfs and B0 stay untouched | p39 f0755929 | the running slot's rootfs and the B0 partitions unchanged after every session; `p39` is V5 slot B's rootfs since [ADR-0050](../adr/0050-dual-v5-ab-slots.md) | must | 1 | B05 | ab-slot-serial-free-audit-2026-12-02.md | the target was "p39 invariance" until ADR-0050 rewrote it (2026-12-02) |
| 4 | Boot: recovery initramfs | vendor LK raw shell | recovery from /data rollback | must | 1 | B03/B06 | p0-night-2026-11-08.md | Lead decision 2026-12-03: not to be done - recovery is the peer slot (ADR-0050); checklist `na` |
| 5 | Boot: TRY_A clear | vendor S99zmtk_boot_done | S98v5boot four-fold gate | must | 1 | B05 | runtime device boot.log | cleared 0f0101->0f0001 |
| 6 | Kernel: version | 5.15.134 aarch64 | 6.18.44-v5 aarch64 | must | 1 | R2 | p1-kernel-2026-11-08.md |  |
| 7 | Kernel: full config | stock vendor config | dev/prod fragments, fail-closed merge | must | 1 | R2 | config-matrix.md |  |
| 8 | Kernel: DTS/DTB | stock gsw/mt753x | source-controlled DTS + AN8855 DSA | should | 0.5 | H01 | dsa-an8855.md | DTB patch signed but NOT flown (no cold boot) |
| 9 | Kernel: modules | 19 fhdrv + 14 vendor WiFi .ko | source-built mt76/mt7996e modules | must | 1 | X04 | p4-wifi.md | vendor .ko = 0 |
| 10 | BusyBox: applets | vendor full set | 417 applets static aarch64 | must | 1 | R2 | p1-skeleton-2026-11-08.md | the `ip` applet is off on purpose since 2026-11-18 (iproute2 6.18.0 owns `ip`) |
| 11 | Rootfs: size | p26 128 MiB squashfs | <=128 MiB with 10% margin | must | 1 | P02 | config-matrix.md | v2 5.96 MiB |
| 12 | Boot image: size | p25 32 MiB | <=32 MiB with 10% margin | must | 1 | P02 | p1-kernel-2026-11-08.md |  |
| 13 | Init: process 1 | procd/OpenWrt | BusyBox init + v5super (ADR-0005) | must | 1 | S01 | 0005-service-supervisor.md | procd deferred, not replaced |
| 14 | Service: state bus | vendor ubus/state | v5state schema v1 atomic publish | must | 1 | S02 | p2-service-plane.md | device 3-service runtime verified |
| 15 | Service: log bus | syslog/vendor | v5.log.v1 JSONL + important sink + 24 MiB rotation + spool/watermark | must | 1 | S03/S05 | logging.md | logs --stats loss counters; host spool/stream/over-long cases |
| 16 | Service: health | vendor watchdog | v5health L1/L2/L3 exact argv | must | 1 | S01 | RUNTIME_P2_RESULT.md | self-judgement readiness loop OPEN |
| 17 | Service: supervisor | procd | v5super respawn/backoff/SIGHUP | must | 1 | S01 | p2-service-plane.md | kill -9 respawn observed |
| 18 | Service: config | UCI | v5cfg versioned atomic + backup | should | 0.5 | S04 | p2-service-plane.md | schema file informational only |
| 19 | Service: ctl | vendor CLI | v5ctl status/restart/logs/diag | should | 0.5 | S01 | p2-service-plane.md | no client auth yet |
| 20 | Judgment discipline | vendor pgrep-style checks | full set, exact argv, self-exclusion | must | 1 | S01 | p2-service-plane.md |  |
| 21 | Net: netlink single writer | netifd | v5netd raw rtnetlink | must | 1 | N01 | p3-network-skeleton.md | 15/15 apply converged on device |
| 22 | Net: nftables model | iptables/vendor | v5nft table/chain/rule renderer | must | 1 | N02 | p3-network-skeleton.md | nft binary not packaged |
| 23 | Net: NAT/masquerade | vendor HNAT | nft NAT + conntrack | must | 1 | N02 | p3-network-skeleton.md | blocked on nft package |
| 24 | Net: DHCP/DNS | dnsmasq | v5dhcp config generator | must | 1 | N01 | p3-network-skeleton.md | dnsmasq not packaged |
| 25 | Net: port mapping/DMZ | vendor | v5nft dnat model | should | 0.5 | N02 | p3-network-skeleton.md |  |
| 26 | Net: IPv6 RA/DHCPv6/ULA | vendor | v5netd v6 | must | 1 | N04 | p3-network-skeleton.md | P3.4 open |
| 27 | Net: IPv6 PD | vendor | stretch | nice | 0.2 | N04 | roadmap.md | explicit non-goal for M3 |
| 28 | Net: multi-WAN failover | vendor | v5wan fwmark + probe | must | 1 | N03 | p3-network-skeleton.md | plan only |
| 29 | Net: guest isolation | vendor | bridge/VLAN + nft | must | 1 | N05 | p3-network-skeleton.md | no switch on this board (dsa-an8855 E10), so this is a VLAN/nft design, not a DSA port split |
| 30 | Net: wired LAN | two MACs, no switch | eth0 as the LAN port, eth1 as the uplink | must | 1 | N01 | dsa-an8855.md | no AN8855 on this board (dsa-an8855 E10); both ports pass traffic since alpha.17.dev.2 |
| 31 | Net: 24h reliability | vendor | R3 three-tier client-side | must | 1 | N06 | roadmap.md | blocked: a 24 h window on the shipped image (method and acceptance in [checklist-state](checklist-state.tsv) row 31) |
| 32 | Net: throughput >=80% baseline | baseline captured | NAT iperf3 | must | 1 | N06 | performance-baseline.md | blocked: no WAN-side peer we control and no iperf3 in the image (method in [checklist-state](checklist-state.tsv) row 32) |
| 33 | Net: uplink interface freeze | vendor plugins.js | uplink.json + plugin package | must | 1 | G03 | roadmap.md | done 2026-12-05: ADR-0054 replaced the AUTHD_CMD program with a confined Lua package; the old path is deleted |
| 34 | WiFi: driver | mt_wifi7 vendor | mt76/mt7996e source | must | 1 | W01 | p4-wifi.md | module stack loads |
| 35 | WiFi: firmware mapping | stock WIFI_MT7992_* | official _23 blobs + B0 hashes | must | 1 | W01 | p4-wifi.md | mapping solved, probe 440ms |
| 36 | WiFi: EEPROM/calibration | vendor | variant-correct efuse | must | 1 | W01 | p4-wifi.md | done 2026-12-07: per-board factory calibration (`fh_data:/wlan/e2p`, 7,680 B, `0x7992`, ext FEM, 45 B unit trim over stock `/etc/e2p`) loaded via `v5wifi-eeprom.sh` + `firmware_class.path` with built-in fallback ([p4-wifi.md](../investigations/p4-wifi.md) E16) |
| 37 | WiFi: 2.4G AP | vendor | hostapd WPA2 | must | 1 | W02/W03 | p4-wifi.md | no phy, not reached |
| 38 | WiFi: 5G AP | vendor | hostapd WPA3 | must | 1 | W02/W03 | p4-wifi.md | no phy, not reached |
| 39 | WiFi: 160MHz | vendor | capability matrix | should | 0.5 | W04 | p4-wifi.md | DFS-bound |
| 40 | WiFi: MLO/802.11be | vendor MLO | explicit unavailable/exception | nice | 0.2 | W04 | p4-wifi.md | mt76 lacks vendor MLO events |
| 41 | WiFi: guest BSS | vendor | isolated BSS | should | 0.5 | W03 | p4-wifi.md | not attempted |
| 42 | WiFi: 20 clients/24h | vendor | W05 | must | 1 | W05 | p4-wifi.md | not attempted |
| 43 | WiFi: throughput | baseline pending | W06 >=80% | must | 1 | W06 | p4-wifi.md | not attempted |
| 44 | WiFi: vendor exception | B1 bundle available | one R1 exception, Lead-signed | nice | 0.2 | X04 | 0004-vendor-wifi-exception.md | not enabled |
| 45 | Modem: CCCI/DPMAIF | kernel built-in | 6.18 ECCCI + CCMNI | must | 1 | M01 | p5-modem.md | kernel port map observed |
| 46 | Modem: ttyCMIPC ports | 15 nodes | same enumeration | must | 1 | M01 | p5-modem.md | 15 nodes, 0 holders |
| 47 | Modem: ccmni | 21 devices | same + netlink addressing | must | 1 | M01/M03 | p5-modem.md | 21 down, no data call |
| 48 | Modem: md1 boot | ccci_mdinit | V5-owned boot or B2 quarantine | must | 1 | M01 | p5-modem.md | 0->3->5, nvram_init missing |
| 49 | Modem: MIPC library | libmipc_msg.so | src/libmipc source | must | 1 | M01 | p5-modem.md | 161 host checks |
| 50 | Modem: data call | mipc_wan_cli | v5modemd act/deact | must | 1 | M03 | p5-modem.md | md1:4 reached; no data call (RF rails) |
| 51 | Modem: SIM/IMSI/ICCID | vendor | read-only API | should | 0.5 | M02 | p5-modem.md | identity guard implemented |
| 52 | Modem: registration/signal | vendor | cells/band query | must | 1 | M05 | p5-modem.md | query decoder host-tested |
| 53 | Modem: SMS | vendor AT | AT channel | should | 0.5 | M06 | p5-modem.md | CMGS toxicity noted |
| 54 | Modem: B2 quarantine | <=3 | ccci_mdinit/fsd/rpcd | must | 1 | SC-1 | p5-modem.md | Lead decision 2026-12-03: B2 is 0 - ADR-0053; checklist `done` |
| 55 | Modem: 24h stability | vendor | M07 | must | 1 | M07 | p5-modem.md | not attempted |
| 56 | USB: RNDIS gadget | vendor | configfs NCM/ECM (RNDIS selectable) | should | 1 | U01/U02 | usb-capability.md | done end to end over A-to-C: host enumerates, ICMP+SSH cross the cable (E13) |
| 57 | USB: ADB | optional | dev-only, prod asserts absent | nice | 0.2 | U02/X03b | access.md | deferred |
| 58 | HW: LED/fan | vendor GPIO | v5led/v5fan readback | should | 0.5 | H01 | roadmap.md | P6.2 open |
| 59 | HW: thermal/watchdog | vendor | hwmon config | must | 1 | H02 | config-matrix.md | config only |
| 60 | Time: NTP/unsync | vendor | v5time no fake date | should | 0.5 | T01 | roadmap.md | P6.3 open |
| 61 | Update: signed A/B | vendor | v5updater p25+p26 + anti-rollback | must | 1 | G04 | roadmap.md | P6.4 open |
| 62 | Update: recovery verify | vendor | recovery signature check | must | 1 | G04 | roadmap.md | done 2026-12-07: all 5 serial-free recovery nets verified on hardware (Preloader 3-fail, v5trial rollback, 3-panic budget, usb0 OOB SSH + WPS boot key, RESET pinhole boot key on `5.0.0-alpha.48.dev.2`) |
| 63 | Security: SSH key-only | password dropbear | key-only + host key pin | must | 1 | X02 | access.md | no password path anywhere since 2026-11-18, push.py included |
| 64 | Security: port surface | vendor | X01 allowlist | must | 1 | X01 | roadmap.md | audited 2026-11-18: 19 sockets, 2 owners, no WAN bind (port-surface.md) |
| 65 | Security: SBOM/licence | none | SBOM + CVE scan | must | 1 | X05 | legal-review.md | sbom.py exists |
| 66 | GUI: basic pages | vendor web | v5webd SPA | must | 1 | G01 | archive/adr/0026-gui-plane.md | 2026-11-19: v5webd + SPA live on the box (overview/WAN/LAN/forwards-read/facts/doc/settings/logs/system) over https://192.168.9.1/ (ADR-0028), signed in with the admin password (row 67); image drill green 2026-11-19 on alpha.33.dev.1 (33/33 health rows), forwards edit waits on row 25 |
| 67 | GUI: API auth | vendor | unauthenticated denied | must | 1 | G02 | archive/adr/0027-gui-password.md | 2026-11-19: one admin password (PBKDF2 record) + memory Secure session + CSRF over TLS 1.2+ with a self-signed leaf the box mints (ADR-0028; cleartext on 443 answers no HTTP); the image default opens only the change form (403 password_change_required) and dies at the first write; no provisionable credential = no listener; 401/403/421/429 proved (87 core + 42 credential + 27 TLS + 63 socket checks, and the box), and the image's own first run was proved on alpha.33.dev.1 with a pinned client |
| 68 | GUI: plugins | vendor plugins.js | isolated/authorised | should | 0.5 | G03 | archive/adr/0026-gui-plane.md | 2026-12-05: no plugin code reaches the browser; the WAN page renders the selected package's declared fields and the link's state, installation stays an SSH action (ADR-0054); image drill green 2026-11-19 (alpha.33.dev.1), the package form proved on the real wire 2026-12-05 |
| 69 | Reliability: state <=3s | vendor | detect/publish/render <=1s each | must | 1 | S02 | p2-service-plane.md | host measured, device partial |
| 70 | Reliability: fault injection | vendor | 30 injections | must | 1 | P6.7 | p2-service-plane.md | S01/S02 partial |
| 71 | Soak: 30 days | vendor | Z01 | must | 1 | Z01 | roadmap.md | not started |
| 72 | Cutover: v4/v5 migration | vendor | C01/C02/C03 | must | 1 | C01 | roadmap.md | Lead decision 2026-12-03: not to be done - V4 is retired; checklist `na` |
| 73 | OpenWrt: package and library plane | not in vendor image | standard components source-built from pinned OpenWrt sources | should | 0.5 | O01 | archive/adr/0024-openwrt-package-source.md | extension row (ADR-0024), not vendor parity |
| 74 | OpenWrt: application compatibility | not in vendor image | musl dynamic runtime + libubox/libubus/libuci + supervised ubusd, proven by an admitted application | should | 0.5 | O02 | archive/adr/0024-openwrt-package-source.md | extension row (ADR-0024); no netifd/procd/LuCI; urngd is the first application through the five rules (openwrt-first-app-urngd.md) |
| 75 | Stock round trip: V5 to stock and back | changed the rootfs only (p26, boot image untouched); no round trip on record | a verified copy of every byte before any write destroys it; V5 → stock over SSH, serial only when SSH cannot reach the box; stock → V5 by the serial console, then SSH; both settings sets come back | should | 0.5 | RT01: one round trip on the box | adr/0051-stock-v5-round-trip.md | extension row (ADR-0051), not vendor parity; the serial fallback and a first install without a return ticket are not walked on the box yet |

## Measurement and long-run must rows

The must rows whose capability works on the box and whose acceptance is a
quantity over time, load or repetitions. The charter's beta criterion
([charter](../charter.md) section 5.1, 2026-12-03) judges every other must row
as functional, and a must row that is not in this table is functional - the
default fails closed. `tools/checklist/checklist.py check` prints both groups
while they are open.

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

## Gate status (honest)

- must rows with device evidence: boot/p39/gate, kernel config, BusyBox,
  P2 service plane (3 services via runtime overlay), P3 netlink single
  writer, P4 firmware mapping, P5 CCCI enumeration/MIPC host tests.
- must rows still open: wired LAN, WiFi AP, modem data call, nft/dnsmasq
  packaging, IPv6 RA, NAT throughput, GUI, signing, 30-day Soak.
- must rows closed by decision, not by work: cutover (row 72, `na` since
  2026-12-03 - V4 is retired) and the recovery initramfs (row 4, `na` since
  2026-12-03 - recovery is the peer slot).
- functional must rows at the beta gate, updated 2026-12-07: of the five open
  (4, 36, 52, 54, 62), row 4 and row 54 closed 2026-12-03, row 52
  (registration) closed on `alpha.43.dev.5`, row 36 (EEPROM) closed
  2026-12-07 on `alpha.48.dev.1` ([p4-wifi.md](../investigations/p4-wifi.md) E16),
  and **row 62 (recovery verify)** closed 2026-12-07 on `alpha.48.dev.2`
  after live verification of `usb0` OOB SSH, physical `WPS` boot-key slot
  switching, and physical `RESET` boot-key factory reset (`S08v5reset` fixed
  with `--yes` and 3-flash LED acknowledgements). **Beta gate functional
  `must` rows open: 0.**
- **M6 is NOT reached.** Do not mark must=100% or weighted >=90%.
- The 72-row inventory is frozen for alpha.7 by Lead-signed acceptance in
  the release notes. A second delta review remains required before M6.
  See p2-acceptance.md, p3-acceptance.md, p4-decision.md and p5-decision.md.
