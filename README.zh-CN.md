# fiberhome-lg6151m-firmware

[English](README.md) | 简体中文

面向 **烽火 FiberHome LG6151M** 5G CPE（联发科 MT6990/T830、MT7992 Wi-Fi 7、eMMC）的源码优先替代固件。V5 用干净、可审计的双槽系统替换原厂用户态与内核，同时完整保留原厂 B0 分区与回退能力。

> 当前版本：[VERSION](VERSION) · 兼容性矩阵：[COMPATIBILITY.md](COMPATIBILITY.md) · 项目状态：[project-state.md](docs/reference/project-state.md) · 完整文档索引：[docs/README.md](docs/README.md)

## 核心特性

- **全自研/源码构建栈**：Linux `6.18.44-v5`、`mt7996e` Wi-Fi 7 MLO、源码构建的基带控制/RPC/文件服务守护进程、`v5netd` + `nftables` 软件流表转发，以及基于 GitHub Primer 的轻量 Web 管理界面。
- **对称 A/B OTA 升级**：签名 `.v5u` 升级包仅写入非活动槽位，支持 600 秒试运行与异常自动回滚（[ADR-0050](docs/adr/0050-dual-v5-ab-slots.md)）。
- **可逆的原厂 ↔ V5 往返切换**：写入前强制完成全分区双向校验备份，可随时安全切回原厂 RP0103 固件（[stock-v5-round-trip.md](docs/runbooks/stock-v5-round-trip.md)）。
- **默认安全**：发布版（`prod`）镜像不预置任何 SSH 登录私钥或默认密码；请将个人公钥写入 `/data/v5/etc/authorized_keys` 或通过 Web UI 配置。
- **可复现与可验证**：外部源码、交叉工具链及 B0 固件摘要均锁定在 `sources.lock`、`toolchain.lock` 与 `firmware.lock`；正式发布均附带 SSH 签名清单。

## 与原厂固件功能对照

| 模块 | 原厂固件（RP0103） | V5 |
|---|---|---|
| **内核与驱动** | Linux `5.15.134` + 原厂闭源 `.ko` | Linux `6.18.44-v5`，源码构建 `mt76`/`mt7996e`，零原厂 `.ko` |
| **升级与 A/B 双槽** | 无签名云端 FOTA，B 槽仅作原厂回退 | 签名 `.v5u` 对称 A/B OTA、防回滚与 600 秒试运行自动回退 |
| **5G / 4G 蜂窝** | 原厂 CCCI/MIPC、短信、PLMN 搜网、PIN | 全自研控制/RPC/FS（`B2=0`），拨号、锁频/锁小区、SA/NSA；暂不支持 PLMN 搜网、写 PIN 与发短信 |
| **Wi-Fi** | 2.4/5 GHz、160 MHz、WPA3、EasyMesh | `mt7996e` + `hostapd` 2.12，2.4/5 GHz、MLO、访客 AP（WPA2-PSK + PMF；无 WPA3-SAE 与 EasyMesh） |
| **路由与防火墙** | `iptables`/HNAT、PPPoE、UPnP | `v5netd` + `nftables` 转发、IPv6 RA/DHCPv6、多 WAN 容灾/分流、沙箱化 Lua 上行认证插件、聚合 QoS；无 PPPoE 与 UPnP |
| **Web 管理与接入** | `nginx` + Vue2、密码 SSH、telnet、ADB、TR-069 | `v5webd` 默认明文 HTTP（TLS 可选）+ Primer SPA（中/英）、仅公钥 SSH；无 telnet、ADB 与 TR-069/云控 |
| **硬件外设** | LED、风扇、RESET/POWER 按键、USB-C | LED、温控风扇阶梯调速、硬件看门狗、RESET/POWER/WPS 物理切槽键、USB-C NCM/ECM 网卡与 OOB |
| **主动精简项** | VoIP/SIP、DDNS、VPN 服务端、EasyMesh、云管理 | 按架构设计主动移除 |

完整 104 项实测对照表见 [capability-inventory.md](docs/reference/capability-inventory.md)（基线目标矩阵：[V5_PARITY_MATRIX.md](docs/reference/V5_PARITY_MATRIX.md)）。

## 开始之前

> **硬件前置条件（原厂 → V5）**：从原厂固件首次刷入 V5（以及双槽均无法启动时的灾难恢复）需要拆机，并在主板背面预留的 UART 焊盘上焊接 4 针排针（`3.3V` TTL、`921600 8N1`）。焊盘位置、引脚定义与接线参考图请见 [docs/access.md](docs/access.md#hardware-prerequisite-uart-header)。

- 刷入 V5 之后，日常 OTA 升级（`deploy.py`）与有线切回原厂（`v5trip.py to-stock`）**均不再需要连接串口**。
- 从 V5 升级到 **V6**（下一代版本，在 `main` 上开发）需要再次使用串口：V6 由工作站通过串口 drill 安装（[drill.md](docs/runbooks/drill.md)）。
- 本仓库**不分发**原厂固件、Bootloader/Modem 镜像或单机 Wi-Fi 校准数据。

## 首次接入

建议将电脑网线连接至设备背面**下方的 1G LAN 口**进行首次配置与日常管理。

| 项目 | 默认值 / 行为说明 |
|---|---|
| **Web 管理界面** | `http://192.168.9.1/`（LAN `br-lan`，默认明文，TLS 可选）· USB-C OOB `169.254.9.1`（`usb0`） |
| **Web UI 初始密码** | `v5gw-first` — 首次登录强制修改密码（详见 [gui-access.md](docs/runbooks/gui-access.md)） |
| **SSH 接入** | `root@192.168.9.1`，仅公钥认证（无默认密码）；请将公钥写入 `/data/v5/etc/authorized_keys` 或在 Web UI 中配置 |
| **默认 Wi-Fi SSID** | 主网络（2.4 / 5 GHz 合一）：`V5-WiFi` · 访客网络（2.4 GHz）：`V5-WiFi-Guest` |
| **默认 Wi-Fi 密码** | 无固定默认密码 — 首次启动自动随机生成 16 位小写字母+数字，写入 `/data/v5/secrets/wifi_psk` 与 `/data/v5/secrets/wifi_guest_psk`（`0600`）；请通过有线 LAN/USB 登录 Web UI 重新设置（或经 SSH 查看） |

## 快速开始

### 1. 运行宿主机门禁检查

在 Ubuntu 24.04（原生 Linux 或 WSL2）下执行：

```bash
sudo apt-get update
sudo apt-get install -y gcc make python3 shellcheck libssl-dev liblua5.4-dev squashfs-tools
make check
```

`make check` 会在无需 `_local/` 私密资产和真机连接的情况下，完成文档、配置规范、防泄漏、C 编译与单元测试检查。

### 2. 构建并安装你的第一个镜像

按 [first-image.md](docs/runbooks/first-image.md) 的步骤拉取哈希锁定的基础构建包（`fetch_inputs.py`）、生成你自己的 `usign` OTA 密钥对、构建镜像（`make image`），并通过 `deploy.py` 或 `v5trip.py to-v5` 刷入设备。如需定制内核或 Wi-Fi 模块，请参阅 [build-environment.md](docs/reference/build-environment.md) 与 [image-build.md](docs/runbooks/image-build.md)。

### 3. 验证发布包签名

Beta 及后续版本均使用 SSH 发布密钥 `v5-release-2026` 签名（指纹 `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`）。可使用如下命令校验 `manifest.json` 与 `SHA256SUMS`：

```bash
python3 tools/verify_release.py --dir releases/<version>
```

信任链与密钥清单详见 [release-signing.md](docs/reference/release-signing.md)。

## 仓库结构

```text
docs/            架构文档、ADR 决策记录、操作手册、参考契约与文档索引
src/             V5 自研 C 守护进程、公共库与基带/Wi-Fi 用户态辅助脚本
packages/        构建配方、SBOM 输入与 CVE 安全公告视图
board/lg6151m/   设备树（DTS）与板级硬件定义
configs/         内核配置片段、BusyBox、网络与健康检查配置
tools/           门禁检查（check/）、构建打包（build/）与设备运维（devkit/）
tests/unit/      宿主机单元测试与实时契约测试套件
*.lock           外部源码、固件摘要与工具链锁定文件（外部源码树不入库）
```

外部源码树（内核、OpenWrt、BusyBox）与本地密钥、设备备份统一存放在 `_local/` 目录（已加入 `.gitignore`）。

## 免责声明

- **独立开源项目**：本项目为独立维护的开源项目，与烽火通信（FiberHome）、联发科（MediaTek）或任何电信运营商均无隶属、背书或官方支持关系。
- **风险自担**：本固件及相关工具按**“现状”（AS IS）**提供，不附带任何形式的明示或默示担保（详见 [LICENSE](LICENSE)）。拆机、焊接串口排针或刷入非官方固件可能导致原厂保修失效，并存在设备损坏、变砖或数据丢失的风险，相关操作后果由使用者自行承担。
- **合规责任**：使用者须自行确保设备的射频发射、频段使用及网络接入行为符合所在地区的法律法规、无线电管理规定及运营商服务条款；修改后的固件不具备 Wi-Fi CERTIFIED 或运营商入网认证。

## 安全边界、贡献与许可

- **A/B 安全红线**：当前运行中的 rootfs 与 B0 分区严格只读，日常升级仅写入非活动槽位（A 槽写 `p38`/`p39`，B 槽写 `p25`/`p26`）；`bootctrl` 仅允许通过 `/dev/mmcblk0p1` 偏移 2061 写入，且仅在通过 rootfs 四重门禁后才由 `S98v5boot` 清除 `TRY` 标志。
- **参与贡献与漏洞反馈**：PR 与 CI 规范见 [CONTRIBUTING.md](CONTRIBUTING.md)，安全漏洞披露流程见 [SECURITY.md](SECURITY.md)。
- **许可证与声明**：V5 原创代码采用 MIT 许可证（[LICENSE](LICENSE)），第三方及内核组件保留各自原有许可（[NOTICE](NOTICE)）。FiberHome、MediaTek、MT6990、MT7992、OpenWrt、GitHub 与 GitHub Primer 均为各自所有者的商标；修改后的固件不具备 Wi-Fi CERTIFIED 认证，详见 [legal-review.md](docs/reference/legal-review.md)。
