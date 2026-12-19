# fiberhome-lg6151m-firmware

English | [简体中文](README.zh-CN.md)

Source-first OpenWrt-based replacement firmware for the **FiberHome LG6151M** 5G CPE (MediaTek MT6990/T830, MT7992 Wi-Fi 7, eMMC). **`main` builds V6** (OpenWrt base + declarative overlay + shared Linux `6.18.44` kernel + `src/` platform daemons); frozen **V5 Core (`5.0.1`)** lives on branch `release/5.0` ([ADR-0060](docs/adr/0060-v6-openwrt-base-and-platform-split.md), [ADR-0063](docs/adr/0063-generation-model-by-reference.md)).

> Version: [VERSION](VERSION) · Compatibility: [COMPATIBILITY.md](COMPATIBILITY.md) · Project status: [project-state.md](docs/reference/project-state.md) · Full docs: [docs/README.md](docs/README.md)

## Highlights

- **OpenWrt base + source-built platform**: Linux `6.18.44` ([ADR-0065](docs/adr/0065-v6-kernel-profile.md)), `mt7996e` Wi-Fi 7, `procd`/`netifd`/`fw4`, `lg6151m-*` platform daemons (`B2=0`), and LuCI (`luci-app-lg6151m`).
- **Symmetric A/B OTA**: Signed sysupgrade bundles (`lg6151m-upgrade`) write only the inactive slot with a 600 s auto-rollback trial ([ADR-0061](docs/adr/0061-v6-update-chain.md)).
- **Reversible Stock ↔ V6 round trip**: Direct bidirectional switching between stock RP0103 and V6 via `stocktrip.py` with mandatory full-slot backup ([ADR-0068](docs/adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)).
- **Secure by default**: Cleartext HTTP on port 80 by default (automatic HTTPS + 600 s HSTS when a valid cert is installed), forced root password on first boot, key-only SSH, and no hardcoded public DNS ([ADR-0064](docs/adr/0064-v6-security-baseline.md)).
- **Reproducible & verifiable**: External sources, OpenWrt feeds, toolchains, and B0 firmware digests are pinned in `sources.lock`, `openwrt/feeds.lock`, `toolchain.lock`, and `firmware.lock`.

## Stock vs V6

| Area | Stock (RP0103) | V6 (`main`) |
|---|---|---|
| **Kernel & drivers** | Linux `5.15.134` + vendor `.ko` | Linux `6.18.44`, source `mt76`/`mt7996e`, zero vendor `.ko` |
| **Updates & A/B slots** | Unsigned cloud FOTA; B-slot vendor fallback | Signed sysupgrade (`lg6151m-upgrade`), symmetric A/B, anti-rollback, 600 s trial |
| **5G / 4G cellular** | Vendor CCCI/MIPC, SMS, PLMN scan, PIN | Source-built `lg6151m-*` stack (`B2=0`), data call, band/cell lock, SA/NSA |
| **Wi-Fi** | 2.4/5 GHz, 160 MHz, WPA3, EasyMesh | `mt7996e` + `wpad-openssl`, 2.4/5 GHz, per-board factory EEPROM from `fh_data` |
| **Routing & firewall** | `iptables`/HNAT, PPPoE, UPnP | OpenWrt `netifd` + `fw4` (`nftables`), `dnsmasq-full`, `odhcpd`, uplink auth `v3` |
| **Web UI & access** | `nginx` + Vue2, password SSH, telnet, ADB, TR-069 | LuCI (`luci-app-lg6151m`) HTTP default (HTTPS opt-in), first-boot password, key-only SSH |
| **Hardware I/O** | LEDs, fan, RESET/POWER keys, USB-C | `lg6151m-hw` (LEDs, fan ladder, hwmon, keys), USB-C NCM/ECM gadget |
| **Omitted by design** | VoIP/SIP, DDNS, cloud management, TR-069 | Intentionally excluded |

V6 capability baseline: [V6_PARITY_MATRIX.md](docs/reference/V6_PARITY_MATRIX.md) · Historical V5 104-row inventory: [capability-inventory.md](docs/archive/reference/capability-inventory.md).

## Before you start

> **Hardware prerequisite (stock → V6)**: First-time installation from stock firmware — as well as disaster recovery if both slots fail to boot — requires opening the chassis and soldering a 4-pin header onto the internal UART pads (`3.3V` TTL, `921600 8N1`). See [docs/access.md](docs/access.md#hardware-prerequisite-uart-header) for the pad location, pinout, and wiring photo.

- Once V6 is installed, routine OTA updates (`lg6151m-upgrade` / `deploy.py`) and returning to stock (`stocktrip.py`) require **no** serial connection.
- This repository does **not** redistribute vendor firmware, bootloader/modem images, or per-device Wi-Fi calibration blobs.

## First-boot access

Connect your computer by Ethernet to the **lower 1G LAN port** on the back of the CPE for initial setup. Both Wi-Fi radios stay off until the root password is set from the wired LAN; after setup, each radio uses a unique per-device key (see **Network → Wireless** in LuCI).

| Item | Default / Behavior |
|---|---|
| **Web UI** | `http://192.168.9.1/` (LuCI on `br-lan`; cleartext HTTP by default, automatic HTTPS when a valid cert is installed) · USB-C OOB `169.254.9.1` (`usb0`) |
| **Default Wi-Fi** | `LG6151M-2.4G` (2.4 GHz) and `LG6151M-5G` (5 GHz), disabled until the first root password is set on the wired LAN; then enabled with a unique per-device PSK (WPA2/WPA3) visible under **Network → Wireless** |
| **Root / LuCI password** | Forced setup on first boot ([ADR-0064](docs/adr/0064-v6-security-baseline.md)) |
| **SSH** | `root@192.168.9.1`, key-only (no password auth) |

## Quick start

### 1. Run host checks

On Ubuntu 24.04 (native Linux or WSL2):

```bash
sudo apt-get update
sudo apt-get install -y gcc make python3 shellcheck libssl-dev liblua5.4-dev squashfs-tools
make check
```

`make check` validates docs, schemas, security/leak rules, host C compilation, and unit tests without `_local/` secrets or hardware.

### 2. Prepare and build a V6 image

See [openwrt/README.md](openwrt/README.md) to prepare the pinned OpenWrt base tree (`make v6-prepare`) and build an image (`make v6-build`), and [docs/access.md](docs/access.md) / [docs/runbooks/drill.md](docs/runbooks/drill.md) for initial flashing.

### 3. Verify a release

Beta and later releases are signed with the SSH release key `v5-release-2026` (fingerprint `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`). Verify any downloaded release against `manifest.json` and `SHA256SUMS`:

```bash
python3 tools/verify_release.py --dir releases/<version>
```

See [release-signing.md](docs/reference/release-signing.md) for the trust chain and key inventory.

## Repository layout

```text
docs/            architecture, ADRs, runbooks, references, and generated index
openwrt/         V6 OpenWrt declarative overlay, feed packages, kernel series/DTS overlay, scripts
src/             shared platform C daemons, libraries, and modem/Wi-Fi helpers
packages/        SBOM inputs and CVE advisory views
board/lg6151m/   authoritative device tree (DTS) and board definitions
configs/         shared kernel fragments and reset configs
tools/           checkers (check/), builders (build/), and device tools (devkit/)
tests/unit/      host unit tests and real-time contract suites
*.lock           pinned sources, firmware digests, and toolchains (no external trees in git)
```

External source trees (kernel, OpenWrt, BusyBox) and local secrets/backups live under `_local/` (gitignored).

## Disclaimer

- **Independent project**: This is an independent, community-developed open-source project and is not affiliated with, endorsed by, or supported by FiberHome, MediaTek, or any mobile network operator.
- **Use at your own risk**: This firmware and its tooling are provided **"as is"**, without warranty of any kind (see [LICENSE](LICENSE)). Opening the chassis, soldering UART headers, or flashing unofficial firmware may void your manufacturer warranty and carries a risk of hardware damage, bricking, or data loss. You assume full responsibility for any actions taken on your device.
- **Regulatory & compliance**: You are solely responsible for ensuring that device operation, radio emissions, frequency bands, and network usage comply with applicable local laws, RF regulations, and carrier terms of service. Modified firmware is not Wi-Fi CERTIFIED or carrier-certified.

## Safety, contributing & license

- **A/B safety boundaries**: Active rootfs and B0 partitions are read-only; routine updates touch only the inactive slot (`p38`/`p39` from A, `p25`/`p26` from B). `bootctrl` is written solely via `/dev/mmcblk0p1` offset 2061, and `TRY` flags are cleared only after boot verification (`lg6151m_boot_done`).
- **Contributing & security**: See [CONTRIBUTING.md](CONTRIBUTING.md) for PR/CI workflow and [SECURITY.md](SECURITY.md) for vulnerability reporting.
- **License & notices**: Original platform/tooling code is MIT-licensed ([LICENSE](LICENSE)); third-party and kernel components retain their respective licenses ([NOTICE](NOTICE)). FiberHome, MediaTek, MT6990, MT7992, OpenWrt, and GitHub are trademarks of their respective owners. Modified firmware is not Wi-Fi CERTIFIED; see [legal-review.md](docs/reference/legal-review.md).
