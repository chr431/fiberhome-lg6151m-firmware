# fiberhome-lg6151m-firmware

[English](README.md) | 简体中文

面向 **烽火 FiberHome LG6151M** 5G CPE（联发科 MT6990/T830、MT7992 Wi-Fi 7、eMMC）的源码优先 OpenWrt 替代固件。**`main` 分支构建 V6**（OpenWrt 基础树 + 声明式覆盖层 + 共享 Linux `6.18.44` 内核 + `src/` 平台守护进程）；已冻结的 **V5 Core（`5.0.1`）** 维护在 `release/5.0` 分支（[ADR-0060](docs/adr/0060-v6-openwrt-base-and-platform-split.md)、[ADR-0063](docs/adr/0063-generation-model-by-reference.md)）。

> 当前版本：[VERSION](VERSION) · 兼容性矩阵：[COMPATIBILITY.md](COMPATIBILITY.md) · 项目状态：[project-state.md](docs/reference/project-state.md) · 完整文档索引：[docs/README.md](docs/README.md)

## 核心特性

- **OpenWrt 基础与自研平台栈**：Linux `6.18.44`（[ADR-0065](docs/adr/0065-v6-kernel-profile.md)）、`mt7996e` Wi-Fi 7、`procd`/`netifd`/`fw4`、`lg6151m-*` 平台守护进程（`B2=0`）与 LuCI（`luci-app-lg6151m`）。
- **对称 A/B OTA 升级**：签名 sysupgrade 升级包（`lg6151m-upgrade`）仅写入非活动槽位，支持 600 秒试运行与异常自动回滚（[ADR-0061](docs/adr/0061-v6-update-chain.md)）。
- **可逆的原厂 ↔ V6 往返切换**：通过 `stocktrip.py` 在写入前强制完成全槽位校验备份，支持原厂 RP0103 与 V6 双向直切（[ADR-0068](docs/adr/0068-v6-lead-rulings-on-stock-return-portal-and-scope.md)）。
- **默认安全**：默认 80 端口明文 HTTP（安装有效证书后自动切换 HTTPS + 600 秒 HSTS）、首次启动强制设置 root 口令、仅公钥 SSH，不硬编码公共 DNS（[ADR-0064](docs/adr/0064-v6-security-baseline.md)）。
- **可复现与可验证**：外部源码、OpenWrt feeds、交叉工具链及 B0 固件摘要均锁定在 `sources.lock`、`openwrt/feeds.lock`、`toolchain.lock` 与 `firmware.lock`。

## 与原厂固件功能对照

| 模块 | 原厂固件（RP0103） | V6（`main`） |
|---|---|---|
| **内核与驱动** | Linux `5.15.134` + 原厂闭源 `.ko` | Linux `6.18.44`，源码构建 `mt76`/`mt7996e`，零原厂 `.ko` |
| **升级与 A/B 双槽** | 无签名云端 FOTA，B 槽仅作原厂回退 | 签名 sysupgrade（`lg6151m-upgrade`）、对称 A/B、防回滚与 600 秒试运行 |
| **5G / 4G 蜂窝** | 原厂 CCCI/MIPC、短信、PLMN 搜网、PIN | 源码构建 `lg6151m-*` 控制/RPC/FS（`B2=0`）、拨号、锁频/锁小区、SA/NSA |
| **Wi-Fi** | 2.4/5 GHz、160 MHz、WPA3、EasyMesh | `mt7996e` + `wpad-openssl`，2.4/5 GHz，加载 `fh_data` 出厂校准 EEPROM |
| **路由与防火墙** | `iptables`/HNAT、PPPoE、UPnP | OpenWrt `netifd` + `fw4`（`nftables`）、`dnsmasq-full`、`odhcpd`、上行认证 `v3` |
| **Web 管理与接入** | `nginx` + Vue2、密码 SSH、telnet、ADB、TR-069 | LuCI（`luci-app-lg6151m`）默认 HTTP（HTTPS 可选）、首启改密、仅公钥 SSH |
| **硬件外设** | LED、风扇、RESET/POWER 按键、USB-C | `lg6151m-hw`（LED、温控风扇、hwmon、按键）、USB-C NCM/ECM 网卡 |
| **主动精简项** | VoIP/SIP、DDNS、云管理、TR-069 | 按架构设计主动移除 |

V6 能力基线矩阵见 [V6_PARITY_MATRIX.md](docs/reference/V6_PARITY_MATRIX.md)；V5 历史 104 项实测对照表见 [capability-inventory.md](docs/archive/reference/capability-inventory.md)。

## 开始之前

> **硬件前置条件（原厂 → V6）**：从原厂固件首次刷入（以及双槽均无法启动时的灾难恢复）需要拆机，并在主板背面预留的 UART 焊盘上焊接 4 针排针（`3.3V` TTL、`921600 8N1`）。焊盘位置、引脚定义与接线参考图请见 [docs/access.md](docs/access.md#hardware-prerequisite-uart-header)。

- 刷入 V6 之后，日常 OTA 升级（`lg6151m-upgrade` / `deploy.py`）与切回原厂（`stocktrip.py`）**均不再需要连接串口**。
- 本仓库**不分发**原厂固件、Bootloader/Modem 镜像或单机 Wi-Fi 校准数据。

## 首次接入

请将电脑网线连接至设备背面**下方的 1G LAN 口**进行首次配置。设置 root 密码之前两个 Wi-Fi 射频保持关闭；完成设置后，每个射频使用单独的随机每机密钥（可在 LuCI 的 **网络 → 无线** 查看）。

| 项目 | 默认值 / 行为说明 |
|---|---|
| **Web 管理界面** | `http://192.168.9.1/`（`br-lan` 上的 LuCI，默认明文 HTTP，安装有效证书后自动切换 HTTPS）· USB-C OOB `169.254.9.1`（`usb0`） |
| **默认 Wi-Fi** | `LG6151M-2.4G`（2.4 GHz）与 `LG6151M-5G`（5 GHz），首次通过有线 LAN 设置 root 密码前保持关闭；之后启用并使用每机独立随机 PSK（WPA2/WPA3），可在 **网络 → 无线** 查看 |
| **Root / LuCI 密码** | 首次启动强制设置管理员口令（[ADR-0064](docs/adr/0064-v6-security-baseline.md)） |
| **SSH 接入** | `root@192.168.9.1`，仅公钥认证（禁用密码登录） |

## 快速开始

### 1. 运行宿主机门禁检查

在 Ubuntu 24.04（原生 Linux 或 WSL2）下执行：

```bash
sudo apt-get update
sudo apt-get install -y gcc make python3 shellcheck libssl-dev liblua5.4-dev squashfs-tools
make check
```

`make check` 会在无需 `_local/` 私密资产和真机连接的情况下，完成文档、配置规范、防泄漏、C 编译与单元测试检查。

### 2. 准备并构建 V6 镜像

请参阅 [openwrt/README.md](openwrt/README.md) 准备锁定版本的 OpenWrt 基础树（`make v6-prepare`）并构建镜像（`make v6-build`），首次刷机步骤见 [docs/access.md](docs/access.md) 与 [docs/runbooks/drill.md](docs/runbooks/drill.md)。

### 3. 验证发布包签名

Beta 及后续版本均使用 SSH 发布密钥 `v5-release-2026` 签名（指纹 `SHA256:gRt7QTx5eg44qE/shuJtma5Q8fgyC4bmGw+eyLV3ZBk`）。可使用如下命令校验 `manifest.json` 与 `SHA256SUMS`：

```bash
python3 tools/verify_release.py --dir releases/<version>
```

信任链与密钥清单详见 [release-signing.md](docs/reference/release-signing.md)。

## 仓库结构

```text
docs/            架构文档、ADR 决策记录、操作手册、参考契约与文档索引
openwrt/         V6 OpenWrt 声明式覆盖层、feed 包、内核补丁与 DTS 映射及构建脚本
src/             共享平台 C 守护进程、公共库与基带/Wi-Fi 辅助模块
packages/        SBOM 输入与 CVE 安全公告视图
board/lg6151m/   权威设备树（DTS）与板级硬件定义
configs/         共享内核配置片段与重置配置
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

- **A/B 安全红线**：当前运行中的 rootfs 与 B0 分区严格只读，日常升级仅写入非活动槽位（A 槽写 `p38`/`p39`，B 槽写 `p25`/`p26`）；`bootctrl` 仅允许通过 `/dev/mmcblk0p1` 偏移 2061 写入，且仅在启动验证通过后由 `lg6151m_boot_done` 清除 `TRY` 标志。
- **参与贡献与漏洞反馈**：PR 与 CI 规范见 [CONTRIBUTING.md](CONTRIBUTING.md)，安全漏洞披露流程见 [SECURITY.md](SECURITY.md)。
- **许可证与声明**：原创平台与工具代码采用 MIT 许可证（[LICENSE](LICENSE)），第三方及内核组件保留各自原有许可（[NOTICE](NOTICE)）。FiberHome、MediaTek、MT6990、MT7992、OpenWrt 与 GitHub 均为各自所有者的商标；修改后的固件不具备 Wi-Fi CERTIFIED 认证，详见 [legal-review.md](docs/reference/legal-review.md)。
