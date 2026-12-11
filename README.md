# fiberhome-lg6151m-firmware

English | [简体中文](README.zh-CN.md)

Source-first replacement firmware for the **FiberHome LG6151M** 5G CPE (MediaTek MT6990/T830, MT7992 Wi-Fi 7, eMMC). V5 replaces the vendor userspace and kernel with a clean, auditable, dual-slot system while keeping vendor B0 partitions and stock recovery intact.

> Version: [VERSION](VERSION) · Compatibility: [COMPATIBILITY.md](COMPATIBILITY.md) · Project status: [project-state.md](docs/reference/project-state.md) · Full docs: [docs/README.md](docs/README.md)

## Highlights

- **Source-built system**: Linux `6.18.44-v5`, `mt7996e` Wi-Fi 7 MLO, source-built modem control/RPC/FS daemons, `v5netd` + `nftables` software flowtable offload, and a lightweight GitHub Primer Web UI.
- **Symmetric A/B OTA**: Signed `.v5u` updates write only the inactive slot with a 600 s auto-rollback trial ([ADR-0050](docs/adr/0050-dual-v5-ab-slots.md)).
- **Reversible Stock ↔ V5 round trip**: Forced full-slot backup before any write lets you switch between stock RP0103 and V5 cleanly ([stock-v5-round-trip.md](docs/runbooks/stock-v5-round-trip.md)).
- **Secure by default**: Release (`prod`) images carry no baked SSH login keys; place your public key at `/data/v5/etc/authorized_keys` or configure it in the Web UI.
- **Reproducible & verifiable**: External sources, toolchains, and B0 firmware digests are pinned in `sources.lock`, `toolchain.lock`, and `firmware.lock`; releases carry SSH-signed manifests.

## Stock vs V5

| Area | Stock (RP0103) | V5 |
|---|---|---|
| **Kernel & drivers** | Linux `5.15.134` + vendor `.ko` | Linux `6.18.44-v5`, source `mt76`/`mt7996e`, zero vendor `.ko` |
| **Updates & A/B slots** | Unsigned cloud FOTA; B-slot vendor fallback | Signed `.v5u` symmetric A/B OTA, anti-rollback, 600 s auto-rollback |
| **5G / 4G cellular** | Vendor CCCI/MIPC, SMS, PLMN scan, PIN | Source-built stack (`B2=0`), data call, band/cell lock, SA/NSA; no PLMN scan, PIN write, or SMS send |
| **Wi-Fi** | 2.4/5 GHz, 160 MHz, WPA3, EasyMesh | `mt7996e` + `hostapd` 2.12, 2.4/5 GHz, MLO, guest AP (WPA2-PSK + PMF; no WPA3-SAE or EasyMesh) |
| **Routing & firewall** | `iptables`/HNAT, PPPoE, UPnP | `v5netd` + `nftables` offload, IPv6 RA/DHCPv6, multi-WAN failover/split, confined Lua uplink plugins, aggregate QoS; no PPPoE or UPnP |
| **Web UI & access** | `nginx` + Vue2, password SSH, telnet, ADB, TR-069 | `v5webd` cleartext HTTP by default (TLS opt-in) + Primer SPA (EN/ZH), key-only SSH; no telnet, ADB, or TR-069/cloud |
| **Hardware I/O** | LEDs, fan, RESET/POWER keys, USB-C | LEDs, thermal fan ladder, hardware WDT, RESET/POWER/WPS slot-switch keys, USB-C NCM/ECM LAN & OOB |
| **Omitted by design** | VoIP/SIP, DDNS, VPN server, EasyMesh, cloud management | Intentionally excluded |

Full 104-row audited breakdown: [capability-inventory.md](docs/reference/capability-inventory.md) (baseline targets: [V5_PARITY_MATRIX.md](docs/reference/V5_PARITY_MATRIX.md)).

## Before you start

> **Hardware prerequisite (stock → V5)**: First-time installation from stock firmware — as well as disaster recovery if both slots fail to boot — requires opening the chassis and soldering a 4-pin header onto the internal UART pads (`3.3V` TTL, `921600 8N1`). See [docs/access.md](docs/access.md#hardware-prerequisite-uart-header) for the pad location, pinout, and wiring photo.

- Once V5 is installed, routine OTA updates (`deploy.py`) and returning to stock (`v5trip.py to-stock`) require **no** serial connection.
- Moving from V5 to **V6** (the next generation, developed on `main`) needs the serial console again: V6 is installed from the workstation through the serial drill ([drill.md](docs/runbooks/drill.md)).
- V5 does **not** redistribute vendor firmware, bootloader/modem images, or per-device Wi-Fi calibration blobs.

## First-boot access

Connect your computer by Ethernet to the **lower 1G LAN port** on the back of the CPE (recommended for initial setup and management).

| Item | Default / Behavior |
|---|---|
| **Web UI** | `http://192.168.9.1/` (LAN `br-lan`; cleartext by default, TLS opt-in) · USB-C OOB `169.254.9.1` (`usb0`) |
| **Web UI initial password** | `v5gw-first` — you are required to change it on first sign-in (see [gui-access.md](docs/runbooks/gui-access.md)) |
| **SSH** | `root@192.168.9.1`, key-only (no default password); stage your public key at `/data/v5/etc/authorized_keys` or add it in the Web UI |
| **Default Wi-Fi SSID** | Main (2.4 / 5 GHz): `V5-WiFi` · Guest (2.4 GHz): `V5-WiFi-Guest` |
| **Default Wi-Fi password** | No fixed password — a random 16-character alphanumeric passphrase is generated on first boot into `/data/v5/secrets/wifi_psk` and `/data/v5/secrets/wifi_guest_psk` (`0600`). Set your own passphrase in the Web UI over wired LAN/USB (or read it via SSH) |

## Quick start

### 1. Run host checks

On Ubuntu 24.04 (native Linux or WSL2):

```bash
sudo apt-get update
sudo apt-get install -y gcc make python3 shellcheck libssl-dev liblua5.4-dev squashfs-tools
make check
```

`make check` validates docs, schemas, security/leak rules, host C compilation, and unit tests without `_local/` secrets or hardware.

### 2. Build and install your first image

Follow [first-image.md](docs/runbooks/first-image.md) to fetch the hash-pinned onboarding baseline (`fetch_inputs.py`), generate your own `usign` OTA keypair, build an image (`make image`), and flash it via `deploy.py` or `v5trip.py to-v5`. For kernel/Wi-Fi customization, see [build-environment.md](docs/reference/build-environment.md) and [image-build.md](docs/runbooks/image-build.md).

### 3. Verify a release

Beta and later releases are signed with the SSH release key `v5-release-2026` (fingerprint `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`). Verify any downloaded release against `manifest.json` and `SHA256SUMS`:

```bash
python3 tools/verify_release.py --dir releases/<version>
```

See [release-signing.md](docs/reference/release-signing.md) for the trust chain and key inventory.

## Repository layout

```text
docs/            architecture, ADRs, runbooks, references, and generated index
src/             V5 C daemons, libraries, and modem/Wi-Fi userspace helpers
packages/        build recipes, SBOM inputs, and CVE advisory views
board/lg6151m/   device tree (DTS) and board definitions
configs/         kernel fragments, BusyBox, network, and health configs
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

- **A/B safety boundaries**: Active rootfs and B0 partitions are read-only; routine updates touch only the inactive slot (`p38`/`p39` from A, `p25`/`p26` from B). `bootctrl` is written solely via `/dev/mmcblk0p1` offset 2061, and `TRY` flags are cleared only after the four-fold rootfs gate passes (`S98v5boot`).
- **Contributing & security**: See [CONTRIBUTING.md](CONTRIBUTING.md) for PR/CI workflow and [SECURITY.md](SECURITY.md) for vulnerability reporting.
- **License & notices**: Original V5 code is MIT-licensed ([LICENSE](LICENSE)); third-party and kernel components retain their respective licenses ([NOTICE](NOTICE)). FiberHome, MediaTek, MT6990, MT7992, OpenWrt, GitHub, and GitHub Primer are trademarks of their respective owners. Modified firmware is not Wi-Fi CERTIFIED; see [legal-review.md](docs/reference/legal-review.md).
