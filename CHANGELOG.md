# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [6.0.0-alpha.13] - 2026-12-29

- **V6 alpha.13 checkpoint (`6.0.0-alpha.13`)**: Completes four incremental, A/B-verified, non-security-impacting performance optimization batches (`#183`) spanning userspace tuning, Wi-Fi 7 WED1 AP-RRO hotpath, wired `mtk_eth` NAPI/GRO coalescing, and MT6990 PSCI `cpuidle` + `CONFIG_HZ=250`, leaving `config-6.18-hardening.fragment` untouched. Live-verified and committed on Slot A `6.0.0-alpha.13.dev.5` (Slot B retains `6.0.0-alpha.13.dev.4`, `boot_audit` 12/12, `lg6151m-health` 10/10, clean `dmesg`).
- **Batch 1 — Userspace & system tuning (`#183`)**:
  - Extended wireless RPS in `lg6151m-irq` to `phy*-sta*` (`rps_cpus=e`, `rps_flow_cnt=0`), disabled `net.ipv4.tcp_slow_start_after_idle` in `99-lg6151m-perf.conf`, raised default `dnsmasq` cache size to `8192` in `10-lg6151m-defaults` (preserving custom values), replaced the 15 s polling `usb_watch` loop in `lg6151m_usb` with event-driven procd/net hotplug (`20-lg6151m-usb`), and enabled `noatime` on ext4 `/data` and `/overlay` mounts (`81_lg6151m_overlay`).
- **Batch 2 — Wi-Fi 7 WED1 AP-RRO hotpath (`#183`, `9878`)**:
  - Serialized `MTK_WED_EXT_INT_MASK` via `hw->ext_int_lock` and masked `WPDMA_MID_RDY` while the AP-RRO tasklet polls (NAPI-style W1C ACK + unmask + `MIOD_CTRL3` recheck), replaced the 1024x8 BA timeout scan with an `active_ba` list and strictly on-demand 10 ms timer (idle CPU3 `TIMER` softirq `-62.7%`), and added a Connac3 RXD3 checksum fast path skipping DRAM ethertype peeks on PPE-eligible IPv4/IPv6 TCP/UDP frames (`rxd_csum_fast` 100% of PPE-eligible packets under Wi-Fi 7 stress, `rx_pkts/irq_cnt` `1.21-1.48 -> 2.29`, zero stalls/drops).
- **Batch 3 — Wired `mtk_eth` datapath (`#183`, `9879`)**:
  - Enabled `gro_flush_timeout = 20000 ns` and `napi_defer_hard_irqs = 2` on MT6990's shared `dummy_dev` for RX coalescing while completing `mtk_napi_tx()` via `napi_complete(napi)` so hardware `tx_dim` governs QDMA TX completion directly (`eth_rx_irq` `-95%` on 1G UL / `-65%` on DL, `UL-4` CPU `28.4% -> 21.8-22.3%`).
- **Batch 4 — PSCI CPUIdle (`teo`) & `CONFIG_HZ=250` (`#183`)**:
  - Enabled `CONFIG_CPU_IDLE=y`, `CONFIG_ARM_PSCI_CPUIDLE=y`, `CONFIG_CPU_IDLE_GOV_TEO=y` (`# CONFIG_ARM_PSCI_CPUIDLE_DOMAIN is not set`) backed by `mtk-clkevt` broadcast clockevent, switched kernel tick from `HZ=100` to `HZ=250` (with `CONFIG_NO_HZ_IDLE=y`, `netdev_budget_usecs=8000`), and updated `docs/hardware/mt6990-errata.md`.
- **Live verification (`6.0.0-alpha.13.dev.5`, Slot A, committed; Slot B retains `dev.4`)**:
  - Warm reboot `39.3 s`, `boot_audit` 12/12 OK, `lg6151m-health` 10/10 OK, zero `dmesg` errors; steady-state idle thermal `50.05 C -> 45.20-45.70 C` (`-4.4` to `-4.9 C`, fan off); pure Ethernet `DL-4 947.72 Mbps` (`CPU 31.7%`) / `UL-4 946.04 Mbps` (`CPU 21.9%`, 4-core `20-24%` balanced); idle Ethernet ping `0.513/0.896/1.611 ms` (0% loss); `HZ=250` confirmed (`jiffies_2s=502`).

## [6.0.0-alpha.12] - 2026-12-29

- **V6 alpha.12 checkpoint (`6.0.0-alpha.12`)**: Completes the full four-batch hardware driver layer cleanup (`#176`–`#179`), fixes single-wiphy multi-radio 5 GHz relay STA cross-band roaming onto 2.4 GHz (`#180`), and closes all physical-bench case I/O verifications with a distilled hardware facts reference (`#181`). Live-verified on `6.0.0-alpha.12.dev.8` (Slot B, committed, `boot_audit` 12/12, `devices_deferred=0`, clean `dmesg`).
- **Driver cleanup Batch 1 (`#176`)**:
  - Removed legacy `CONFIG_HW_NAT` / `9840` / `foe_hook` / `ra_nat` / `9830` dead code and wired `dpmaif` directly to `ccmni_mdma_ppe_rx()` while preserving unconditional `HNAT_INFO_HOST` ring recycling.
  - Removed vestigial `mt6990_tx_reclaim`, `tx_orphan_once`, `mt6990_dl_stall_kick`, and `LDVT` stubs, trimmed non-board kernel configs, and switched `ccci_poll1` (`9897`) to `schedule_timeout_idle()` (eliminating the permanent false `+1.0` idle load average).
- **Driver cleanup Batch 2 (`#177`)**:
  - Fixed `imp_iic_top_wrap` dual-window MMIO (`0x11d44000`/`0x11ed2000`), migrated `sgmii_phy0`/`sgmii_phy1` power control to `scpsys`/`pm_runtime`, resolved 9 of 12 orphan clocks (leaving only the 3 ATF/preloader DRAM clocks), enabled full `mmc0` CQHCI runtime PM (removing the last `GENPD_FLAG_ALWAYS_ON` domain), marked hardware-active clocks `CLK_IS_CRITICAL`, disabled 11 unbound `scpsys` consumer DT nodes (`state_synced=1`), and removed `clk_ignore_unused` and `fw_devlink=off` from `bootargs`.
- **Driver cleanup Batch 3 (`#178`)**:
  - Disabled dead non-MT6990 drivers (`CONFIG_ARM_MEDIATEK_CPUFREQ`, `CONFIG_ARM_MEDIATEK_CCI_DEVFREQ`), trimmed 354 dead lines from `soc_temp_lvts.c`, disabled unpopulated `pwmleds` (`devices_deferred=0`), and reclaimed `15.75 MiB` of `no-map` DRAM (`wocpu0..2_emi` + `wocpu_data`), raising `MemTotal` to `1,752,804 kB`.
- **Driver cleanup Batch 4 (`#179`)**:
  - Added minimal `mt6361-core` MFD and `mt6361-regulator` (`LDO27`/`vusb` at `0x0864`), converted `mt6361-pwrkey` to a platform driver, and retired the `mtu3` `vusb33` fallback.
  - Enabled hardware CPUFreq DVFS (`CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y` + `schedutil`, 16 OPPs `430 MHz`–`2.20 GHz`), switched `mtk-devinfo` to `subsys_initcall`, excluded colliding `kmod-gpio-button-hotplug`, fixed `mtk_eth_soc` `%pM` logging, added `device_type = "pci"` to PCIe nodes, lowered `medmcu` enable log to `pr_info`, and gated routine 10 s CCCI traffic dumps behind default-off module params.
- **Single-wiphy multi-radio Wi-Fi relay band lock & MLO self-healing (`#180`)**:
  - Added `openwrt/target/wifi-scripts/supplicant-network-freq-list.patch` to emit per-network `freq_list` inside `network={ ... }` for non-MLO STAs so `wpa_scan_res_match()` never matches cached 2.4 GHz BSSes on a 5 GHz relay STA.
  - Added defense-in-depth band verification in `lg6151m-wifi-relay` `probe_sta_assoc()` and degraded-MLO link recovery (`< 2` active links for `>= 25 s`, `90 s` cooldown).
- **Physical-bench I/O closeout & errata rewrite (`#181`)**:
  - Verified `RESET` hole on `pio 110` (`RESET_KEY`), `POWER` short press via `mt6361-core`/`mt6361-pwrkey`, unwired EVB LED channels (`pio 4`/`18`/`19`), 16-pin USB 2.0-only Type-C receptacle, bottom-edge front-to-back layout (`SIM` -> `USB-C` -> `RESET`), and original `12 V 2.5 A` (`5.5x2.1 mm`) DC adapter.
  - Removed unwired EVB `button0` (`RESTORE_KEY`) and `led0`/`led2`/`led3` from the board DTS, updated `docs/reference/board-io-registry.md`, and rewrote `docs/hardware/mt6990-errata.md` to contain only established hardware and driver facts.
- **Live verification (`6.0.0-alpha.12.dev.8`, Slot B, committed; Slot A retains `dev.7`)**:
  - Boot `39.3 s`, `boot_audit` 12/12 OK, `devices_deferred=0`, `gpio-keys` (`pio 1` + `pio 110`) and `gpio_leds` (8 verified case channels) clean, `ap-mld0` dual-band MLO (`2412 MHz` + `5785 MHz`) and `phy0.1-sta0` (`5785 MHz`) UP.

## [6.0.0-alpha.11] - 2026-12-28

- **V6 alpha.11 checkpoint (`6.0.0-alpha.11`)**: Completes the V6 overlay root-cause audit remediation (`#168`–`#174`), covering kernel/overlay hygiene, modem crash recovery, default-off self-healing switches, USB gadget `force-VBUS`, MT6990 TX VLAN HW offload, `clk_summary` bus-hang root-cause fix, SPMI VLP clocks, MD regulator init hardening, full 22-domain MT6990 `scpsys` power-domain modeling (`SYM-05`), and independent post-fix review follow-ups (`RV-01`..`RV-11`). Live-verified on `6.0.0-alpha.11.dev.6` (Slot A, committed & reboot-verified, `boot_audit` 12/12, `lg6151m-health` 10/10 ok, zero `dmesg` errors).
- **Overlay hygiene, SLUB backport & LuCI decoupling (`#168`)**:
  - Removed shadowed kernel headers, fixed the SLUB `alloc_empty_sheaf()` `__GFP_NOFAIL` handling, tightened `v6_prepare_tree.sh` `--verify` / `copy-dir` collision checks, and decoupled LuCI login plugin selectors from specific themes.
- **Modem crash recovery, flight-mode control & band inference (`#169`, `#174`)**:
  - Added crash-recovery handoff hook (`lg6151m-md-recovered`), timestamped crash snapshots (`log_size=1024`), `MODEM_SIM_BUSY` handling, carrier-based `wwan0` checks, automatic `CFUN=0` recovery, and neighbor cell band inference.
  - Added `lg6151m-modemd flight-mode <on|off|status> [--persist]` (`RV-04`) with runbook docs and host CLI tests; verified B20/n20 DL ARFCN ranges against 3GPP TS 36.101/38.104 and locked them in unit tests (`RV-08`).
- **Self-healing switches, USB gadget & WED/mt76 hardening (`#170`, `#174`)**:
  - Gated proactive `mt6990_tx_reclaim` (keeping `mtk_tx_timeout()` drained-ring reclaim active, `RV-02`) and `mt6990_dl_stall_kick` behind default-off sysfs switches; restored `mtu3` `force-VBUS` register programming after `mtu3_csr_init()` (`SYM-11`); scoped inverted IDDIG polarity to MT6990; hardened WED/AP-RRO and `mt76`.
- **TX VLAN offload, `clk_summary` guard, SPMI clocks & MD regulators (`#171`, `#172`, `#174`)**:
  - Implemented MT6990 `NETSYS_V2` descriptor TX VLAN insertion (`SYM-01`, removing workaround patch `9871`) and guarded `msdc0`/`msdc1`/`ssusb`/`ssusb_phy` clock gates plus `clk-gate` error propagation to resolve the `clk_summary` bus hang (`SYM-06`), with `pr_err_once()` logging on syscon lookup failure (`RV-09`).
  - Added required SPMI VLP clock tables in `spmi-mtk-pmif.c` (`SYM-02`) and explicit `.optional` flags plus bounded `-EPROBE_DEFER` retries for MD regulators (`SYM-04`).
- **Full 22-domain MT6990 `scpsys` power domains (`#173`)**:
  - Replaced all 14 `scpsys_power_noop` stubs in `9808` with real register, SRAM, clock, and bus-protection modeling across all 22 domains, wired all 5 stock subdomain edges, marked 5 skip-list domains `MTK_SCPD_KEEP_DEFAULT_OFF`, bound `ethernet@15100000` to `MT6990_POWER_DOMAIN_NET`, and retained `GENPD_FLAG_ALWAYS_ON` solely on `msdc` (due to `mmc0` `supports-cqe`).
- **Audit review polish & patch hygiene (`#174`)**:
  - Made `verify_kernel_files_shadow()` select the kernel tarball deterministically via `sources.lock` / `target/linux/generic/kernel-6.18` / `sort -V` with skip logging (`RV-01`), required matching EC keypairs in `is_openwrt_apk_build_key()` (`RV-10`), and regenerated `9819`/`9857`/`9865`/`9873`/`9877`/`9885` so all 45/45 MT6990 overlay patches apply with zero fuzz and zero rejects on `linux-6.18.68` (`RV-06`, `RV-11`).
- **Live verification (`6.0.0-alpha.11.dev.6`, Slot A, committed & reboot-verified)**:
  - Boot `78.5 s` (reboot `80.7 s` with new `boot_id`), `boot_audit` 12/12 OK, `lg6151m-health` 10/10 ok, `dmesg` zero `BUG`/`WARNING`/`Call Trace`/`bus prot` timeouts.
  - `pm_genpd_summary` 11 `on` / 11 `off-0`; `eth0`/`eth1` UP with `tx-vlan-offload: on` and `mt6990_tx_reclaim=N`; `clk_summary` readable (`454` lines, `11230000.mmc` `suspended`, `peri_syscon_err=0`); `flight-mode` CLI lifecycle verified and cleared; modem `md1:4`, `+CFUN: 1`, `+CPIN: READY`, `+CSQ: 21, 99`, `wwan0` ping 2/2 0% loss; Wi-Fi `ap-mld0`/`phy0.1-sta0` UP; USB gadget `configured` (`usb0` UP in `br-lan`).

## [6.0.0-alpha.10] - 2026-12-27

- **V6 alpha.10 checkpoint (`6.0.0-alpha.10`)**: Fixes LuCI cache-busting and live wireless status reporting (`#163`, `#164`), adds a zero-dependency LAN speedtest with MT6990 4-ring PDMA HWRSS (`#165`), and completes per-ring HWRSS lock/DIM, PDMA `page_pool`, IPv6/`notrack` speedtest polish, and WED AP-RRO / `mt76` NAPI coalescing (`#166`). Live-verified on `6.0.0-alpha.10.dev.13` (Slot B, committed, `boot_audit` 12/12, `lg6151m-health` 10/10 ok, clean `dmesg`).
- **LuCI cache-busting & Wi-Fi status fixes (`#163`, `#164`)**:
  - Replaced absent BusyBox `cksum` with BusyBox-safe `/usr/sbin/lg6151m-luci-cache-bust` (`sha256sum`/`awk`/`printf`), added boot init `S48lg6151m_luci_cache`, build-time `ASSET_REV` stamping, and one-shot `assertFresh()` self-healing reload across LuCI views (`#163`).
  - Switched `wifi.js` from unauthorized `network.wireless.status` to `luci-rpc.getWirelessDevices` with embedded `iwinfo` fallback and granted `iwinfo.info` in the RPCD ACL (`#164`).
- **Zero-dependency LAN speedtest & Diagnostics UI (`#165`, `#166`)**:
  - Added native C11 `lg6151m-speedtestd` daemon (splice/zero-copy DL, server-side UL accounting, `NETLINK_ROUTE` `RTM_GETNEIGH` IPv4+IPv6 neighbor MAC Wi-Fi detection with `/proc/net/arp` fallback, `--unlink-token`, and strictly validated `--cleanup-nft-table` self-exit cleanup) and `lg6151m-speedtest-ctl` ephemeral `notrack` controller.
  - Added LuCI Diagnostics speedtest view (`diagnostics.js`, `speedtest.js`, `lg6151m.css`, `zh_Hans` i18n) with `1500 ms` `fetchStats()` timeout and `16 MiB` 6-stream download chunks.
- **MT6990 4-ring PDMA HWRSS, `page_pool`, CFS IRQ steering & Wi-Fi 7 MLO tuning (`#165`, `#166`)**:
  - Added `9875-net-ethernet-mediatek-mt6990-hwrss.patch` and `9876-net-ethernet-mediatek-mt6990-hwrss-per-ring-dim-and-page-pool.patch`: 4-ring PDMA HWRSS (`mt6990_hwrss=Y`), per-ring `irq_lock`, `____cacheline_aligned_in_smp`, per-ring `mtk_dim_rx_rss()`, MT6990 PDMA RX `page_pool` (`mt6990_page_pool=Y`, skipping unused QDMA RX pool for 8 MiB RAM savings), and streamlined CFS IRQ steering in `lg6151m-irq`.
  - Added `9877-net-ethernet-mediatek-mt6990-wed-ap-rro-perf.patch` and `996-mt76-napi-complete-done-and-gro-coalesce.patch`: relaxed DLM MIOD/FDBK MMIO ordering, dropped redundant `dma_sync_single_for_device()`, on-demand `MIOD_CTRL3` refresh, `64 -> 256` AP-RRO poll budget, `napi_complete_done()`, and mild `mt76` NAPI coalescing (`gro_flush_timeout=20000`, `napi_defer_hard_irqs=2`).
- **Live verification (`6.0.0-alpha.10.dev.13`, Slot B, committed)**:
  - Boot `80.8 s`, `boot_audit` 12/12 OK, `lg6151m-health` 10/10 ok, clean `dmesg`, `mt6990_hwrss=Y`, `mt6990_page_pool=Y`, and verified automatic cleanup of `inet lg6151m_st_notrack`, token, and state on idle timeout.
  - Wired 1G: DL-4 `947.03` (`dev.12`) / `944.85` (`dev.13`) Mbps (avg ~50%, peak ~75%), UL-4 `947.50–950.14` (`dev.12`) / `945.65` (`dev.13`) Mbps (avg ~39–41%), idle ping `0.46 ms`.
  - Wi-Fi 7 MLO (160 MHz + 20 MHz dual-link, ADB phone): idle ping `4.43 ms` (0% loss), 4-DL `812.66` Mbps / 4-UL `802.93` Mbps / 6-DL `796.46` Mbps / 6-UL `765.33` Mbps with `AP_RRO` `coh_wait=0`/`fdbk_full=0`/`drop_err=0`, cutting UL `TASKLET` by `16–45.6%`, `ksoftirqd/0` by `~50%`, and `napi/phy0-0` by `4.2–9.8 pp` vs `dev.12`.

## [6.0.0-alpha.9] - 2026-12-26

- **V6 alpha.9 checkpoint (`6.0.0-alpha.9`)**: Adds native `nftables` weighted multi-egress aggregation (`wan` / `wwan` / `wifiwan`), unified Role/Weight/Priority egress configuration, per-uplink DNS filtering, and Wi-Fi STA uplink relay with full Wi-Fi 7 MLO + same-radio STA coexistence (`#161`). Live-verified on `6.0.0-alpha.9.dev.7` (Slot B, committed, `10/10 ok`, `dmesg` 0 new errors).
- **Native `nftables` multi-egress aggregation & unified Role/Weight model (`#161`)**:
  - Replaced legacy mode dropdown with unified `lg6151m.egress` Role (`active`/`standby`/`disabled`), Weight (`1..10`), Failover Priority (`1..3`), and Policy (`flow`/`sticky`) options with automatic OTA migration in `10-lg6151m-defaults`.
  - Added `lg6151m-egress` (`inet lg6151m_egress`, policy routing tables `101/102/103`) preserving PPE/WED hardware offload, with a zero-mangle fast path when `<= 1` active uplink is selected.
  - Extended `wanprobe_core.{h,c}` and `lg6151m-wanprobed.c` with `balance_reconcile()`, `main`-table metric sync, standby jitter suppression, selective conntrack flush on member removal/recovery, and disabled-uplink probe isolation.
  - Updated `lg6151m-wanprobe` / `90-lg6151m-wanprobe-dns` to exclude disabled/inactive members from the active resolver pool and keep IPv6 `wan6` route/metric aligned.
- **Wi-Fi STA uplink relay & Wi-Fi 7 MLO coexistence (`#161`)**:
  - Added `lg6151m-wifi-relay` and procd init script `lg6151m_wifi_relay` managing `wireless.wifi_relay_sta` and `network.wifiwan` with zero `wpa_cli` dependency.
  - Enabled full Wi-Fi 7 MLO (`ap-mld0`) + same-radio STA coexistence (`mlo_shared=1`), with automatic fixed-channel save/restore committed atomically on yield/disable (avoiding double radio reloads and spurious ACS).
  - Fixed STA association probing (`iw dev <ifname> link` first, validated `iwinfo` fallback preventing MT7992 local-MAC false positives), band/BSSID-filtered AP watchdog scanning across single-wiphy MLO interfaces, and automatic MLD client re-association (`ban_time=1000` after async reload) so Wi-Fi 7 clients keep both links active across channel transitions.
- **LuCI UI & `zh_Hans` i18n (`#161`)**:
  - Added 3-row Uplink Role & Weight controls in `uplink.js`, live policy summary in `overview.js`, Wi-Fi Relay card/modal with band-filtered scanning and MLO coexistence notices in `wifi.js`/`wifi_model.js`, and complete `zh_Hans` translations (`po/zh_Hans/lg6151m.po`).
- **Live verification (`6.0.0-alpha.9.dev.7`, Slot B, committed)**:
  - Passed full 5-scenario real Wi-Fi 7 MLO client E2E verification (`10/10 ok`, `dmesg` 0 new errors, zero manual `del_client` calls): baseline pure MLO Ch 1 + Ch 36 (80 MHz) `59.6 MB/s`, auto-enable MLO+STA Ch 1 + Ch 157 (40 MHz) `40.5 MB/s` (HTTP 204 `90.7 ms`), watchdog yield back to Ch 36 (80 MHz) `55.2 MB/s`, watchdog band-filtered auto-recovery to Ch 157 (40 MHz) `42.1 MB/s`, 3-way active egress (`wan,wwan,wifiwan`) healthy under MLO+STA, and clean disable restore to Ch 36 (80 MHz) `56.3 MB/s`.

## [6.0.0-alpha.8] - 2026-12-25

- **V6 alpha.8 checkpoint (`6.0.0-alpha.8`)**: Pre-release stability, correctness, and hardening milestone fixing all real defects uncovered by post-`alpha.7` live testing and full static audits across kernel/offload, userspace/boot/upgrade, and LuCI/RPCD/SMS (`#154`–`#159`). Live-verified on `6.0.0-alpha.8.dev.2` (Slot A, committed, 9/9 checks passed, 3/3 unassisted reboots, `CLEAN_NO_WO_BLOB`, `188/188` licenses).
- **OTA LuCI cache-bust & RPCD `jshn.sh` fixes (`#154`, `#155`)**:
  - Updated `10-lg6151m-defaults` for deterministic `apk` DB-based LuCI cache-busting across OTAs and guarded stale `rpc.js` assets in `system.js`.
  - Disabled `set -u` before sourcing `jshn.sh` in `luci.lg6151m` subshells so strict-mode RPCD validation works reliably on device.
- **Post-reboot `eth0` SGMII fix & LuCI Reboot Now flow (`#156`)**:
  - Guarded T-PHY reset in `mtk_pcs_lynxi_get_state()` (`9857-net-pcs-mtk-lynxi-mt6990-sgmii.patch`) and retained in-band SGMII polling so `eth0` recovers reliably across unassisted reboots.
  - Added `systemReboot` (`rpc.js`, ACL `"system": ["reboot"]`) and immediate "Reboot Now" modal + inline button in `system.js` after WED1 mode changes.
- **Kernel & hardware offload hardening (`#157`)**:
  - Guarded `hook_ext.c` against inactive hooks/short/cloned skbs (`CONFIG_HW_NAT=y` retained for `PPE1` MDMA), raised `FOE_INFO_LEN` `12 → 14` (`ra_nat.h`), and removed trailing empty `tcp_pacing_table[]` entry in `ccmni.c` (eliminating `sysctl table check failed`).
  - Added `9873` (WED/AP-RRO detach ordering, locking, SRAM reset, `STA_REC_BASIC` cleanup, FDBK drain/reclaim), `9874` (SGMII `gen2` tracking, `MAC_MCR_MAX_RX_2048`, `mtk_eth_hqos_restore()` + TBF replay across link bounce, `mtk_poll_controller`, `mtk_pending_work`, `PPE1` dummy table pointer restore), `9885` (MTU3 atomic-sleep move & `qmu_gpd_checksum` cache), and `9896` (DPMAIF `rx_processing`/wakelock ordering).
- **Userspace, daemons, boot & upgrade hardening (`#158`)**:
  - Hardened `lg6151m-modemd` (`poll_for_msgid`, bounds checks, `ttyCMIPC` enumeration gating eliminating 25 s `EBUSY` spam), raised `modemd_sms.c` part index cap to 64, fixed `lg6151m-wanprobed` (`POLLERR`, startup `demote_metric`, flush flowtable before conntrack), and stripped `expires` in `lg6151m-wanprobe`.
  - Made `lg6151m-usb-apply` idempotent with 256 KiB log rotation (eliminating constant `usb.log` eMMC writes), added `--preinit` pending `sysupgrade.tgz` peek to `lg6151m-offload-apply` so `wed_mode` applies on Reboot #1, synced `flow_offloading` with `flow_offloading_hw` for SQM/CAKE toggle, preserved `/etc/lg6151m/modem.conf` with stuck-`wwan` recovery, cleaned stale upgrade artifacts on rollback/`--no-backup`, and fixed `lg6151m-fan`, `lg6151m-restore`, `lg6151m-https`, `lg6151m-firstboot-auth`, and `lg6151m-led`.
- **LuCI, RPCD, TS 23.038 SMS GSM-7 table & `zh_Hans` i18n (`#159`)**:
  - Fixed missing `A-Z` in `gsm7_def` and `[ ] |` in `gsm7_ext` (`src/lg6151m-modemd/sms_pdu.c`) to conform to 3GPP TS 23.038 (updating `test_sms_pdu.c` and adding uppercase/ext roundtrip test).
  - Hardened `luci.lg6151m`: UTF-8 character count in `sms_send` (fixing 55-char Chinese SMS rejection), prefer `lg6151m-modem-redial`, `slot_commit` trial fallback, suppress stale modem log when `wwan0` is down, propagate `modem_cells` exit status, and back up/restore `modem.json` on failed `doc apply`.
  - Aligned `wan6` route/metric in `egress.js`; serialized MIPC queries, handled `0` PCI/ARFCN/TAC, and surfaced config errors in `modem.js`/`modem_ui.js`; matched TS 23.038 GSM-7 counting in `sms.js`; added rollback reboot modal and offload-failure guard in `system.js`; added fallback selects, `uci.unload`/`load` on cancel/error, non-AP protection, `info2g`/`info5g` polling, and translatable channel width errors in `wifi.js`/`wifi_model.js`; preserved Redial disabled state across polls in `overview.js`; switched Firewall menu check to `/sbin/fw4`; added all 42 missing `zh_Hans` translations (0 missing, 0 duplicates).
- **Live verification (`6.0.0-alpha.8.dev.2`, Slot A, committed)**:
  - Reboot #1 (B→A, unassisted): `120.1 s`, `overall=ok ok=10 degraded=0 down=0`, `wed_mode_active="full"` on first boot (`ap_rro_rx_pkts=1295`, `free_mpdu=8192`), `dot1x-md5-authd` preserved.
  - `usb.log` (`201 → 201` over 35 s), `ttyCMIPC` (`85 → 85` over 60 s), `sysctl table check failed` (`0`), 55-char Chinese SMS (`ok:true`), SQM offload toggle (`FO=0/FH=0` ↔ `FO=1/FH=1` + `flags offload`), AP-RRO `rmmod mt7996e` detach (`Oops/BUG/WARNING 0 → 0`; note bare hot `modprobe` without PCIe FLR/reset hits MT7996 patch semaphore `-11`), HQoS TBF `200mbit` persistence across `eth1 down/up`, and Reboots #2 (`45.2 s`) & #3 (`80.4 s`) unassisted (`10/10 ok`, `wed_mode_active="full"`, `ap-mld0` up, `bad_dmesg=0`).

## [6.0.0-alpha.7] - 2026-12-25

- **V6 alpha.7 checkpoint (`6.0.0-alpha.7`)**: Completes the zero-blob MT6990/T830 + MT7992 hardware offload stack with AP-driven Wi-Fi 7 UL RX RROQM (`#149`), cross-path & protocol matrix + TX VLAN offload bug fix (`#150`), QDMA hardware HQoS `tc` offload (`#151`), and two-switch UCI/LuCI productization + 10-minute mixed soak verification (`#152`).
- **Task 1 — Zero-blob Wi-Fi 7 UL RX offload with AP-driven RROQM (`#149`)**:
  - Added `openwrt/target/mt6990/patches-6.18/9870-net-ethernet-mediatek-mt6990-wed-ap-rro.patch` and updated `openwrt/target/mt76/patches/997-mt7996-mt6990-wed-v2-compat.patch` implementing `mt6990_wed_rx=3` (in-place `MIOD`/`MOD`/`FDBK` handshake, A-MPDU BA reordering, atomic FDBK/MOD coherency release, pipelined `FDBK_CTRL2` doorbells, and read-only `/sys/kernel/debug/wed<N>/ap_rro`).
  - Live-verified on `6.0.0-alpha.7.dev.7` (`phy1.1-ap0` ↔ `eth1`, `CLEAN_NO_WO_BLOB`): 10 s `-P 4` DL `819.18 / 830.00 Mbps` (`CPU 6.2%`, `sirq 1.1%`), UL `840.91 / 859.13 Mbps` (`CPU 17.1%`, `8.6×` faster than `alpha.6` external `WO1`); 30 s `-P 8` stress `852.11 / 839.34 Mbps` (`2,954,685` pkts, `MID == MOD == rx_pkts`, `free_mpdu=8192/8192`, `99.87%` HW bypass, zero errors).
- **Task 2 — Cross-path & protocol offload verification + TX VLAN fix (`#150`)**:
  - Added `9871-net-ethernet-mediatek-mt6990-disable-tx-vlan-offload.patch` clearing broken `NETIF_F_HW_VLAN_CTAG_TX` (`mtk_tx_set_dma_desc_mt6990()` hardcodes `txd6=0`), fixing slow-path 802.1Q tag stripping while preserving PPE hardware VLAN insertion.
  - Live-verified under `WED1` Mode 3: direct 5G `wwan0 ↔ Wi-Fi 7` DL `114.33 → 132.98 Mbps` (`CPU 18.4% → 3.6%`, `sirq` `9.7×` lower, `99.8%` `wwan0` bypass) / UL `11.45 → 18.92 Mbps`; 2.4 GHz `108.63 DL / 176.54 UL Mbps`; MLO `ap-mld0` `704.42 DL / 858.52 UL Mbps`; IPv6 ULA `823.08 DL / 947.57 UL Mbps`; 802.1Q VLAN 100 `838.17 DL / 910.63 UL Mbps` (`PPE1 vlan=100,0`). PPPoE offload path audited in kernel source (no local `pppoe-server`).
- **Task 3 — MT6990 QDMA Hardware HQoS (`#151`)**:
  - Added `9872-net-ethernet-mediatek-mt6990-qdma-hqos.patch` wiring `TC_SETUP_QDISC_TBF`, `TC_SETUP_QDISC_HTB`, and `FLOW_ACTION_PRIORITY` → `mtk_foe_entry_set_queue()` across 16 QDMA queues (`eth0`: `q0` + `q2..q7`; `eth1`: `q1` + `q8..q15`) with read-only `/sys/kernel/debug/ppe0/hqos`.
  - Live-verified on `6.0.0-alpha.7.dev.9`: `tc tbf 200mbit` shaped `953.15 → 199.08 Mbps` (`99.5%` accuracy); concurrent 2-class `tc htb offload` shaped `1:10` (`q8`) to `99.29 Mbps` (`retrans=0`) and `1:20` (`q9`) to `288.33 Mbps` (`retrans=1`) simultaneously.
- **Task 4 — Two-switch productization, defaults & 10-minute mixed soak (`#152`)**:
  - **Defaults**: Hardware Flow Offload (Wired + 5G PPE) reuses `firewall.@defaults[0].flow_offloading_hw` (**default `'1'`**, instant reload); Wi-Fi 7 Wireless Offload (`WED1`) adds `lg6151m.offload.wed_mode` (`off` | `tx` | `full`, **default `'tx'`**, reboot required via preinit `83_lg6151m_offload` + `lg6151m-offload-apply` + `keep.d`). External `WO1` (`mt6990_wed_rx=1`) remains hidden at kernel-parameter level only.
  - Added `offload_status` / `offload_set` (`18` allowlisted RPCD methods) and the LuCI **Hardware Offload** card (`system.js` + `zh_Hans` translations).
  - Live-verified on `6.0.0-alpha.7.dev.10` (`CLEAN_NO_WO_BLOB`): cold-boot `tx` defaults (`684.58 / 689.66 Mbps` DL, `853.41 / 873.55 Mbps` UL), instant PPE toggle, `full` & `off` mode transitions, and **600 s continuous mixed soak** (`hw_flow=1` + `wed_mode=full`, 9 cycles, Wi-Fi 7 DL/UL + 5G `wwan0` DL + mid-soak HQoS `tbf 200mbit`: `16,550,812` pkts, exact MIB parity, `99.91%` RTQM HW bypass, `free_mpdu=8192/8192`, `coh_wait=0`, `fdbk_full=0`, `drop_err=0`, `CLEAN_DMESG`, `10/10 ok`, zero memory leak).

## [6.0.0-alpha.6] - 2026-12-25

- **V6 alpha.6 checkpoint (`6.0.0-alpha.6`)**: Zero-blob MT6990 hardware offload suite covering `PPE0` 64-bit MIB flow accounting + IPv4/IPv6/UDP/CAKE & Crypto CE audit (`#145`), `PPE1`/MDMA bidirectional `wwan0` 5G cellular offload (`#146`), and `WED1` + `MT7992` Wi-Fi 7 hardware offload (`#147`). All hardware offload paths remain opt-in by default (`flow_offloading_hw='0'`, `mt7996e.wed_enable=0`, `mtk_eth.mt6990_wed_rx=0`) pending `alpha.7` (Wi-Fi RX BA-session sync, direct `wwan0 ↔ Wi-Fi`, 2.4 GHz/MLO/PPPoE/VLAN, hardware HQoS, UCI/LuCI toggles, and 24h mixed-load soak).
- **Tracks A & D — `PPE0` 64-bit MIB accounting, protocol matrix & Crypto/NIC audit (`#145`)**:
  - Added `9867-net-ethernet-mediatek-mt6990-ppe0-mib-accounting.patch` enabling `.has_accounting = true` on MT6990 `PPE0`, fixing the upstream `mtk_ppe_start()` MIB cache-enable mask bug, and clearing `MTK_PPE_MIB_CFG` in `mtk_ppe_stop()`.
  - Live-verified on `6.0.0-alpha.6.dev.1` (`eth0 ↔ eth1`): IPv4 TCP (`914–949 Mbps`, `1.8–2.2%` CPU, exact 64-bit byte/pkt accounting), IPv4 UDP (`798 Mbps`, `99.99%` HW-counted, 0% loss), IPv6 TCP 5-tuple (`911–935 Mbps`, `1.7–1.8%` CPU), and SQM/CAKE bypass confirmation.
  - Audited Cortex-A55 `/proc/crypto` (`*-ce` AES/PMULL `gcm-aes-ce`, `*-lib` SHA256/512) and `eth0`/`eth1` offloads (`csum`, `sg`, `tso`/`tso6`, `gso`/`gro`, `tx-vlan-offload`, `hw-tc-offload`).
- **Track B — `PPE1`/MDMA bidirectional zero-blob `wwan0` cellular offload (`#146`)**:
  - Added `9868-net-mediatek-mt6990-ppe1-mdma-wwan-offload.patch` introducing `DEV_PATH_MTK_MDMA` and `include/linux/mtk_ppe_mdma.h` without vendor `hw_nat.ko`, dedicating `PPE1` to `MEDMCU` DL (`FPORT=4`) and `PPE0` (`PSE_TDMA_PORT=10`) to UL while preserving `MD_TOAP_BYP` low-DRAM protection and `mt6990_ppe_mdma=0` kill-switch.
  - Live-verified on `6.0.0-alpha.6.dev.2` (5G `wwan0 ↔ eth0`): `DPMAIF IRQ/s` `8.4 → 0.0–0.2`, `wwan0` SW path reduced to `0–3 pkt`, `>8,000` DL packets with `0` `MED_HNAT_INFO_HOST` recycle errors, and `eth0 ↔ eth1` regression `945.54 Mbps` at `1.9%` CPU.
- **Track C — `WED1` + `MT7992` Wi-Fi 7 zero-blob HW offload (`#147`)**:
  - Updated `board/lg6151m/mt6990-fiberhome-lg6151m.dts` (and pins `board/lg6151m/dts.sha256`, `tests/unit/test_board_dts.py`) and added `9869-net-ethernet-mediatek-mt6990-wed-support.patch` + `openwrt/target/mt76/patches/997-mt7996-mt6990-wed-v2-compat.patch` with zero proprietary WO firmware blobs.
  - Fixed `HIF_TXD_V1` `src=0` (`DW0=0, DW1=BIT(31), DW6=0`) so `TX_FREE_DONE` routes to WA Ring 2 monitored by `WED1`, applied stock PSE IQ/OQ thresholds (`0x36`/`0x1b`) and WDMA prefetch ordering, and added `mt6990_wed_rx=0/1/2` (`0`=TX-only default, `1`=optional external `mt6990_wo_<idx>.bin` using `request_firmware_direct()` for clean `-ENOENT` fallback, `2`=experimental zero-blob `RROQM_BYPASS`).
  - Live-verified all 4 modes on 5 GHz (`phy1.1-ap0`, `dev.9` vs baseline `dev.4`): TX-only (`rx=0`) reached `669.56 Mbps` DL at `7.1%` CPU / `0.8%` sirq / `7.619 ms` ping (vs baseline `650.50 Mbps`, `40.9%` CPU, `20.459 ms`, `0` retrans, `648,585` `TX_BM` recycled); experimental `RROQM_BYPASS` (`rx=2`) beat external `WO1` (`rx=1`) `2.2×` on UL (`216.31` vs `99.46 Mbps`); `dev.10` verified 25 ms missing-WO fallback to TX-only with zero attach/unload errors.

## [6.0.0-alpha.5] - 2026-12-24

- **V6 alpha.5 checkpoint (`6.0.0-alpha.5`)**: MT6990 multi-queue QDMA TX stability fix (`#142`) and opt-in `PPE0` wired-only hardware NAT offload (`#143`), keeping UCI `flow_offloading_hw='0'` by default and `PPE1 MD_TOAP_BYP` intact for cellular `wwan0`. Live-verified on hardware (`6.0.0-alpha.5.dev.3`, Slot B trial, 18/18 `eth0 ↔ eth1` Gigabit NAT cases: `933–949 Mbps` unidirectional / `1486 Mbps` bidirectional at `1.7–2.2%` CPU and `6.8–9.2` ETH IRQ/s, `0` TX reclaim / watchdog, `wwan0` 5/5 0% loss, `lg6151m-health` 10/10 ok).
- **MT6990 multi-queue QDMA TX reclaim fix (`#142`)**:
  - Updated `9865-net-ethernet-mediatek-mt6990-tx-reclaim-and-ppe-fixes.patch` to poll `drx_ptr` with `dma_rmb()` instead of `dtx_ptr`, guard lost-completion checks with `budget > 0` and in-lock `ctx == dtx && crx == drx`, leave the final `drx` anchor untouched, count buffers and free descriptors along the acyclic `[nf, cpu)` free chain, and trigger DMA restart only when `mtk_queue_stopped(eth) && free_count <= thresh`.
  - Documented the multi-queue `drx_ptr` and free-chain reclaim invariants in `docs/hardware/mt6990-errata.md` §2.
- **Opt-in MT6990 `PPE0` wired-only HW NAT offload (`#143`)**:
  - Added `9866-net-ethernet-mediatek-mt6990-ppe0-wired-offload.patch` decoupling PPE/FOE v2 field encoding (`mtk_ppe_is_v2_or_greater()`) from non-ADMAv2 DMA (`soc->version = 1`), setting `offload_version = 2`, `ppe_num = 1`, `hash_offset = 4`, `.has_accounting = false`, preserving `PPE1 MD_TOAP_BYP` on the dummy FOE buffer, and adding the `mt6990_ppe=0` boot/module kill-switch.
  - Updated `docs/hardware/mt6990-errata.md` §1 with the opt-in status and default-off rationale (SQM/CAKE bypass, `.has_accounting = false`, pending IPv6/PPPoE/VLAN/24h soak).

## [6.0.0-alpha.4] - 2026-12-24

- **V6 alpha.4 checkpoint (`6.0.0-alpha.4`)**: Performance optimization release covering 4-core IRQ/NAPI/RPS orchestration, lockless CCMNI GRO, event-driven sub-3s bidirectional multi-WAN fallback (`lg6151m-wanprobed`), SQM/CAKE + TCP BBR, 5G dual-stack IPv4v6 + boot-time `modem.json` auto-apply, LuCI 5G live signal alignment assistant, USB NCM IRQ pinning, V6 soak harness (`soak_poll.py --v6`), and S02/W06 exit-gate verification (`#137`-`#140`). Live-verified on hardware (Slot A, `6.0.0-alpha.4.dev.4`, committed, `boot_audit --v6 --bar health` 12/12 ok).
- **Phase 1 — Datapath tuning, 5G SINR/RSRQ fix & CCMNI lockless GRO (`#137`)**:
  - Fixed swapped 3GPP SS-RSRQ/SS-SINR offsets and formulas in `modemd_query.c` and deduplicated `bands`.
  - Added `lg6151m-irq` 4-core IRQ/NAPI/RPS orchestrator, enabled software flow offloading (`flow_offloading='1'`, `flow_offloading_hw='0'`), added `99-lg6151m-perf.conf`, switched CCMNI GRO check to lockless `READ_ONCE` (`gro_flush_timer=500us`), and added `tools/devkit/perf_bench.py`.
  - Documented the MT6990 `debugfs/clk/clk_summary` bus-hang erratum (`mt6990-errata.md` §7).
- **Phase 2 — Event-driven sub-3s bidirectional multi-WAN fallback (`#138`)**:
  - Replaced shell-loop probing with pure-C `lg6151m-wanprobed` (RTNETLINK carrier-down, short-lived `connect()`ed UDP:53 root NS + raw ICMP probes, native CTNETLINK conntrack flush).
  - Added active-only deduplicated DNS sync + hotplug, `wan6` IPv6 route sync, `nft flush flowtable inet fw4 ft`, bidirectional `wwan_primary` support, bounded-poll `modemd_doc_cli.c` `reattach`, and tightened `modem_watch` (`15s/15s`).
  - Live `perf_bench.py`: blackhole failover `13.63 -> 3.04 s` (recovery `11.15 -> 5.46 s`), carrier-down `90 ms`, DNS+HTTP failover `13.26 -> 3.05 s`.
- **Phase 3 — SQM/CAKE + BBR, 5G dual-stack IPv4v6, LuCI alignment & USB IRQ pinning (`#139`)**:
  - Added `kmod-sched-cake`, `kmod-tcp-bbr`, `sqm-scripts`, `luci-app-sqm`, and `luci-i18n-sqm-zh-cn` (SQM disabled by default, `tcp_congestion_control=bbr`); verified `CAKE` + `ifb` coexists with software `flow_offloading=1`.
  - Added 5G dual-stack `ip_type=3` (with `ip_type=1` fallback), IPv6 route/DNS emission in `lg6151m_5g.sh`, and single-shot boot-time `modem.json` auto-apply (`doc apply --no-reattach`).
  - Added LuCI 5G live placement/signal alignment assistant (paused-by-default 2 s poll, peak tracking, pure-DOM SVG sparklines, co-channel alert).
  - Pinned `11201000.usb` hard IRQ to CPU 2 (`usb0` RPS on CPU 3, `+36 Mbps` UL at 480 Mbps NCM); kept `LG_USB_QMULT` default at `5` after live sweep showed `3/5/8/10` flat.
- **Phase 4 — Exit-gate audit, S02/W06 verification & V6 soak harness (`#140`)**:
  - Added `--v6` mode (`BLOCK_V6`, `COLUMNS_V6`, `compare_v6`) to `tools/devkit/soak_poll.py` with unit tests for rows 31/55 (`wwan_ip_cnt` drop/zombie, thermal, memory, `dmesg` error counters).
  - Live-verified `boot_audit.py --v6 --bar health` (`12/12 ok`, `1.2 s`), ADR-0065 hardening runtime zero-debug overhead (`skbuff_head_cache` flags all `0`, `MemAvailable` ~1.40 GiB), wired LAN DL A/B (`eth0 rps_cpus=a + bbr` best at `885 Mbps` vs `cubic` `824 Mbps` and `rps=0` `736 Mbps`), checklist row 43 (W06 Wi-Fi 7 MLO throughput), and row 69 (S02 end-to-end `~1.05 s`: detect `450 ms`, publish `440 ms`, render `90-160 ms`).
  - Recorded MT6990 PPE0 HW offload feasibility (`alpha.4` No-Go) in `docs/hardware/mt6990-errata.md`.

## [6.0.0-alpha.3] - 2026-12-22

- **V6 alpha.3 checkpoint (`6.0.0-alpha.3`)**: SSID-centric Wi-Fi 7 Dual-Band & MLO management, A/B settings & APK plugin preservation, OpenWrt base bump to Linux `6.18.68`, and security/release hardening since `alpha.2` (`#122`-`#135` + Wi-Fi/MLO UI). Live-verified on hardware (Slot B, `6.0.0-alpha.3.dev.6`, committed, phone-tested dual-band & MLO, `dot1x-md5-authd` persisted across upgrade snapshot).
- **Wi-Fi 7 Dual-Band & MLO UI (`luci-app-lg6151m`)**:
  - Replaced the per-radio wireless entry (`admin/network/wireless`) with an SSID-centric management view (`admin/lg6151m/wifi`, backed by `wifi_model.js` and `wifi.js`), keeping the upstream page accessible under `admin/network/wireless-advanced`.
  - Added direct band-mode selection for `2.4 GHz`, `5 GHz`, `2.4GHz & 5GHz 双频合一` (Smart Connect with `802.11k`/`v`), and `2.4GHz & 5GHz MLO` (single `wifi-iface` multi-link `ap-mld0`), exposing both 2.4 GHz and 5 GHz channel/width controls simultaneously in dual-band modes.
  - Added minimal `luci-base/network.js` multi-radio compatibility patch (`openwrt/target/luci/network-js-multi-radio.patch`) registered in `overlay.tsv` and full `zh_Hans` localization.
  - Handled MT7992 single-wiphy `iwinfo` quirks (per-band `freqlist` filtering, radio status fallback for MLD `NOHT`/`txpower=0`), CN 5 GHz DFS/160 MHz constraints, and MLO security rules (`sae-compat` default `ieee80211w` handling, rejecting raw 64-hex PSKs).
- **A/B Upgrade Preservation (`#135`)**:
  - Preserved user UCI settings and locally installed APK plugins across A/B updates with `/data/v6/packages/local/` archiving and `lg6151m-pkg-snapshot`/`lg6151m-pkg-restore`.
- **Platform & Toolchain (`#134`, `#131`)**:
  - Bumped OpenWrt base to `56161168` (`linux-6.18.68`, GCC `15.3.0`, `mt76` `2026-12-17`) and unified the kernel patch series under `9800..9999`.
- **First-boot security (ADR-0069, `#125`)**: Wi-Fi radios stay disabled until the root password is set over wired LAN; the first claim enables unique per-device 2.4/5 GHz PSKs, and upgrades rotate the retired fleet-wide passphrase without touching user-chosen keys. The first-boot helper accepts passwords only on stdin (OpenSSL uses `-stdin`), so secrets never appear in process argv.
- **Release chain integrity (F-02/F-03, `#123`, `#126`)**: strict manifest schemas bind every `artifacts[]` and `deploy_artifacts[]` row, `SHA256SUMS`, and the SBOM digest; the verifier rejects zero deploy rows, duplicate or unsafe paths, missing verification evidence, incomplete flashable sets, and uncontrolled redistribution. `release.py` only verifies uniquely registered images by actual bytes (never appends unregistered files or self-assigns `verified`), requires VERSIONS `bytes` and reviewed `redistributable=yes`, and `repocheck --release` re-derives the same joins from the tagged tree.
- **Engineering & CI (`#122`, `#124`, `#127`-`#130`, `#132`, `#133`)**: hardened runtime boundaries and native modem bring-up, migrated unit tests to `pytest` + `conftest.py`, cleared all `cppcheck` and `ruff` warnings, added `ruff`/`mypy` CI and C common unit tests, and parallelized `make check` gates.

## [6.0.0-alpha.2] - 2026-12-19

- **V6 alpha.2 checkpoint (`6.0.0-alpha.2`)**: GUI usability milestone, consolidating `alpha.2.dev.1`-`dev.7` (detail below), proved on hardware (Slot A, 12/12 deploy checks, user click-through accepted).
  - **Theme**: `luci-theme-aurora` replaces `luci-theme-argon` (Mega Menu, `Cmd/Ctrl+K` palette, light/dark).
  - **Navigation**: four top-level domains (Overview / Network / 5G Modem / System) via a single `menu.d` override; the `Quick Settings` portal is removed.
  - **Uplink & Egress Policy**: wired-first, cellular-first, wired-only, cellular-only selector; `modem_status` RPC 1.23 s -> 0.08 s.
  - **First boot**: bilingual Aurora-matched password setup with automatic login, redirect guard and localized amber cleartext notice (ADR-0064 baseline unchanged, 16-method ACL).

## [6.0.0-alpha.2.dev.7] - 2026-12-19

- **GUI Step 3c (Fix First-Boot Auto-Login Dropped by `uhttpd reload`)**:
  - Added `LG_DEFER_UHTTPD_RELOAD=1` to `lg6151m-firstboot-auth` so `lg6151m-firstboot` finishes sending `200 OK` + `Set-Cookie: sysauth_http`/`sysauth_https` before reloading `uhttpd` in a detached subshell (`sleep 1; /etc/init.d/uhttpd reload`). Previously, synchronous reload terminated the active CGI POST handler before `Set-Cookie` reached the browser.
  - Raised the post-setup redirect delay from `700 ms` to `1500 ms` (meta-refresh `2 s`) so the browser lands on LuCI cleanly right after reload.

## [6.0.0-alpha.2.dev.6] - 2026-12-19

- **GUI Step 3b (First-Boot Redirect Guard & Localized Amber Login Notice)**:
  - Redirected direct `/cgi-bin/luci/` visits to `/cgi-bin/lg6151m-firstboot` in `00000000000000000000000000006151.uc` whenever `/etc/lg6151m/firstboot.pending` exists (preventing cached `/index.html` or bookmarked `/cgi-bin/luci/` URLs from showing a dead locked login form).
  - Localized the HTTP cleartext login notice and invalid-password message for `zh-CN` / `en`, and styled the initial GET notice as an amber warning (light/dark aware) while keeping failed POST alerts red.

## [6.0.0-alpha.2.dev.5] - 2026-12-19

- **GUI Step 3 (First-Boot Setup UI & Login Cleartext Notice Fix)**:
  - Redesigned `lg6151m-firstboot` with a self-contained Aurora-matched responsive UI (auto light/dark mode, bilingual EN/zh-Hans toggle defaulting from `Accept-Language`, show/hide password toggle, live length/match checklist and strength meter, loading state) while preserving the `uhttpd` pre-login gate and HTTP cleartext notice (ADR-0064).
  - Added automatic `ubus` session + CSRF token login (`Set-Cookie: sysauth_http`/`sysauth_https` with `secure` gated on HTTPS) so users enter LuCI directly after setting the initial password without logging in twice.
  - Enabled `luci_plugins.global.enabled='1'` in `10-lg6151m-defaults` and switched `00000000000000000000000000006151.uc` to return a single clean warning `message` (eliminating `authplugins.uc`'s bogus `Additional verification required` fallback and preserving invalid-password feedback on POST).
  - Updated `V6_PARITY_MATRIX.md` and `checklist-state.tsv` row 66 from Argon to Aurora.

## [6.0.0-alpha.2.dev.4] - 2026-12-19

- **GUI Navigation (Plan A — 4 Clear Functional Top Menus)**:
  - Added `menu.d/zz-lg6151m-nav.json` overriding labels/ordering without modifying upstream LuCI packages: **Overview** (`admin/status`, defaulting to **Device Overview** via alias), **Network** (`admin/network`, hosting **Uplink & Egress** via alias), **5G Modem** (`admin/lg6151m`, hosting only **5G RF & Lock** and **SMS**), and **System** (`admin/system`, renaming `system/system` to **General Settings** and hosting **Slot & Hardware** via alias).
  - Kept all original routes alive for bookmarks, internal aliases, and Aurora compatibility patches (`admin-network-network.css`, `admin-status-logs.js`), while hiding duplicate child entries from `luci-app-lg6151m.json` by omitting their `title`.
  - Updated `overview.js` and `15_lg6151m.js` links to point at the canonical menu alias paths (`admin/status/device`, `admin/network/uplink`, `admin/system/hardware`), and made the pre-NTP `/lib/apk/db/installed` cache-bust mtime bump deterministic.

## [6.0.0-alpha.2.dev.3] - 2026-12-19

- **GUI Step 2b (Dedicated Uplink Menu & LuCI Cache Busting)**:
  - Promoted **Uplink & Egress** (`admin/lg6151m/uplink`) to its own `menu.d` node backed by `lg6151m/uplink.js` and shared `lg6151m/egress.js` helper, making it directly browsable in Aurora Mega Menu and searchable via `Cmd/Ctrl+K`.
  - Fixed cross-OTA browser JS/CSS skew by matching `lg6151m.css` to `L.env.resource_version` and bumping `/lib/apk/db/installed` mtime on first boot when RTC is valid so LuCI's `pkgs_update_time` busts stale JS caches.

## [6.0.0-alpha.2.dev.2] - 2026-12-19

- **GUI Step 2 (Performance, Egress Control & Portal Cleanup)**:
  - Optimized `luci.lg6151m modem_status` to read `/run/lg6151m/bearer.state` and `lg6151m-modemd.state` (falling back to tailing the last 120 log lines), cutting RPC latency from ~1.23 s to sub-100 ms; raised `uhttpd.main.max_requests` from 3 to 16.
  - Added **Uplink & Egress Policy** selector (Wired WAN First w/ Failover, 5G Cellular First, Wired WAN Only, 5G Cellular Only) to `overview.js` and `defaultroute` support to `lg6151m_5g.sh`.
  - Removed the redundant 10-card `Quick Settings` portal from `overview.js` and simplified `15_lg6151m.js` footer links (Aurora Mega Menu + `Cmd/Ctrl+K` own global navigation; standard OpenWrt menu paths left intact).

## [6.0.0-alpha.2.dev.1] - 2026-12-18

- **GUI Theme**: replaced `luci-theme-argon` with `luci-theme-aurora` (`1.4.4`, commit `1e0488f3e521`) featuring Mega Menu navigation, `Cmd/Ctrl+K` command palette, light/dark switcher, and auth-plugin `sysauth.ut` compatibility; added automatic `luci.main.mediaurlbase` migration on upgrade restore.

## [6.0.0-alpha.1] - 2026-12-18

- **V6 alpha.1 checkpoint (`6.0.0-alpha.1`)**: functional parity complete across all `must` requirements (`61/75` rows done, `0` functional `must` rows open; 7 long-run/measurement `must` rows scheduled for beta).
- **Platform & Services**:
  - OpenWrt-native `ubus` state bus and `lg6151m-health` plane (`lg6151m.health.v1`, `lg6151m.state.v1`) with exact-instance `procd` supervision judgment.
  - `lg6151m-watchdog` (`mtk-wdt`), `lg6151m-time` (client-only `sysntpd` with explicit unsync state), `lg6151m-wanprobe` (multi-WAN active gateway blackhole probing), and MT6361 power key + per-slot `lg6151m-reset` with LED hold feedback (`hw.keys`).
  - Default-on dual-band Wi-Fi 7 (`LG6151M-2.4G` / `LG6151M-5G`, WPA2/WPA3-SAE, factory `fh_data` EEPROM) and clean SIM hot-swap redial with live 5G signal LED telemetry.
- **Security & Supply Chain**:
  - Key-only SSH, first-boot root password gate, 16-method `luci.lg6151m` RPCD ACL parity, opt-in forced HTTPS (`HSTS max-age=600`), and modem-supplied DNS only.
  - Full `licenses.manifest`, SPDX SBOM (`sbom-v6.spdx.json`), and `v6-cve-view.tsv` audit integration in `v6_build_fast.sh --audit`.
- **Kernel & Hardware Stability**:
  - Single-source-of-truth kernel config fragments (`tools/build/v6_kernel_config.py`) with Cortex-A55 errata (`1024718`, `1530923`, `2441007`) and fail-closed stale diagnostic flag guard.
  - Fixed MT6990 Frame Engine unconfigured PPE0/PPE1 low-DRAM (`0x80000000..0x80017fff`) corruption by disabling PPE0 and confining PPE1 to `MD_TOAP_BYP` on a safe dummy FOE table (`0022`).
  - Fixed MT6990 TX GIC IRQ masking across `mtk_stop()`/`mtk_open()` (`0023`), eliminating the 9-second `NETDEV WATCHDOG` reset loop.
  - Retired the temporary SLUB `folio_put()`/`__free_pages_prepare()` diagnostic guards (`0022`/`0023`) following the PPE0/PPE1 root-cause fix.

## [6.0.0-alpha.1.dev.1] - 2026-12-13

- **`main` now builds V6, and only V6** (ADR-0060,
  decision D11). The root `VERSION` names a V6 dev build; `release/5.0` remains the
  V5 line (`5.0.0-beta.1` there), so a `5.x` image comes from that branch and never
  from here. `openwrt/scripts/v6_build_fast.sh` reads this file, so an image's
  `version=` and `lg6151m-upgrade status` report the same string.
- The V5 userspace left `main` ([#52](https://github.com/chr431/fiberhome-lg6151m-firmware/pull/52)):
  services, rootfs, configs, packages and the V5 build chain are on `release/5.0`,
  and `docs/archive/` keeps the documents `main` still links.
- The V6 kernel series is declared once in `openwrt/kernel/series.map` (12 carried
  patches, 5 split back out of the `989-*` consolidation, 3 reasoned non-carried
  rows) and the board DT is composed from `board/` plus one overlay patch; both
  compose byte-identically to what the box runs today.
- The V6 cross toolchain's identity (gcc 14.4.0, binutils 2.46.1, musl 1.2.6) is
  recorded in `toolchain.lock` from the prepared tree, never typed by hand.
## [5.0.0-beta.1] - 2026-12-09

- **First public beta release (`5.0.0-beta.1`).**
  - From-zero bit-for-bit reproducible full-image build (ADR-0059): `tools/build/image_build.py --from-zero` builds every userspace component, WiFi stack, and `/vendor/etc/md` from `sources.lock` pins and tracked sources without any prebuilt baseline image; `tools/build/verify_repro.py` verifies byte-identical `rootfs.squashfs` and `sbom.spdx.json` across independent builds; `tools/build/Dockerfile` provides a hermetic build environment.
  - Open-source modem operator data (`tools/build/md_data_build.py`): generates `/vendor/etc/md` (`apncfg`, `plmn/TS25`, DER `cacerts`) at build time from `lineage-apn-2842825e`, `mbpi-20261111`, and `ca-certificates` with all APN credentials stripped, eliminating runtime reliance on `vendor-md.sq` or stock `p39`.
  - Release signing (ADR-0058): `release.py` signs `manifest.json` with `v5-release-2026` (`manifest.json.sig`); `repocheck --release` enforces signed manifests and annotated tags from `5.0.0-beta.1` onward; `tools/verify_release.py` verifies downloaded artifacts offline.
  - Keyless release images: `prod` images carry no baked SSH login keys; operators configure their own `authorized_keys` at `/data/v5/etc/authorized_keys` (staged by `v5ssh-keys` or via the GUI **SSH access** page).
  - Source-first firmware stack: Linux `6.18.44-v5`, `mt7996e` WiFi 7 MLO + per-board factory EEPROM from `fh_data`, source-built modem control/RPC/FS stack (`v5modemd`, `v5rpcd`, `v5mdfs`, `v5mdboot`), `v5netd` + `nftables` SW flowtable offload + `v5statsd` ctnetlink accounting, `v5webd` GitHub Primer UI, and symmetric A/B signed OTA updates (`v5update`).

## [5.0.0-alpha.47] - 2026-12-07

- Pre-beta internal milestone baseline before public repository initialization (multi-core GICv3 IRQ affinity via `v5irq`, `nftables` SW `flowtable` offload with `v5statsd` `ctnetlink` accounting, and SquashFS ZSTD level 19 rootfs compression).
