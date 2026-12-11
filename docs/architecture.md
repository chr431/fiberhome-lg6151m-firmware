# V5 Architecture

> Scope: AP-side firmware. The modem, WiFi firmware, bootloader, and coprocessor firmware remain vendor B0 islands.

## 1. Design rules

1. **One writer per domain.** Network, modem, WiFi, state, logs, and health each have one owning service. Consumers read state or call an API; they do not write the domain directly.
2. **State is a published fact.** Services publish a versioned `state.json` by atomic rename; GUI, LED, and API read the same version.
3. **Supervision is explicit.** `v5super` owns process lifecycle for alpha.7 (ADR-0005/0006); procd/ubus/hotplug are a deferred spike. `v5health` owns semantic health and restart budgets, and the shape of that judgement -
checks as data, four values, bounded verbs - is [ADR-0018](adr/0018-health-plane.md).
No shell watchdog loop is a primary supervisor.
4. **Recovery is bounded.** Every recovery path has a timeout and an observable outcome. A failed gate stops; it never guesses.
5. **Source first.** AP-side daemons and libraries are built from source. B0 islands and B2 quarantine are listed, hashed, and justified.
6. **No hidden write paths.** The routine write set is the **inactive** slot's pair (`p38`/`p39` from A, `p25`/`p26` from B) plus `p1[2060..2069]` ([ADR-0050](adr/0050-dual-v5-ab-slots.md)); the active rootfs and every B0 partition stay read-only.

## 2. Layers

```text
L4  management   v5webd (HTTPS/API), v5ctl (CLI), plugins
L3  services     v5state, v5logd, v5health, v5netd, v5modemd, v5wifi,
                 v5super (the supervisor, ADR-0005), v5qos, v5fw, v5timed,
                 v5dhcp, v5uplink, v5wan, v5disk, v5led, v5hwmon, v5fan, v5keyd,
                 v5mdfs, v5mdboot, v5rpcd
L2  rootfs       self-assembled: musl, BusyBox, dropbear;
                 OpenWrt is a package/library source + ubus compat plane (ADR-0024)
L1  kernel       Linux 6.18.44 + MT6990 source overlay + mt76/mt7996e
L0  firmware     LK, modem md1img/md1dsp, WiFi firmware/EEPROM, coprocessor (B0)
```

## 3. Service boundaries

| Service | Owns | Writes | Reads / API |
|---|---|---|---|
| `v5state` | state schema, atomic publish, migration stream | `state.json`, `state_events.tsv` | all services publish facts; GUI/LED read |
| `v5logd` | structured logs, rotation, disk guard | `/data/v5/logs/*` | Unix socket; `v5ctl logs` |
| `v5health` | L1/L2/L3 health, restart budget, incident ledger | `health.json`, `incidents.tsv` | v5super status, state freshness, probes |
| `v5netd` | interfaces, addresses, routes, rules, NAT, DHCP/DNS config | netlink, nftables, dnsmasq config | `v5state` facts; `v5webd` API |
| `v5modemd` | CCCI/CCMNI, MIPC, data call, SIM/SMS | modem devices, ccmni, `state.json` facts | `v5netd` for ccmni addresses; `v5webd` |
| `v5wifi` | mt76/hostapd, BSS, channel/power, client events | hostapd, netlink, `state.json` facts | `v5netd` for bridge/guest VLAN |
| `v5webd` | HTTPS (TLS 1.2+), auth, API, static UI | the GUI's certificate and key under `/data/v5/secrets`; no domain state | reads `v5state`, calls service APIs |
| `v5ctl` | operator CLI | no domain state | reads state/logs; calls service APIs |
| `v5super` | supervision: manifest spawn/respawn, backoff, the rcS-to-init handover | children, `/run/v5/super.sock` | manifests; `v5ctl status` | ([ADR-0005](adr/0005-service-supervisor.md))
| `v5qos` | queue disciplines (shaping) | tc qdiscs, `/run/v5/qos.json` | v5netd's routes ([ADR-0031](archive/adr/0031-egress-shaping.md)) |
| `v5fw` | firewall drift repair on a budget | nftables via `v5nft` | `v5nft status` |
| `v5statsd` | traffic accounting: the egress and per-client byte counters folded into hourly history, and the one query the GUI asks | `/data/v5/stats/*.tsv`, `/run/v5/stats.beat` | sysfs counters, `nft -j list table inet v5` (read only), the DHCP lease file ([traffic-stats](archive/reference/traffic-stats.md)) |
| `v5timed` | time service: step/offset tracking, NTP era | `/run/v5` facts | state bus |
| `v5nft` | nftables encoder/status tool | nftables ruleset | netmodel (netjson) |
| `v5dhcp` | dnsmasq config render | dnsmasq config, SIGHUP | LAN model |
| `v5uplink` | uplink link: the document, the plugin runner, the broker and the supervisor | the link's plan and state files; `uplink.<link>.state` | a confined `v5plugin` host, the link's HTTP and EAPOL ([ADR-0054](adr/0054-uplink-plugin-is-a-script-on-a-link.md)) |
| `v5wan` | failover/wan plan model | wan plan | v5netd merges it |
| `v5disk` | `/data` storage budget, journal, open-handle scan | `/data/v5/disk` journal | storage classes table |
| `v5led` | panel policy and drive | LED device | state bus facts |
| `v5hwmon` | telemetry reader (fans, temps) | facts | hwmon sysfs |
| `v5fan` | the fan ladder: the fan's only writer | the fitted fan's `pwm1` duty, `fan.*` facts, `/run/v5/fan.beat` | `soc_max`'s temperature; `mode` from `/data/v5/etc/fan.conf` ([health-plane](archive/reference/health-plane.md)) |
| `v5keyd` | the Reset key's gesture: ten seconds ask for the image's defaults, a shorter press only acknowledges itself | `key.*` facts; a reset *request* through `v5reset` - never a removal | the key's input events ([ADR-0043](adr/0043-reset-key.md)) |
| `v5reset` (with `S08v5reset`) | restore the image's defaults: a staged request, performed once at the next boot before anything reads an operator document | the `remove` rows of `/etc/v5/reset/paths.tsv`, and nothing else | `/data/v5/run/v5reset.requested` ([ADR-0043](adr/0043-reset-key.md)) |
| `v5sha` | AF_ALG sha256 for the update chain (not a daemon) | stdout digest | ADR-0025 apply path |
| `v5cfg` | the shared user/system document store | `/data/v5/cfg` | v5webd, v5ctl |
| `v5mdfs` / `v5mdboot` / `v5rpcd` | modem-side filesystem, boot monitor, RPC bridge to the vendor coprocessor plane | modem devices | CCCI |
| `src/common`, `src/libmipc` | shared IPC/JSON/proc/manifest/backoff helpers; MIPC client library | - | linked by everything above |

Rules:

- `v5netd` is the only process that writes routes, addresses, nftables, or dnsmasq configuration.
- `v5modemd` owns `/dev/ttyCMIPC*` and `ccmni*`; `v5netd` consumes ccmni link facts but does not open MIPC.
- `v5wifi` owns hostapd and WiFi netdev; `v5netd` owns the bridge and firewall rules.
- `v5webd` never shells out to `iptables`, `ip`, or `uci`.
- The OpenWrt plane ([ADR-0024](archive/adr/0024-openwrt-package-source.md)) is a
  source and a compatibility layer, not a base: libubox/libubus/libuci are
  libraries, `ubusd` is a supervised service like any other, and no OpenWrt
  component (netifd, procd, rpcd) owns a V5 domain. An OpenWrt application
  is admitted only under ADR-0024's rules and is judged by the same health
  plane.

## 4. State, logs, health

- `state.json` is versioned and atomically replaced. A reader that sees an old version must display freshness, not green.
- Every transition records `t_change`, `t_detect`, `t_publish`, and `t_render` in `lag_audit.tsv`.
- Budget: detect <= 1s, publish <= 1s, render <= 1s, end-to-end <= 3s; p99 is the acceptance statistic.
- `v5logd` uses a write-ahead disk guard, a post-write size check against the expected append, and a producer spool for an absent or refusing sink. A full disk must never silently drop the cursor; the format, channels, rotation, retention and loss facts are owned by [the log plane](reference/logging.md).
- `v5health` uses the full set, exact argv tokens, and normally excludes itself/ancestors; for its own required manifest the observer is attested as exactly one instance. `pgrep -f` is not a decision primitive.

## 5. Network

- netlink core: interfaces, addresses, bridges, VLANs, routes, rules.
- nftables model: tables/chains, NAT, port mapping, DMZ, default deny.
- DHCP/DNS: dnsmasq config generation, leases, static leases, dual upstream.
- IPv6: RA, DHCPv6, ULA; PD is stretch, not must.
- Multi-WAN: fwmark, policy routing, health probes, failover, stickiness.
- Guest isolation: bridge/VLAN + nftables; no management-plane access.
- Uplink socket: `uplink.json`, `login.plugin`, `v5.uplink.plugin.v1` / `v5.uplink.proto.v1`; the private client is a package of text, not firmware code ([link design](reference/uplink-links-design.md)). `AUTHD_CMD` no longer executes.

## 6. Modem

- Kernel: CCCI/DPMAIF/CCMNI from the MT6990 source overlay (B4).
- Userspace: `v5modemd` owns MIPC framing, ports, timeouts, retries, and logging. `v5mdboot`, `v5rpcd` and `v5mdfs` replaced `ccci_mdinit`, `ccci_rpcd_com` and `ccci_fsd`, so **B2 is 0** ([ADR-0053](adr/0053-modem-vendor-exception-ends.md)).
- The modem's own data stays on the device: `mcf1`/`mcf2` are mounted read-only ([ADR-0048](adr/0048-modem-configuration-databases.md)), and the operator tree under `/vendor/etc/md` is served from the device's `vendor-md.sq` archive ([ADR-0049](archive/adr/0049-modem-operator-data.md)).
- Vendor WiFi is a separate R1 exception, not B2 ([ADR-0004](adr/0004-vendor-wifi-exception.md)).

## 7. WiFi

- Default: mt76/mt7996e built from source; map stock `WIFI_MT7992_*` firmware to mt76 names; select EEPROM by board data.
- hostapd: 2.4/5 GHz, WPA2/WPA3, channel/power, guest BSS.
- 160 MHz/MLO/802.11be capability is measured, not assumed.
- If G2 fails, the only fallback is one vendor WiFi bundle as a signed R1 exception, not a default and not a B2 bypass.

## 8. Boot, update, recovery

- Slots: `p25`/`p26` (A) and `p38`/`p39` (B), both V5 since [ADR-0050](adr/0050-dual-v5-ab-slots.md); one `boot.img` serves either slot because the DTS passes `root=/dev/mmcblk0p24` and LK rewrites it to `p26` or `p39`.
- bootctrl: `p1` offset 2060, 10 bytes; TRY_A at offset 2061. Never raw `/dev/mmcblk0` offset 2061.
- Four-fold gate before clearing the booted slot's `TRY` byte: `etc/init.d/rcS` anchor; `toor` in `/etc/passwd` and `/etc/shadow`; `S98` hook present; `S99zmtk_boot_done` absent.
- Update (`.v5u`, `v5.update.v2`) writes the **inactive** slot's pair through `v5slot`, verifies the signature and the anti-rollback floor, arms a 600 s `v5trial`, and reboots once ([update](runbooks/update.md)).
- Recovery: `v5update rollback` returns to the peer slot in one reboot (a legacy `v5.update.v1` bundle restores `/data/v5/rollback/`); `p25` rewrite from LK; full-disk restore only as a written disaster exception.

## 9. Source-control taxonomy

| Tier | Meaning | V5 treatment |
|---|---|---|
| B0 | immutable boot/hardware firmware | retain, hash, measure; never redistribute |
| B1 | vendor kernel modules without source | replace with source-built modules; zero in final |
| B2 | vendor userspace daemons/libs without source | replace; quarantine <= 3 modem items if unavoidable |
| B3 | calibration/config data | retain as data, read-only, hash, least privilege |
| B4 | vendor-derived source | import, pin commit, mark maintenance risk |

SC-1..SC-6 and the B2 budget are defined in [source-control.md](reference/source-control.md).

## 10. Size budgets

- Final `boot.img` <= 32 MiB with >= 10% margin.
- Final `rootfs` <= 128 MiB with >= 10% margin.
- If a budget is exceeded, reduce features or move optional modules to `/data`; do not silently drop recovery.

## 11. Open decisions

1. G2 WiFi: mt76 mapping/EEPROM vs vendor exception.
2. ~~G3 Modem: CCCI/ccmi/MIPC viability and B2 quarantine.~~ **Closed 2026-12-03 by [ADR-0053](adr/0053-modem-vendor-exception-ends.md): B2 is 0.**
3. procd capability spike: respawn, watchdog, ubus, hotplug; `v5super` remains the alpha.7 lifecycle owner.
4. ~~Recovery media: p26 rollback vs compressed p46 copy.~~ **Closed by [ADR-0050](adr/0050-dual-v5-ab-slots.md): the peer slot is the recovery medium, and `/data/v5/rollback/` is only the legacy `v5.update.v1` path.**
5. SSH key-only migration and ADB dev/prod profile.
6. ~~GUI plane for rows 66-68: standalone `v5webd` vs a V5-published
   netifd-compatible ubus adapter.~~ **Closed 2026-11-19 by
   [ADR-0026](archive/adr/0026-gui-plane.md)**: one in-tree `v5webd` owns TCP 443 on
   `br-lan`, speaks TLS 1.2+ with a certificate it mints for itself
   ([ADR-0028](archive/adr/0028-gui-tls.md)), authenticates one `admin` password
   ([ADR-0027](archive/adr/0027-gui-password.md)), renders producer documents and writes
   no domain fact;
   [the contract](reference/gui-plane.md). The former L2 question - OpenWrt as
   the base - is closed: ADR-0002 is superseded by ADR-0024.
