# Hardware and driver surface: what is still missing (2026-11-16)
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/hardware-driver-gaps.md`; see [what `docs/archive/` means](../README.md).

> **This is a dated audit snapshot, not a state owner.** The capability state
> lives in [checklist-state.tsv](../../reference/checklist-state.tsv) (regenerate with
> `python3 tools/checklist/checklist.py check`); the per-area history lives in
> [project-state.md](../../reference/project-state.md); the frozen requirement set is
> [V5_PARITY_MATRIX.md](../../reference/V5_PARITY_MATRIX.md); replacement status is owned by
> [vendor-components.md](../../reference/vendor-components.md). This page owns one thing: the
> **gap analysis of the hardware and driver surface** as it stood on
> 2026-11-16 for release `5.0.0-alpha.24`, plus the documentation
> contradictions that make an audit of that surface read wrong. Where this page
> and the checklist disagree, the checklist wins and this page is the defect.

## 1. Question and method

The question: after alpha.23 - wired LAN, WiFi AP with MLO, USB device mode and
the 5G data path all work - what is still missing at the **hardware and driver
surface**, specifically:

1. capabilities the vendor firmware (and therefore the V4 workspace) has and V5
   does not;
2. closed-source binaries still in use, with the non-redistributable ones named
   as such;
3. experiments and tests that are planned (or implied by a TODO row) but have
   never been run.

Method: a read-only pass over the tracked tree on 2026-11-16 - configuration
fragments, boot scripts, source tree, build tooling, registries, patches and the
investigation pages - checked against the two state owners above. No device was
opened, no partition was read or written, and no build was run. Repository gates
were executed as the only "measurement": `doccheck`, `linkcheck`, `v5check`,
`toollint` and `checklist check` (all green at audit time, which is itself a
finding - see section 6).

Two rules from the front door shape the findings. A replacement is **proved**,
not demonstrated ([substitution-protocol.md](substitution-protocol.md)), so
"works" here means the three parts held; and the judged set must equal the
object, so "no vendor daemon" was checked against the shipped defaults in the
tree, not against a log line.

## 2. Where the surface stands, subsystem by subsystem

Status words: **works** = exercised on hardware with a written record;
**partial** = part of it works and the missing part is named; **empty** = the
capability is not implemented or never measured.

| Subsystem | What exists today | Status | What is missing |
|---|---|---|---|
| SoC plumbing (eMMC, UART, I2C, SPMI, PCIe) | 6.18.44 plus the tracked [patches/kernel](../../../patches/kernel); I2C needs [0008](../../../patches/kernel/0008-i2c-mt65xx-mt6990.patch), SPMI needs [0002](../../../patches/kernel/0002-spmi-mtk-pmif-mt6990.patch) | works | nothing known; SPMI stays loadable because this tree has no VLP clock provider |
| Wired Ethernet (two jacks) | `eth0` = RTL8211F (LAN), `eth1` = RTL8221B (uplink); SGMII in-band fixed by [0005](../../../patches/kernel/0005-pcs-mtk-lynxi-mt6990-sgmii-inband.patch); since g18 the tracked DT also carries the vendor's PHY reset line (`ethphy5` GPIO 51, `ethphy7` GPIO 53, `GPIO_ACTIVE_LOW`, 15/500 ms) and it survives into the running tree (`/proc/device-tree/.../reset-gpios` read on the box 2026-11-25) | works | no PHY interrupt or per-PHY power GPIO in the record (only reset); the one boot that came up with `carrier 0` and recovered on `down`/`up` has no cause ([project-state.md](../../reference/project-state.md)) |
| WiFi | source `mt76/mt7996e` + source `hostapd` 2.12 and the OpenWrt ap-mld build; dual band and one cross-band AP MLD `ap-mld0`, 5 GHz at 160 MHz with DFS CAC | partial | guest BSS isolation, 20-client and throughput tests; WPA3-SAE is absent from the shipped ap-mld build (its internal crypto has no EC); on-air 160 MHz client throughput; variant-correct efuse/EEPROM readback; the WiFi LED list-corruption warning is unexplained ([source-built-wifi-implementation.md](../../investigations/source-built-wifi-implementation.md)); no RF-coexistence coordination (the vendor ran `wifi_md_coex.ko`) |
| USB device mode | `ncm ecm` gadget in [S18usb](../../../rootfs/etc/rc.d/S18usb), identity `0x2c7c:0x7006`, host enumerates, ICMP and SSH cross the cable on A-to-C and C-to-C | works | no getty on the ACM console; throughput never measured; host role deliberately not built ([ADR-0016](../../adr/0016-usb-device-mode.md)); ADB waits on an ADR |
| Baseband / CCCI | 25 `/dev/ccci_*` nodes, 15 ttyCMIPC, 21 ccmni, dpmaif; `v5mdboot`, `v5rpcd`, `v5mdfs` are V5 source and are the shipped defaults | partial | no `/dev/ccci_md_log` on this kernel at all, so modem-side logs cannot be collected ([ccci-rpcd-fsd.md](../../investigations/ccci-rpcd-fsd.md)); `spm_is_md1_sleep()` is a stub and [0007](../../../patches/kernel/0007-ccci-flight-mode-wait-bounded.patch) only bounds the wait; no PPE/HNAT offload (see section 3); the dial still has no watchdog ([CHANGELOG.md](../../../CHANGELOG.md), alpha.23 "Still open") |
| Power / RF rails | SPMI probes, the MT6361 answers on USID 4, the recovered register map reads back as predicted | read-only | no regulator driver exists in 6.18 ([mt6361-regulator.md](../../reference/mt6361-regulator.md)); the buck voltage ramps are only partly recovered and no rail has ever been written. Not a blocker: the modem drives its own rails |
| Hardware monitoring (LED, fan, thermal, watchdog) | the kernel half is live on the 2026-11-16 boot: 13 thermal zones report (soc_max 44 C at idle), `pwm-fan` binds as `hwmon0`/`hwmon1` (tach 2569 rpm, `pwm1` 100) and thermal drives `cooling_device0`/`1` to 6/6, `/dev/watchdog` and `/dev/watchdog0` exist | partial | the LEDs are the dead branch: the DT node is `compatible = "mediatek,pwm-leds"` while the kernel carries the generic `leds-pwm` (`CONFIG_LEDS_PWM=y`, matches `pwm-leds`), so `/sys/devices/platform/pwmleds` never binds and `/sys/class/leds` holds only `mt76-phy0` - the front panel and the DT's `backlight` child are dark. Nothing in `src/` reads the zones, the fan or the watchdog and nothing feeds `/dev/watchdog`; checklist row 59 still says "config only" |
| Time | no RTC driver: the MT6685 carries one at SPMI USID 9 that restarts at power-on (measured 2026-11-24, [rtc-hardware](../../investigations/rtc-hardware.md)); `RTC_CLASS` is built | empty | no time service: nothing marks an unsynchronised clock or stops a fake date from being written (P6.3 untouched) |
| Update and signing | p25 is signed with the external MediaTek mt2737 `sec_level_0` test chain ([p1-build.md](../runbooks/p1-build.md)) | empty | no updater, no signature trust chain, no anti-rollback, no recovery verification; the production key ceremony is open |

Sizing, quoted from the checklist at audit time and only to show where the hole
is: 29 of 72 rows done, 20 partial, 19 todo, 1 blocked, 3 n/a, weighted 57.2%;
the four empty groups are Hardware 0/2, Time 0/1, Update 0/2 and Reliability
0/4.

## 3. Capabilities the vendor firmware (and V4) had and V5 does not

Every row is a capability that ran on this board under the vendor system, with
the vendor artifact named. Where V5 has no counterpart, that is stated; where it
has a partial one, the gap is named.

| Capability | Vendor / V4 artifact | V5 today | Consequence |
|---|---|---|---|
| WiFi/modem RF coexistence | `wifi_md_coex.ko`, `conninfra`, `connac_if` ([baseline-v4.md](baseline-v4.md)) | nothing | two radios transmitting at once is the normal CPE case and nothing coordinates them; never measured |
| Hardware NAT offload for the modem data path | `hw_nat.ko`, `mapfilter.ko` | `CONFIG_HW_NAT=y` with no module; the PPE hook is NULL and [0004](../../../patches/kernel/0004-ccci-dpmaif-deliver-without-ppe.patch) / [0006](../../../patches/kernel/0006-ccci-dpmaif-recycle-med-hnat-info.patch) only stop that from stalling the ring. Since `5.0.0-alpha.47` (`5.0.0-alpha.47.dev.2`), `v5nft` enables Linux SW `flowtable` offload (`[OFFLOAD]`) and `v5statsd` reads per-client bytes via `ctnetlink` (`[HW_OFFLOAD]` stays `0`: `mt6990_data` in `mtk_eth_soc.c` sets `.offload_version = 0, .ppe_num = 0`) | software fast-path offload (`nf_flow_table`) works and cuts router forwarding `sys%`, while MT6990 PPE ASIC bypass remains absent |
| WiFi WED hardware offload (`mt7996e` ↔ Ethernet DMA) | `mtk_wed.ko`, WO firmware | `CONFIG_NET_MEDIATEK_SOC_WED=y` is compiled in, but MT6990 has no `wed`/`wo` DT node in `mt6990.dtsi`, `mt6990_data` leaves `.offload_version = 0`, and no `mtk_wo_*` firmware is present; `mt7996e wed_enable=Y` therefore cannot attach (`-ENODEV`). Audited 2026-12-07 on `5.0.0-alpha.47.dev.3` | no direct WiFi ↔ wired PPE/WED silicon bypass; with `S45v5irq` pinning `mt7996e` (IRQ `213`) on CPU 0 and `eth0` on CPU 1/2 plus `bridge-nf-call-iptables=0`, live 77–100 Mbps LAN streaming measured `89.3%` total CPU idle and `0` drops, so kernel/DTS WED porting is deferred until bandwidth requires it |
| Multiple BSS / guest isolation | vendor `wpad` multi-BSS | hostapd supports it; no experiment exists | checklist row 29 is `blocked` on a switch that is not fitted, while row 41 (guest BSS) is simply `todo` |
| 20 clients, 24 h, throughput | vendor had a baseline that V4 never captured | untested | no quantified WiFi acceptance exists |
| WPA3-SAE / DPP on the shipped AP build | vendor had SAE | only the older hostapd build proved SAE; the ap-mld build is WPA2-PSK because its crypto backend has no EC | the deployed profile is WPA2 only until an OpenSSL-class backend is built |
| Vendor MLO/EHT event contract | vendor private nl80211 events | the OpenWrt ap-mld patch groups an MLD by interface name instead | parity is at the behaviour level, not the event level; a hostapd upgrade can reopen the wall |
| Modem log transport | `/dev/ccci_md_log` plus a mdlogger-class reader | the node does not exist on this kernel | diagnosis relies on the trace file the modem writes through the file service |
| Modem sleep-state query | real `spm_is_md1_sleep()` | stub that now answers "asleep" | a modem stop cannot know whether the MD really slept; no deep-sleep coordination |
| NVRAM first-boot initialisation | `nvram_daemon`'s `FILE_VER` check, data recovery and `PRODUCT_INFO` | `v5modem-nvram` writes the readiness marker only ([vendor-replacement-gaps.md](../../investigations/vendor-replacement-gaps.md)) | a blank, restored or factory-reset board would be told "NVRAM ready" with nobody having created the records |
| Modem timezone and `/data/ccci_cfg` | `ccci_mdinit` loads UCI and writes the per-modem timezone | nothing | `+CCLK`, modem logs and any record carrying local time are silently offset |
| Modem log configuration and `/dev/devmap` | `ccci_mdinit` | nothing | diagnostics only |
| Dial supervision | V4 `dial_keeper`; the vendor client retried internally | the readiness window reports a lost bearer but nothing re-dials | a dead route stays in the table, measured on 2026-11-16 |
| LED policy | V4 `led_mgr` (absolute level every 2 s plus read-back) | nothing | front panel dark; the two V4 lessons (edge-triggered writes lie, an indicator must follow the data plane) are unclaimed |
| Fan policy | vendor fan control with tachometer | `v5fan` applies a ladder measured on this kernel - the vendor's five levels and two above them (2026-12-03; [health-plane](health-plane.md)) | until `v5fan` the fan ran at its boot duty alone (2569 rpm, `pwm1` 100, whatever the temperature): the thermal governor never drove it - the DT binds no cooling device to `soc_max`'s fan trips, because the vendor's curve was a userspace program not carried. `v5fan` reads `soc_max` every 5 s, writes the duty and reads it back; the second fan has no tach and is not driven. Measured on the box the same day: each duty's rpm, and the real fan walked through all eight levels by the binary run from `/data` against a scripted `soc_max` |
| Thermal / watchdog supervision | vendor hwmon curves and a fed watchdog | thermal zones (`v5hwmon`) + multi-signal `/dev/watchdog` feeder (`v5wdog`, `mtk-wdt` 31 s timeout since `alpha.42`) + the fan ladder (`v5fan`) | closed: runtime watchdog, thermal telemetry and a fan ladder measured on this kernel, on the box since `alpha.43.dev.4` (row 59 done). Nothing throttles here besides the fan: no `cpufreq`/`devfreq` is registered, so the 95 C passive trips bind nothing |
| Time discipline | vendor NTP client and fake-date suppression | `v5timed` (SNTP, closed row 60) | closed since `alpha.26` |
| Signed A/B update with anti-rollback | vendor updater | `v5update` (`v5.update.v2` symmetric A/B) + `v5slot` + `v5trial` auto-rollback | closed since `alpha.32` (v1) / `alpha.42` (symmetric A/B, [ADR-0050](../../adr/0050-dual-v5-ab-slots.md)) |
| TTL/MAC rewrite and the uplink plugin socket | V4 gateway stack plus the private plugin | design only ([ttl-mac-design.md](ttl-mac-design.md), [uplink-socket.md](uplink-socket.md)) | uplink identity masquerading is unavailable |

## 4. Closed-source binaries still in use

### 4.1 Inside the release image

**Empty since 2026-11-16.** Alpha.23 was the last image that shipped vendor
userspace: `iw` 1.0 from the p39 vendor rootfs (141,608 B) with
`libnl-tiny.so.1` (67,992 B), staged by
[wifi_overlay.py](../../../tools/build/wifi_overlay.py) on a recorded exception
because [S35lan](../../../rootfs/etc/rc.d/S35lan) needs to create `ap-mld0` for MLO
and `wlan1`/`wlan2g` for the dual-BSS fallback, and hostapd cannot create its
own netdev here.

That gap is now closed in source:
[/usr/sbin/v5wifid](../../../src/v5wifi/v5wifid.c) does the three nl80211 calls
(`NEW_INTERFACE` with and without a chosen address, `DEL_INTERFACE`) over
generic netlink with no libnl, the overlay stages no vendor file at all, and the
tool is proved on the device - including a live rebuild of the running AP
([the investigation](../../investigations/iw-replacement.md)). The registry keeps
the pair at `instrument` until an image without `iw` boots and holds
([vendor-components.md](../../reference/vendor-components.md)).

Two things from this row are worth keeping when it is read again:

- **Licence.** `iw` was GPL-2.0 and `libnl-tiny` LGPL-2.1 with no row in
  [sources.lock](../../../sources.lock), which contradicted
  [legal-review.md](../../reference/legal-review.md) section 3 for as long as it shipped. The
  lesson is not the licence, it is that a *recorded exception* silently outlived
  the exception.
- **No gate sees an image.** `v5check` validates the repository and never
  inspects a squashfs, so a vendor binary can still be staged into an image
  without any check noticing. That hole is unchanged by this replacement and is
  the first item of section 7.

`regulatory.db` and `regulatory.db.p7s` also ship, staged from
(local workstation capture) rather than from a pinned source; they are upstream
signed and redistributable, so this is a provenance gap (no `sources.lock`
row, an open item in
[vendor-residual-and-replacement.md](../../investigations/vendor-residual-and-replacement.md)),
not a licensing one. The thirteen `mt7992_*` firmware files in the image are the
official linux-firmware set that [p4-firmware-inventory.tsv](../../../packages/p4-firmware-inventory.tsv)
already pins as redistributable.

### 4.2 On the device, outside the image

| Object | Where | In the image | Redistributable | Role today |
|---|---|---|---|---|
| LK, TEE, `md1img`, `md1dsp`, `spmfw`, `pi_img`, `dpm`, `medmcu`, `sspm`, `mcupm` | p15-p24 and p28-p37 | no | no ([firmware.lock](../../../firmware.lock)) | boot chain and modem firmware; the floor no source tree in this project can remove |
| vendor `p5bundle` (`ccci_fsd`, fourteen libraries, the musl loader) | `/data/v5/modem` | no | no (its manifest says `not_for_shipping`) | not executed: `SHIPPED_MDFS=v5` in [v5modem-up.sh](../../../src/lg6151m-modem/lg6151m-modem-up.sh); kept as the recorded fallback and as the control in substitution cells |
| vendor NVRAM views (ext4, mounted read-write under `/mnt/vendor`) | data partitions | no | data, not code | read and written by `v5mdfs` for the modem |
| vendor slot B (kernel 5.15.134 + rootfs p39) | p38/p39 | no | no | rollback floor ([ADR-0003](../../adr/0003-p39-disaster-restore.md)); nothing in the boot path mounts it |

### 4.3 A dependency that is not a binary

Every p25 image must be signed with MediaTek's **mt2737 `sec_level_0`
ROOT/IMAGE test chain**. The signer is external, the keys are not ours, and the
production key ceremony is still open ([p1-build.md](../runbooks/p1-build.md)
section 7). The repository is therefore reproducible as source but not as a
bootable artifact without a third party's test keys - worth stating next to the
firmware floor, because it fails at exactly the same moment (a rebuild on a new
machine).

### 4.4 What is source now, as the control

For contrast, the boot chain contains **no vendor daemon**: `v5mdboot`,
`v5rpcd` and `v5mdfs` are the shipped defaults and are the binaries in the
image, `v5modemd` owns the dial, `v5rpcd` answers the RPC surface,
`hostapd`/`hostapd.mlo`, `nft`, `mt7996e.ko`, BusyBox and dropbear are
source-built, and the vendor daemons are fallbacks selected only by
`V5_DAEMONS`/`V5_*_IMPL`. That is what makes the `iw` row conspicuous: it is
the single exception left on the path.

## 5. Planned but unexecuted experiments and tests

### 5.1 Driver and hardware experiments with a named instrument

| # | Experiment | State | Precondition |
|---|---|---|---|
| 1 | `v5wifid`: nl80211 NEW/DEL_INTERFACE to replace the vendor `iw` | **done 2026-11-16** on the device; promotion to `replaced` waits for an image without `iw` to boot ([iw-replacement.md](../../investigations/iw-replacement.md)) | - |
| 2 | guest BSS isolation on the AP | never run (checklist row 41) | none; hostapd supports multiple BSS |
| 3 | 20 clients over 24 h | never run (row 42) | 2 |
| 4 | WiFi throughput against the V4 baseline | never run (row 43) | the baseline itself was never captured (row 32; [performance-baseline.md](../../runbooks/performance-baseline.md) is still a draft runbook) |
| 5 | on-air 160 MHz client throughput | open since 2026-11-13 ([wifi-dual-band-mlo.md](../../investigations/wifi-dual-band-mlo.md)) | a client that takes 160 MHz |
| 6 | WPA3-SAE/DPP on the ap-mld build | blocked on an OpenSSL-class crypto backend | build work first |
| 7 | variant-correct efuse/EEPROM readback (`var.type`, `var.fem`) | **read 2026-12-03**: the driver's own log says the efuse's block 0 carries no device id and the radio runs `mt7992_eeprom_23.bin` in flash mode ([p4-wifi.md](../../investigations/p4-wifi.md), E15); row 36 stays `partial` until the Lead rules on that reading | an image that logs which efuse blocks answer `valid` - the next read, if wanted |
| 8 | WiFi LED list-corruption warning | unexplained; no root cause claimed | a bring-up window that reproduces it |
| 9 | modem AT registration (CREG still reports 0,0), full SIM identity read-back, SMS | registration **closed 2026-12-03**: `+C5GREG` answers `0,1` and the fact is the modem's own (row 52 `done`, [p5-modem.md](../../investigations/p5-modem.md)); CREG and CEREG still answer `0,0` on NR; identity read-back (row 51) and SMS (row 53) `partial` | a device window |
| 10 | modem 24 h stability | never run (row 55) | 9 |
| 11 | blank or erased NVRAM first boot (the `FILE_VER` path) | described as a future hazard, never tested | a board whose NVRAM can be lost, or a verified backup |
| 12 | timezone/`ccci_cfg` propagation and `devmap`/mdlog configuration | not implemented, so not testable | implementation first |
| 13 | MT6361 regulator write, and recovery of the buck ramps | deliberately unattempted | two independent selector verifications |
| 14 | LED, fan, thermal and watchdog read-back (rows 58-59) | never run; the kernel side is live | a driver match for `mediatek,pwm-leds` (or a DT fixup to `pwm-leds`) before an LED can even be measured |
| 15 | NTP unsynchronised-clock behaviour (T01) | never run (row 60) | a time service |
| 16 | signed update, anti-rollback and recovery verification (G04) | never run (rows 61-62) | the production key ceremony |
| 17 | USB throughput, ACM getty, ADB (`ffs.adb`) | open items in [usb-capability.md](../../investigations/usb-capability.md) | an ADR for ADB |
| 18 | the `eth0` `carrier 0` first boot | **reproduced 2026-11-25** after a panic reset; **seen mid-run on 2026-11-30** (`alpha.41.dev.4`, `eth0` NO-CARRIER while link partner was 1 Gbps up). Since `alpha.42.dev.5` (`PR #192`), `v5netd` runs bounded runtime carrier self-healing (`eth_heal.c`: polls PHY `BMSR` / `operstate`, down/up bounded at 1/60 s and 3/hour) | boot: closed by `S35lan`; runtime: mitigated by `v5netd` `eth_heal.c` |
| 19 | `v5netd` applying on the device | closed: `v5netd` runs as `v5netd.svc` and reconciles `eth0`/`br-lan`/`usb0` + arbiter at runtime | closed |
| 20 | ten cold starts, and a recovery initramfs | partial (rows 2 and 4) | a 10-cold-start campaign, automatable since 2026-11-14 (power-cycle) |
| 21 | the LAN port's send queue, stopped for good - seen after a cable replug, and once with no link event on record | **root cause fixed in `g26` (`2026-12-02`, [0021](../../../patches/kernel/0021-net-ethernet-mtk_soc_eth-mt6990-fix-qdma-reclaim-free-count.patch)):** the MT6990 QDMA TX completion loop subtracted processed count from `free_count` on the non-ring-mapped `dtx` side and miscomputed the GSO wake threshold (`g19..g25` history kept in `eth-tx-and-modem-dl-stalls.md`). Verified live across both Slot A and Slot B on `alpha.42.dev.5` | closed in `g26`; monitor over 24 h soak (row 31) |

### 5.2 Test-matrix rows never attempted

IPv6 RA/DHCPv6/ULA (26), DMZ/dNAT (25), multi-WAN failover (28 - `S36wan`
installs a standby default and nothing probes it), dnsmasq packaging (24, built
once and never shipped), 24 h reliability (31), NAT throughput (32), fault
injection of at least thirty cases (70), state latency measured on the device
(69), the thirty-day soak (71), cutover and rollback (72), the inbound port
audit (64, done 2026-11-18) and CVE scanning (65), the SSH audit log (63's open
clause - the password path itself is gone since 2026-11-18),
the three GUI rows (66-68). Most are network or service work, not driver work;
they are listed because several of them are the only acceptance a driver-level
claim would ever get.

### 5.3 Close them, do not carry them

- **DSA/AN8855 on hardware (row 8).** The board has no switch: the vendor's own
  `gsw@0` node never binds, the vendor system bridges two MACs into `br0`, and
  a 27-address scan on 2026-11-09 timed out at every address
  ([dsa-an8855.md](../../investigations/dsa-an8855.md)). The row should be
  `n/a`, not `partial`.
- **Guest isolation blocked on DSA (row 29).** That block reason is invalid -
  a VLAN on the one LAN port, or a guest BSS, delivers the capability. It is a
  must row parked behind hardware that does not exist.
- **The ADR-0008 vendor-WiFi exception.** Not needed and not enabled; keep it
  closed rather than as a latent option.

## 6. Documentation that contradicted itself (settled 2026-11-16)

These were found while auditing and each one changed the answer to one of the
three questions above. None was caught by a gate: `doccheck` checked front
matter and dates, not content, and the checklist had no freshness clock at all.
Every row below was settled against the device on 2026-11-16 with a read-only
SSH probe ((local workstation capture)), and the repairs landed
with the three new rules in 6.2.

### 6.1 What each one said, and what settled it

| # | Where | It said | The device or the tree says | Repair |
|---|---|---|---|---|
| D1 | [checklist-state.tsv](../../reference/checklist-state.tsv) row 5 | "`S98v5boot` is a stub and nothing writes bootctrl; TRY_A read 0 in every snapshot, so the mechanism is unproven" | `/data/v5/logs/boot.log`: `rcS: start S98v5boot` then `bootdone: TRY_A cleared (was 02), slot A`; 20 such lines across two log files, TRY_A 01/02 before and 00 after, `/run/v5/bootctrl.bin` and p1@2060 both `0f000100000e00010000`; the script is the repo's, byte for byte (sha256 2c38d454...) | row 5 -> `done` |
| D2 | checklist row 48 | "only the vendor file service `ccci_fsd` remains" | the image carries no vendor binary at all: `v5rpcd`, `v5mdfs --serve` and `v5mdboot` are the running roles and `/usr/sbin` holds no `ccci_*`; `ccci_fsd` lives on `/data/v5/modem` for the substitution cell | row 48 re-noted, evidence moved to the registry |
| D3 | [vendor-components.md](../../reference/vendor-components.md), the file that **owns** replacement status | "the vendor binary therefore stays the default for this role", and the image it named was `5.0.0-alpha.19.dev.4` | `SHIPPED_MDFS=v5` in the shipped [v5modem-up.sh](../../../src/lg6151m-modem/lg6151m-modem-up.sh) and the slot-A boot runs `v5mdfs`; the device measured then was `5.0.0-alpha.24` | corrected in both places |
| D4 | checklist row 40 | "a phone associated over MLO (2822 Mbps negotiated)" | the AP MLD is up and bridged, but no station was associated at the probe, the guest BSS is commented out, and both this project's snapshot and the investigation keep on-air MLO **aggregation** open; 2822 Mbps is one link's negotiated rate | row 40 re-noted |
| D5 | [wifi-capability-matrix.md](wifi-capability-matrix.md) | an "`alpha.7` status" table, still `active` | every availability row has inverted since alpha.7 | doc marked `superseded` with a pointer to the investigation |
| D6 | [V5_PARITY_MATRIX.md](../../reference/V5_PARITY_MATRIX.md) rows 29 and 30 | "V4 status: 4-port switch"; "blocked on DSA" | the board has no switch (E10 in [dsa-an8855.md](../../investigations/dsa-an8855.md)): empty `mdio-bus`, `gsw@0` never binds, a 27-address scan times out, `br-lan` is two MACs | both cells corrected under a dated note; checklist row 29 is no longer `blocked` |

D4 is the one that taught the rule: the row was `done`, its evidence pointer
was `active`, and neither document could win, because nothing compared them.

### 6.2 What the audit mechanism was missing

Three rules, added in the same change, each tied to a row above:

- `doccheck` now holds a doc that asserts **what the device runs** to
  `_local/flash-state.tsv`, the single owner of that fact
  ([ADR-0015](../../adr/0015-image-provenance.md)). That is D3: one sentence,
  eleven releases stale, invisible to every gate.
- `doccheck` now requires a `superseded_by` to resolve to a document that
  exists, so retiring a document (D5) is an act rather than a label.
- `checklist.py` now requires a row's `evidence` to exist and to not be a
  superseded or archived document, and the state file carries a
  `# reviewed:` date that goes stale after 45 days - the schedule the checklist
  never had.

Still stale, lower impact, and not fixed here:
[vendor-residual-and-replacement.md](../../investigations/vendor-residual-and-replacement.md)
still prices the modem replacement at 9-17 weeks with the dial and the file
service open. (The other document this paragraph used to name,
[binary-inventory.md](binary-inventory.md) and its B2 budget of three
candidates, was corrected on 2026-12-03 with
[ADR-0053](../../adr/0053-modem-vendor-exception-ends.md).)

## 7. Recommended order

Ordered by risk removed per unit of work, and each item names the gate it would
close.

1. **`v5wifid` (3-5 days).** Removes the last vendor userspace binary from the
   image, the GPL source obligation that comes with it, and the only X04-style
   hole no gate can see. Add the image-content check to `v5check` in the same
   change.
2. **Make the image's contents visible to a gate.** D1-D5 are repaired and the
   three rules in 6.2 now fail the build if they recur, but no gate reads an
   *image*: `v5check` scans this repository, so a vendor binary staged into a
   squashfs is invisible unless someone looks. That is the one hole left in the
   audit surface, and it is worth closing before the next release.
3. **Guest isolation by VLAN or guest BSS, and close rows 8/29.** Frees a must
   row from a block reason that hardware disproved.
4. **Hardware monitoring in one pass:** bind the LEDs first (a `leds-mtk-pwm`
   match for `mediatek,pwm-leds`, or a DT fixup to the generic `pwm-leds` with
   `pwms` per child), then a `v5led` that writes absolute levels and reads them
   back, a fan curve with tach read-back (`v5fan`, 2026-12-03), thermal
   telemetry into the state bus, and a fed watchdog. The kernel half already
   runs, so this was userspace; it clears rows 58-59.
5. **A dial watchdog and a time service (2-3 days each).** The first fixes a
   dead route that has already been measured; the second stops the system from
   believing a fake date.
6. **Capture the V4 baseline before any throughput claim.** One night unlocks
   rows 32 and 43, which no amount of driver work can settle otherwise.
7. **Then the modem tail** - `md_log`, the SPM sleep query, the three
   `ccci_mdinit` behaviours (F1-F3), SMS/CREG, 24 h - in the order
   [p5-modem.md](../../investigations/p5-modem.md) already sets. Record the MT6361
   regulator as a design question, not a blocker, so nobody builds a driver for
   a rail the modem drives itself.

## 8. What is not a gap

Recorded so the next audit does not spend a window on it: the AN8855 four-port
switch (no hardware), the HD3SS3220 Type-C controller (not populated, and both
cable types attach without it), 6 GHz (the MT7992 is a 2.4/5 GHz part), the RTC
(no battery-backed clock on the board), USB host role (excluded by ADR-0016),
and the MT6361 regulator (the modem drives its own RF rails).

## 9. Evidence and reproduction

Everything above is derived from tracked files; the commands that produce the
state numbers and the gates are:

```sh
python3 tools/checklist/checklist.py check
python3 tools/check/doccheck.py
python3 tools/check/linkcheck.py
python3 tools/check/v5check.py
python3 tools/check/toollint.py
```

Device state at the time of the audit is owned by
`_local/flash-state.tsv`: p25 `boot-g14.img` (kernel
`6.18.44-v5 #28`) and p26 the alpha.23 release image. No device was contacted
for this page, so every hardware claim here is a claim about the recorded
evidence, not a new measurement.
