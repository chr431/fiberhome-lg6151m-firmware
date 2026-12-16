# V6 Architecture

> Scope: AP-side OpenWrt firmware on `main` ([ADR-0060](adr/0060-v6-openwrt-base-and-platform-split.md),
> [ADR-0063](adr/0063-generation-model-by-reference.md)). The modem, WiFi firmware,
> bootloader, and coprocessor firmware remain vendor B0 islands. V5 Core (`5.0.1`)
> is frozen on branch `release/5.0`.

## 1. Design rules

1. **OpenWrt owns the system plane.** `procd` is PID 1, `netifd` owns interfaces
   and routing, `fw4` (`nftables`) owns the firewall, `dnsmasq-full` / `odhcpd`
   own DHCP/DNS/RA, and `uhttpd` + LuCI (`luci-app-lg6151m`) serve the Web UI.
2. **One platform source, compiled for V6.** Shared hardware/modem C daemons
   and libraries live under `src/` (`lg6151m-*` / `lg_*`), emit state and logs
   via the compile-time `lg_sink` abstraction (ubus + syslog on V6;
   [ADR-0062](adr/0062-platform-layer-and-naming.md)), and contain no runtime
   generation probing.
3. **Declarative base-tree overlay.** The OpenWrt base tree is pinned in
   `sources.lock` and `openwrt/feeds.lock`, prepared from zero via
   `openwrt/scripts/v6_prepare_tree.sh`, and overlaid from `openwrt/target/overlay.tsv`
   and `openwrt/kernel/series.map` ([ADR-0066](adr/0066-base-tree-pin-and-declarative-overlay.md)).
4. **No hidden write paths.** Active rootfs and B0 partitions stay read-only;
   routine updates touch only the inactive slot (`p38`/`p39` from A, `p25`/`p26`
   from B) plus `p1[2060..2069]` ([ADR-0050](adr/0050-dual-v5-ab-slots.md),
   [ADR-0061](adr/0061-v6-update-chain.md)).
5. **Source first.** AP-side daemons, `mt76`/`mt7996e` WiFi drivers, and kernel
   patches are built from source; B0 islands are listed, hashed, and justified
   in `firmware.lock`.

## 2. Layers

```text
L4  management   luci-app-lg6151m (LuCI + rpcd), lg6151m-upgrade, stocktrip
L3  packages     OpenWrt feed packages (openwrt/feed/lg6151m-*):
                   lg6151m-slot, lg6151m-base-files, lg6151m-hw, lg6151m-modem
                 Platform C daemons & libs (src/):
                   lg6151m-modemd, lg6151m-mdboot, lg6151m-mdfs, lg6151m-rpcd,
                   lg6151m-fan, lg6151m-hwmon, lg6151m-led, lg6151m-keyd,
                   lg6151m-pmic, libmipc, common (lg_sink)
L2  rootfs       OpenWrt base: musl, BusyBox, procd, netifd, fw4, dnsmasq-full,
                 odhcpd, dropbear (key-only), uhttpd, wpad-openssl
L1  kernel       Linux 6.18.44 + openwrt/kernel/series.map + board/lg6151m/ DTS
                 + openwrt/kernel/dts/v6-overlay.patch + ADR-0065 field profile
L0  firmware     LK, modem md1img/md1dsp, WiFi firmware/EEPROM, coprocessor (B0)
```

## 3. Package and daemon boundaries

| Component | Owns | Writes / Exposes | Reads / Contract |
|---|---|---|---|
| `lg6151m-slot` | A/B slot switching, `lg6151m-upgrade`, `platform.sh`, `lg6151m_boot_done`, trial/commit/rollback | inactive slot `p25`/`p26` or `p38`/`p39`, `p1[2060..2069]`, `/data/v6/` | [ADR-0061](adr/0061-v6-update-chain.md) |
| `lg6151m-base-files` | `board.d`, `uci-defaults`, restore boundary (`99-lg6151m-restore`), `lg6151m_wifi_eeprom`, `lg6151m_usb` | UCI defaults, USB NCM/ECM gadget, WiFi EEPROM stage | [ADR-0064](adr/0064-v6-security-baseline.md) |
| `lg6151m-hw` | `lg6151m-fan`, `lg6151m-hwmon`, `lg6151m-led`, `lg6151m-keyd` | `pwm1`, LEDs, `lg_sink` ubus/syslog | sysfs hwmon/leds/input |
| `lg6151m-modem` | `lg6151m-modemd`, `lg6151m-mdboot`, `lg6151m-mdfs`, `lg6151m-rpcd`, `lg6151m_5g.sh` | `/dev/ttyCMIPC*`, `ccmni*`, `wwan0` | CCCI, MIPC (`B2=0`, [ADR-0053](adr/0053-modem-vendor-exception-ends.md)) |
| `luci-app-lg6151m` | LuCI views, ACLs, `luci.lg6151m` `rpcd` handler | Web UI over HTTP 80 (HTTPS when valid cert installed) | allowlisted `rpcd` / ubus ([v6-rpcd-audit](reference/v6-rpcd-audit.md)) |
| Uplink auth (`v3`) | `netifd` protocol handler for confined uplink login / portal | `netifd` interface state & routes | [ADR-0067](adr/0067-v6-uplink-auth-contract.md), [uplink-contract](reference/uplink-contract.md) |

## 4. Kernel, DTS, and security baseline

- **Kernel profile ([ADR-0065](adr/0065-v6-kernel-profile.md))**: Single `field`
  profile synthesized from three non-overlapping fragments
  (`openwrt/target/config-6.18-mt6990.fragment`,
  `openwrt/target/config-6.18-lg6151m.fragment`, and
  `openwrt/target/config-6.18-hardening.fragment`) by
  `tools/build/v6_kernel_config.py`, bridged into `.config`, and audited
  against the built `.config` via `v6_image_audit.py --kernel-profile`.
- **Kernel patches and DTS**: Declared once in `openwrt/kernel/series.map` and
  `board/lg6151m/mt6990-fiberhome-lg6151m.dts` +
  `openwrt/kernel/dts/v6-overlay.patch` (no duplicate copies under
  `openwrt/target/`).
- **Security baseline ([ADR-0064](adr/0064-v6-security-baseline.md))**:
  Cleartext HTTP on port 80 by default (automatic HTTPS + 600 s HSTS when a
  browser-trusted cert is installed), forced root password on first boot,
  key-only SSH (`dropbear`), and modem-supplied DNS only by default.

## 5. Boot, update, recovery, and stock round-trip

- **Slots**: `p25`/`p26` (A) and `p38`/`p39` (B); LK rewrites `root=` per
  booted slot.
- **Update ([ADR-0061](adr/0061-v6-update-chain.md))**: Signed sysupgrade
  bundle (`lg6151m-upgrade`), inactive-slot write, 600 s trial auto-rollback,
  anti-rollback floor.
- **Stock round-trip ([ADR-0068](adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md))**:
  Direct bidirectional V6 <-> stock RP0103 switching via `tools/devkit/stocktrip.py`
  (mandatory full-slot backup before any write).
- **Source-control taxonomy & size budgets**: SC-1..SC-6 (`B2=0`) in
  [source-control.md](reference/source-control.md); `boot.img` <= 32 MiB and
  `rootfs` <= 128 MiB.
