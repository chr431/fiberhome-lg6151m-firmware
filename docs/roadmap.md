# V5 Complete Roadmap v1.3 (Attended / No New Hardware / Optional ADB)

> **Historical Planning Baseline (v1.3, 2026-11-18; amended 2026-12-03).**
> Current capability progress and Beta-entry status live in
> [project-state.md](reference/project-state.md) and
> [checklist-state.tsv](reference/checklist-state.tsv).
>
> - v1.3 added P6c: OpenWrt as package/library source and compatibility plane ([ADR-0024](archive/adr/0024-openwrt-package-source.md), checklist rows 73/74).
> - **2026-12-03 Lead decision**: V4 is retired; bidirectional `V4 <-> V5` cutover is cancelled (G7, P6.10, P7.3 V4 cutover, C01–C03, and M8 cancelled; [matrix](archive/reference/V5_PARITY_MATRIX.md) row 72 marked `na` per [charter](charter.md) 5.1). V5's own slot-B boot and rollback drills remain active.
> - v1.2 addressed delta-review N1–N4 (effort math, MVP/M3, latency contract, vendor WiFi exception budget).
> - This document is an execution plan, not write authorization; all device writes remain governed by [AGENTS.md](../AGENTS.md) and [access.md](access.md).

---

## 0. Summary

| Item | Detail |
|---|---|
| Total duration | **32–45 weeks** (2.5 FTE incl. 15–20% buffer); 3 FTE ~27–37 weeks; 2 FTE ~41–57 weeks |
| Total effort | **338–464 person-days** (bottom-up task sum, midpoint ~401; 389–557 with buffer); optional ADB +8–10 days |
| Phases | P0 Prep -> G2/G3 time-boxed spikes -> P1 Skeleton -> P2 Base System -> P3 Network -> P4 WiFi -> P5 Modem -> P6 Features/Hardening -> P7 Soak/Cutover |
| Milestones | M0 Baseline, M1 Skeleton, M2 Base System, M3 Wired MVP, M4 WiFi, M5 Modem, M6 Feature Complete, M7 Soak, M8 Cutover |
| Critical path | **G0/P0 -> G3/G2 -> P1 -> P2 -> P5 -> P6b -> P7** (P3/P4 partly parallel with P5) |
| Top risks | Modem userspace MIPC/`ccci_mdinit`; WiFi firmware mapping/EEPROM; `p39`/four-fold gate; signed updates; 32 MiB/128 MiB budgets |
| Explicit non-goals | No guarantee of eliminating stock `SIGSEGV`; no rewriting WiFi/Modem firmware; no routine `p39` writes (except disaster restore); no new hardware |

---

## 1. Constraints and Working Mode

### 1.1 Attended Operation

- Cold boots / catching LK: arm the serial trap first, then the operator power-cycles physically (follow notice rules in [access.md](access.md)).
- 24/7 watching is not required; during soak the device runs continuously with a daily check of ledgers, logs, thermals, and network.
- All writes acquire `_local/device.lock`; critical writes (`p25`/`p26`/`bootctrl`) are single-operator, guarded mechanically (pre-state, four-fold `p26` gate, full readback hashes; [charter](charter.md) section 10).
- On serial deafness or unknown device state, stop writing and recover serial/power first.
- All device writes/service interrupts go through `tools/devkit/` (requiring `--yes` and device lock); never write ad-hoc scripts under `_local/`.

### 1.2 No New Hardware

Use only the existing device, eMMC, A/B partitions, `COM6` serial @921600, wired Ethernet + PC, USB-C cable, HTTP depot, and `tools/devkit/`. No PDU, JTAG, extra serial port, extra device, or oscilloscope/logic analyzer.

### 1.3 Access Stack

| Channel | Role | Available Stage | Limits |
|---|---|---|---|
| Serial (`COM6`) | Fallback console (LK, early boot, initramfs/recovery, panic) | All stages | Slow; no large transfers |
| SSH | Primary dev/deploy/test | V5 booted with network/`sshd` | Requires rootfs/network; chunked stdin for large transfers |
| Ethernet + HTTP depot | Images / large files | LK raw shell, recovery, V5 normal | Requires PC depot + device `curl`/`wget` + digest check |
| ADB (optional) | Auxiliary shell/files/logcat | V5 + USB gadget + `adbd` | Not a boot/recovery channel; off by default; `prod` images have no `adbd`/keys/root ADB |

### 1.4 Standard Session Flow

- **Before**: acquire device lock; verify pre-state/readback tools; open `drill.py` window if needed; check `COM6`; start timestamped raw serial logger; record PC IP, slot, `bootctrl` 10 bytes, `p25`/`p26`/`p39` SHA-256; verify `/data` free space.
- **During**: notify operator before cold power-cycles; wait for LK/boot markers; prefer Ethernet + HTTP depot + digest verification; routine write set = inactive slot + `p1[2060..2069]` (never touch `p1@2061` on raw `/dev/mmcblk0`, only `/dev/mmcblk0p1` after four-fold gate).
- **After**: archive raw serial logs, deploy logs, test output, SHA-256 manifests; verify `boot_id`, uptime, slot, `bootctrl`, `p25`/`p26`/`p39` hashes; release device lock and close drill window.

### 1.5 Safety Red Lines

- **Normal write set**: per [ADR-0050](adr/0050-dual-v5-ab-slots.md), inactive slot pair (`p38`/`p39` from A, `p25`/`p26` from B) plus `p1[2060..2069]`. Active rootfs and B0 partitions stay read-only.
- **Full-disk disaster exception** ([ADR-0003](adr/0003-p39-disaster-restore.md)): only when both A/B slots fail to boot and serial recovery fails, with written Lead authorization, recorded hashes, and four-fold gate verification.
- **Four-fold `p26` gate**: mount squashfs read-only and verify `etc/init.d/rcS` anchor, `toor` in `/etc/passwd` and `/etc/shadow`, `S98` hook present, `S99zmtk_boot_done` absent.

### 1.6 R1 Exception and B2 Budget (N4)

- **B2 budget <= 3**: counts only Modem userspace quarantine components (`ccci_mdinit`, `ccci_fsd`, `ccci_rpcd_com`; later reduced to **B2 = 0** in [ADR-0053](adr/0053-modem-vendor-exception-ends.md)).
- **Vendor WiFi bundle**: separate R1 exception (max 1 bundle, only if G2 fails, Lead-signed), not counted against B2; default path remains `mt76`/`mt7996e`.
- **B0 firmware islands**: listed separately (`firmware.lock`), not counted in B2 or R1 exceptions.

---

## 2. Goals and Definition of Done

| Goal | Acceptance Criteria |
|---|---|
| R1 Source Control | AP daemons/libs/kernel modules built from source; B0 firmware islands signed off; B2 <= 3; SC-1..SC-6 pass |
| R2 Full Kernel/BusyBox | Parity matrix `must` 100%, weighted >= 90%; `dev`/`prod` configs; full BusyBox applets (1 documented exception: `ip` owned by `iproute2`, 417 applets, matrix row 10); within `p25`/`p26` size budgets |
| R3 Extensible & Stable | Single-writer services; detect <= 1 s / publish <= 1 s / render <= 1 s / end-to-end <= 3 s; >= 30 fault injections; 30-day calendar soak; A/B rollback drill |

- **MVP (M3)**: V5 boots, SSH reachable, wired LAN/WAN, DHCP/DNS, NAT/firewall, IPv6 (`RA`/`DHCPv6`/`ULA`; PD stretch), multi-WAN failover, guest isolation, basic Web GUI, manual LK rollback.
- **Full Function (M6)**: MVP + WiFi AP + Modem data/control + USB/ADB + LED/fan + signed OTA/rollback + full management + parity matrix.
- **Deliverable (M8)**: Full function + 30-day calendar soak + rollback/slot-B drills.
- **DoD**: buildable code/config, artifact SHA-256, device evidence, failure/rollback path, version/doc registration, all gates passing.

---

## 3. Gates and Overall Schedule

### 3.1 Gates G0–G7 and Milestones M0–M8

| Gate | Experiment | Pass Criteria | Failure Disposition | Milestone |
|---|---|---|---|---|
| G0 Source boundary | Binary inventory / B0–B4 / legal review | SC-1..SC-6 feasible; B0/B2 lists signed | Shrink R1 or stop | M0 |
| G1 Skeleton boot | 6.18 + full config + V5 rootfs on `p26` | 10 cold boots >= 9; size; recovery; `p39` unchanged | Trim config/modules/compression; pause | M1 |
| G2 WiFi | Firmware map + EEPROM + PCIe + minimal AP | Probe/fw/AP/client/24 h; throughput >= 80% baseline | Change map; stop or wired-only; vendor WiFi only per 1.6 | M4 |
| G3 Modem | CCCI/`ccmni`/`md1`/`md3`/FSM/`ccci_mdinit`/MIPC | `ttyCMIPC`/`ccmni`; md state; MIPC ro; data-call feasibility | Quarantine / ro control / drop cellular | M5 |
| G4 Network | `nftables`/NAT/multi-WAN/IPv6/guest | Parity `must` 100%; 24 h; throughput | Complete impl / trim features | M3 |
| G5 Arch/Reliability | Supervisor/`v5health`/state/log/update | Fault injection >= 30; state <= 3 s; rollback ok | Fix arch / swap supervisor | M2/M6 |
| G6 Soak | 30-day calendar + daily 04:00 reboot | M3/M4 contracts + R4.5 declaration | Stop delivery | M7 |
| G7 Cutover | `V4 <-> V5` + migration + rollback. **Cancelled 2026-12-03**: V4 retired (`na`, row 72) | — | — | — |

### 3.2 Phases and Milestones

| Phase | Weeks | Milestone | Key Outputs | Person-Days |
|---|---|---|---|---|
| P0 Prep/Baseline & G0 | W1–W2 | M0 | Baseline, `p39` hash, recovery drill, build env, repo placement, G0 | 22–31 |
| G2/G3 Time-boxed spikes | W3–W5 | G2/G3 precheck | WiFi mapping/EEPROM/minimal AP; CCCI/`ccmni`/md/MIPC ro | 18–27 |
| P1 Skeleton boot | W6–W9 | M1/G1 | 6.18 + full config + minimal rootfs + boot/recovery + size | 34–52 |
| P2 Base system / services | W10–W13 | M2 | BusyBox, supervisor, `v5state`/`v5logd`/`v5health`, config/logs, parity matrix | 41–57 |
| P3 Network | W14–W17 | M3/G4 | `v5netd`, `nftables`, DHCP/DNS, IPv6, multi-WAN, wired MVP | 46–60 |
| P4 WiFi | W14–W20 | M4/G2 | `mt76`/MT7992, `hostapd`, 2.4/5G, WPA2/WPA3, 160 MHz, 24 h | 29–41 |
| P5 Modem | W16–W24 | M5/G3 | CCCI/`ccmni`, MIPC, data call, SIM/SMS, cell/band lock, 24 h | 56–74 |
| P6a Features/Hardening | W20–W23 | M6a | USB, LED/fan, NTP, signed updates, security, GUI, fault injection | 45–62 |
| P6b Modem integration | W25–W27 | M6 | Cellular GUI/state/alerts (V4 migration cancelled 2026-12-03) | 14–18 |
| P7 Soak & drills | W28–W37 | M7/M8 | 30-day calendar soak, `p26` rollback & slot-B boot drills, acceptance, delivery | 33–42 |

### 3.3 Critical Path

**G0/P0 -> G3/G2 -> P1 -> P2 -> P5 -> P6b -> P7**. P5 is not committed until G3 passes.

---

## 4. Phase Plans

### P0 Prep, Baseline, and G0 (W1–W2, 22–31 days)

- **P0.1**: Baseline snapshot (`p25`/`p26`/`p39` SHA-256, GPT, `bootctrl`, slot/rootfs/service inventory) — 2 d.
- **P0.1b**: V4 performance baseline (10-boot median, NAT `iperf3`, WiFi 2.4/5G throughput, 20 clients, idle/thermal) — 3–5 d.
- **P0.2**: Recovery drill (slot-B boot via `bootctrl` only, `p26` backup/restore, four-fold gate, `p39` hash, serial deafness, disaster exception) — 4–5 d.
- **P0.3**: Build environment (WSL/Ubuntu, OpenWrt MT6990, 6.18.44, musl, signing tools; reproduce lab v3.1) — 3–4 d.
- **P0.4a**: Repo placement / `vercheck` decision (Option C: dedicated V5 repo + devkit) — 2–3 d.
- **P0.4b**: Skeleton / CI (`sources.lock`, `binary-inventory.tsv`, configs, CI) — 2 d.
- **P0.5**: Access contract (`docs/access.md`) — 1–2 d.
- **P0.6a**: Binary inventory (81 ELFs / 84 libs / 17–19 `.ko` / 10 daemons, B0–B4) — 4–6 d.
- **P0.6b**: Legal/license review (GPL, non-redistributable firmware, SBOM plan) — 1–2 d.

### G2/G3 Time-Boxed Spikes (W3–W5, 18–27 days)

- **G2 WiFi spike (8–12 d)**: build `mt76`/`mt7996e`, PCIe probe, map `WIFI_MT7992_*` to `mt7992_wa/wm/dsp/rom_patch.bin`, EEPROM selection, minimal `hostapd` AP, client association.
- **G3 Modem spike (10–15 d)**: verify 6.18 CCCI/DPMAIF/CCMNI, LK loading of `md1`/`md3`, `/dev/ttyCMIPC*`/`ccmni*` enumeration, `ccci_mdinit` compatibility, `mipc_cellular` read-only, md FSM/registration, data-call feasibility.

### P1 Skeleton Boot (W6–W9, 34–52 days)

- **P1.1–P1.8**: config fragments (`dev`/`prod`), LG6151M DTS, kernel build & `boot.img` budget (`<= 32 MiB`, >= 10% margin), minimal V5 rootfs (`<= 128 MiB`, >= 10% margin), `p25`+`p26` boot/recovery + four-fold gate, hardware smoke, 10 cold boots (>= 9/10), failure-path injection.

### P2 Base System and Service Plane (W10–W13, 41–57 days)

- **P2.1–P2.10**: package baseline + SBOM, supervisor/service manifest, `v5state`, `v5logd`, `v5health` (L1/L2/L3, three judgment laws, restart budgets), `v5cfg`, `v5ctl`, >= 10 fault injections, frozen `V5_PARITY_MATRIX.md`, `docs/archive/V5_SERVICE.md`.
- **M2 Criteria**: core service restart <= 5 s; detect <= 1 s / publish <= 1 s / render <= 1 s / end-to-end <= 3 s; `lag_audit` p50/p99; disk-full alert within 2 s; `v5ctl` does not rely on `pgrep`; parity matrix frozen.

### P3 Network Data Plane (W14–W17, 46–60 days)

- **P3.1–P3.9**: `v5netd` netlink core (sole kernel network writer), `v5nft`, DHCP/DNS (`dnsmasq`), IPv6 (`RA`/`DHCPv6`/`ULA`; PD stretch), multi-WAN (`fwmark`, policy routing, probe, failover), guest isolation, basic GUI/API, 24 h regression, frozen uplink link interface (`uplink.json`/`login.plugin`/`v5.uplink.plugin.v1`, legacy `AUTHD_CMD` deleted per ADR-0054) + TTL/MAC design.
- **M3 Criteria**: wired WAN/LAN, DHCP/DNS, NAT, port forwards, IPv6, guest isolation, multi-WAN failover; NAT throughput >= 80% baseline; 24 h reliability per `reliability.md` M3 buckets (`<5s` < 5/d, `>5s` < 1/d, `>20s` 0/24 h & < 1/7 d).

### P4 WiFi (W14–W20, 29–41 days)

- **P4.1–P4.7**: `mt76`/`mt7996e` build + PCIe probe, stock firmware/EEPROM mapping, `hostapd` (2.4/5 GHz, WPA2/WPA3, guest BSS), 160 MHz/MLO/802.11be capability matrix, 20 clients / 24 h / throughput >= 80% baseline, LED/recovery, fallback decision.

### P5 Modem (W16–W24, 56–74 days; committed only after G3)

- **P5.0–P5.9**: G3 landing, CCCI/`ccmni` verification, `libmipc`, `v5modemd` data call (act/deact, APN, MTU), SIM/IMSI/ICCID/PIN/registration/signal/airplane mode, cell/band/ENDC/lock/PLMN scan/SMS, `ccmni` netlink integration with `v5netd`, 24 h stability, `ccci_mdinit`/fsd/rpcd replacement (`B2 <= 3`), cellular GUI/API.

### P6a Features & Hardening (W20–W23, 45–62 days)

- **P6.1–P6.8**: USB gadget (RNDIS/ACM; optional ADB), LED/fan (`v5led`/`v5fan`), NTP (`v5time` with unsync marker), signed OTA updates (`v5update` + anti-rollback + key custody), security hardening, full `v5webd` + Primer SPA, >= 30 fault injections, runbooks.

### P6b Modem Integration (W25–W27, 14–18 days)

- **P6.9**: cellular GUI/alerts integration and modem fault injection (6–8 d).
- **P6.10**: V4->V5 migration & cutover rehearsal (**cancelled 2026-12-03**: V4 retired).

### P6c OpenWrt Package/Library Source & Compatibility Plane (ADR-0024, 8–12 days)

- **P6.11–P6.13**: package `iproute2`, `ca-certificates` from pinned `sources.lock`; musl runtime + `libubox`/`libubus`/`libuci` + managed `ubusd.svc`; first OpenWrt app (`urngd`) admitted under ADR-0024's five rules (delivered and verified on `alpha.29`; BusyBox `ip` applet removed in favor of `iproute2` 6.18.0, keeping 417 BusyBox applets).

### P7 Soak and Drills (W28–W37, 33–42 days)

- **P7.1–P7.6**: soak rig, 30-day calendar soak with daily 04:00 reboot, `p26` rollback & slot-B boot drills (>= 3 each + 1 fault injection; V4 cutover cancelled), acceptance report, delivery package, retrospective.

---

## 5. Optional ADB Plan

ADB is a normal-mode auxiliary channel only (never boot/recovery). Off by default; enabled only in explicit `V5_PROFILE=dev` builds; `prod` images contain zero `adbd`, `authorized_keys`, or root ADB (asserted at image level by X03b).

---

## 6. Test Matrix Summary

- **Boot (`B01`–`B06`)**: 10 cold boots (>= 9/10), A-slot > 3 fails -> B-slot boot (`p39` unchanged), rootfs mount fail -> recovery, power cut during `p26`/`p25` update, `bootctrl` readback + four-fold gate.
- **Services (`S01`–`S05`)**: kill core services (`<= 5 s` restart), state transition (`detect <= 1 s / publish <= 1 s / render <= 1 s / total <= 3 s`), log full/rotate (`2 s` alert), corrupt config rollback, disk-full guard.
- **Network (`N01`–`N06`)**: DHCP/DNS, NAT/port forwards, multi-WAN failover (`<= 15 s`), IPv6, guest isolation, 24 h M3 contract.
- **WiFi (`W01`–`W06`)**: PCIe/fw, 2.4/5G association, WPA2/WPA3, 160 MHz/MLO matrix, 20 clients/24 h, throughput >= 80% baseline.
- **Modem (`M01`–`M07`)**: CCCI/`ttyCMIPC`/`ccmni`, SIM/PIN, data call, reconnect/airplane, band/cell lock/ENDC, SMS, 24 h stability.
- **USB / HW / Time / Partition (`U01`–`U03`, `H01`–`H02`, `T01`, `P01`–`P02`)**: RNDIS, ACM/ADB, unplug/replug, LED/fan readback, thermal/watchdog, NTP unsync marker, `p39` hash, `p25`/`p26` >= 10% margin.
- **Cutover (`C01`–`C03`)**: **cancelled 2026-12-03** (V4 retired).
- **Management / Update (`G01`–`G04`)**: GUI pages, API auth, plugin isolation, signed update / anti-rollback / rollback.
- **Security (`X01`–`X05`)**: port scan (19 listeners, 2 owners, zero WAN bindings per [port-surface](reference/port-surface.md)), SSH key-only, ADB off at runtime and absent in `prod` images, binary inventory (0 vendor `.ko`), SBOM/CVE/licenses.
- **Soak (`Z01`–`Z03`)**: 30-day calendar M3/M4 pass, bounded resources, reboot attribution.

---

## 7. Operations, Resources, and Risks

- **Resources**: baseline 2.5–3 FTE, 32–45 weeks (338–464 person-days); roles: Lead, Kernel/BSP, Userspace/Net, Test/Ops, Security/Review.
- **Risks (`R1`–`R17`)**: Modem data-call/ccci_mdinit fallback (`B2 <= 3`), WiFi mapping/throughput fallback (R1 exception max 1 bundle), `boot.img <= 32 MiB` / `rootfs <= 128 MiB` budgets, 6.18 stability, license/SBOM clearance, schedule/scope trims, security regressions, `p39`/power-cycle guards, update signing/anti-rollback, soak definitions.
- **Global stop-loss**: if G2 or G3 fails, do not commit to full M6; if SC-2 < 95% or `B2 > 3` before M6, do not enter soak; any unexpected `p39` hash change halts all writes immediately.

---

## 8. Review Disposition Summary

- **Blockers B1–B4 (closed in v1.1)**: `p39` write set + full-disk disaster exception (`B1`), four-fold `p26` mount gate (`B2`), G3 2–3 week modem spike (`B3`), dedicated V5 repo placement (`B4`).
- **High H1–H16 & Medium/Low M1–M10, L1–L4 (closed in v1.1)** and **Delta Review N1–N4 (closed in v1.2)**: bottom-up effort reconciliation, MVP/M3 alignment, split 1 s latency budgets, and R1 vendor WiFi separation.
