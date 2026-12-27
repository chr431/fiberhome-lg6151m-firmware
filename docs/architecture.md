# V6 Architecture and Design Trade-offs

> Scope: AP-side OpenWrt firmware on `main`. Modem, WiFi firmware, bootloader,
> and coprocessor firmware remain vendor B0 islands. Frozen V5 Core (`5.0.1`)
> lives on branch `release/5.0`; historical ADRs and investigations are preserved
> at git tag `archive/pre-v6-cleanup-20261220`.

## 1. Design rules

1. **OpenWrt owns the system plane.** `procd` is PID 1, `netifd` owns interfaces
   and routing, `fw4` (`nftables`) owns the firewall, `dnsmasq-full` / `odhcpd`
   own DHCP/DNS/RA, and `uhttpd` + LuCI (`luci-app-lg6151m`) serve the Web UI.
2. **One platform source, compiled for V6.** Shared hardware/modem C daemons
   and libraries live under `src/` (`lg6151m-*` / `lg_*`), emit state and logs
   via compile-time `lg_sink` (`-DLG_SINK_V6`: syslog + locked atomic state
   files under `run_dir`), and contain no runtime generation probing.
3. **Declarative base-tree overlay.** The OpenWrt base tree is pinned in
   `sources.lock` and `openwrt/feeds.lock`, prepared from zero via
   `openwrt/scripts/v6_prepare_tree.sh`, and overlaid from
   `openwrt/target/overlay.tsv`, `openwrt/target/mt6990/patches-6.18/`, and
   `openwrt/target/mt76/patches/`.
4. **No hidden write paths.** Active rootfs and B0 partitions stay read-only;
   routine updates touch only the inactive slot (`p38`/`p39` from A, `p25`/`p26`
   from B) plus `p1[2060..2069]`.
5. **Source first.** AP-side daemons, `mt76`/`mt7996e` WiFi drivers, and kernel
   patches are built from source; B0 islands are listed, hashed, and justified
   in `firmware.lock`.

## 2. Layers

```text
L4  management   luci-app-lg6151m (LuCI + rpcd), lg6151m-upgrade, stocktrip
L3  packages     OpenWrt feed packages (openwrt/feed/lg6151m-*):
                   lg6151m-slot, lg6151m-base-files, lg6151m-hw, lg6151m-modem
                 Platform C daemons & libs (src/):
                   lg6151m-modemd, lg6151m-modem-nvram, lg6151m-mdboot, lg6151m-mdfs, lg6151m-rpcd,
                   lg6151m-fan, lg6151m-hwmon, lg6151m-keyd, libmipc, common
L2  rootfs       OpenWrt base: musl, BusyBox, procd, netifd, fw4, dnsmasq-full,
                 odhcpd, dropbear (key-only), uhttpd, wpad-openssl
L1  kernel       Linux 6.18.68 + openwrt/target/mt6990/patches-6.18/ (9800..9999)
                 + openwrt/target/mt76/patches/ + board/lg6151m/ DTS
                 + openwrt/kernel/dts/v6-overlay.patch + field config fragments
L0  firmware     LK, modem md1img/md1dsp, WiFi firmware/EEPROM, coprocessor (B0)
```

## 3. Package and daemon boundaries

| Component | Owns | Writes / Exposes |
|---|---|---|
| `lg6151m-slot` | A/B slot switching, `lg6151m-upgrade`, `platform.sh`, `lg6151m_boot_done`, trial/commit/rollback | inactive slot `p25`/`p26` or `p38`/`p39`, `p1[2060..2069]`, `/data/v6/` |
| `lg6151m-base-files` | `board.d`, `uci-defaults`, `lg6151m-restore`, `lg6151m-https`, `lg6151m-firstboot*`, `lg6151m-health`, `lg6151m-watchdog`, `lg6151m-time`, `lg6151m-wanprobe`, USB gadget, WiFi EEPROM | UCI defaults, USB NCM/ECM gadget, first-boot gate |
| `lg6151m-hw` | `lg6151m-fan`, `lg6151m-hwmon`, `lg6151m-keyd`, `lg6151m-led` | `pwm1`, LEDs, `lg_sink` syslog + state files |
| `lg6151m-modem` | `lg6151m-modemd`, `lg6151m-mdboot`, `lg6151m-mdfs`, `lg6151m-rpcd`, `lg6151m_5g.sh` | `/dev/ttyCMIPC*`, `ccmni*`, `wwan0` (zero vendor modem binaries) |
| `luci-app-lg6151m` | LuCI views, ACLs (16 allowlisted methods), `luci.lg6151m` `rpcd` handler | Web UI over HTTP 80 (HTTPS when valid cert installed) |
| Uplink auth (`v3`) | `netifd` protocol handler for confined uplink login / portal | [uplink-contract.md](reference/uplink-contract.md) |

## 4. Boot, update, recovery, and stock round-trip

- **Slots**: `p25`/`p26` (A) and `p38`/`p39` (B); LK rewrites `root=` per booted slot.
- **Update**: `usign`-signed sysupgrade bundle (`lg6151m-upgrade`), inactive-slot write,
  600 s trial auto-rollback, anti-rollback floor. OpenWrt `platform_copy_config`
  validates backup gzip streams and records `backup_sha256` / `backup_uncompressed_bytes`
  into `/data/v6/update/pending` for `lg6151m-restore`.
- **Stock round-trip**: Bidirectional V6 <-> stock RP0103 switching via
  `tools/devkit/stocktrip.py` (mandatory full-slot backup before any write).
- **Size budgets**: `boot.img` <= 32 MiB; `rootfs` <= 128 MiB.

## 5. Security baseline

- **HTTP default with opt-in forced HTTPS**: Port 80 serves cleartext HTTP by
  default with an explicit notice; when a valid cert/key covering the host is
  installed, sticky forced-HTTPS mode redirects port 80 with HTTP 308 (no HSTS on
  cleartext HTTP, anchored to configured host only) and serves HSTS `max-age=600`
  on HTTPS only.
- **Wired-only first-boot claim & per-device WiFi PSKs**: Both radios stay
  disabled until root password is set via wired LAN; first-boot claim generates
  distinct 32-hex per-device PSKs. No shared fleet-wide passphrase ships.
- **SSH & firewall**: Key-only `dropbear` (`PasswordAuth=off`, `RootPasswordAuth=off`);
  USB OOB admits SSH + ICMP only; WAN admits no management ports (80/443/22/53).
- **Modem DNS only**: No hardcoded public DNS resolver literals in `openwrt/feed/`.
- **Strict RPCD ACL**: No `unauthenticated` section; only the 8 read + 8 write
  allowlisted `luci.lg6151m` methods.

## 6. Design Trade-offs & Non-Negotiable Constraints

These constraints replace the former `docs/adr/` directory. Day-to-day *Why*
decisions belong in squash commit messages (`What / Why / Verified`).

1. **Dual A/B slots + raw `p1` bootctrl only.** Offset 2061 of `/dev/mmcblk0`
   holds GPT; `bootctrl` is written exclusively through `/dev/mmcblk0p1` with
   readback verification and a verified inactive-slot rootfs gate. Full-disk
   `p39` restore is a disaster exception only.
2. **LK `TRY_A` handshake.** `lg6151m_boot_done` is the sole boot-time writer
   that clears a slot's `TRY` flag once userspace proves healthy. Never
   "stabilize" boots by rewriting bootctrl outside that path.
3. **Single `field` kernel profile.** No separate debug/field kernel forks;
   diagnostics use explicit `--diag-fragment` overrides and fail-closed config
   synthesis (`v6_kernel_config.py`). ADB/adbd stays excluded from shipped builds.
4. **OpenWrt pinned base + declarative overlay.** Reproducible means identical
   content verified by commit/tree hash, never hand-edited prepared trees.
   Official `openwrt/openwrt` + clean `openwrt/target/mt6990/` replaces the
   third-party fork.
5. **Generation split by branch reference.** `main` builds V6 only; V5 Core
   (`5.0.1`) is frozen on `release/5.0` for security fixes only. Nothing flows
   automatically between branches.
6. **Zero vendor modem binaries & native WiFi stack.** AP-side modem control
   (`mdboot`, `rpcd`, `mdfs`, `modemd`) and WiFi (`mt7996e`) run strictly from
   source; vendor blobs are restricted to B0 islands listed in `firmware.lock`.
7. **Key custody & signed releases.** Release keys live in an encrypted backup
   archive outside git (`_local/`). Formal releases carry an SSH-signed tag,
   signed `manifest.json`, `SHA256SUMS`, and `sbom.spdx.json`.
8. **Uplink plugin contract `v3`.** Confined `netifd` protocol handlers only; no
   general GUI plugin uploader or arbitrary script execution surface.
9. **No events in `docs/`.** Postmortems and investigations belong in GitHub
   Issues or `_local/evidence/`; durable hardware truths go to
   [hardware/mt6990-errata.md](hardware/mt6990-errata.md).
10. **Standard tooling over ceremonial ledgers.** Quality is enforced by
    compilers (`-Werror`), hardening flags, ASan/UBSan, `shellcheck`, `ruff`,
    `cppcheck`, and behavior tests rather than hand-synced metadata tables.
11. **Dual LuCI theme bundle (`bootstrap` + `aurora`).** `CONFIG_PACKAGE_luci=y`
    hard-depends on `luci-light` and `luci-theme-bootstrap`. Keeping the
    metapackage alongside `luci-theme-aurora` avoids maintaining a manual
    `luci-mod-*` package list across OpenWrt bumps; custom login plugins must
    stay theme-agnostic.
