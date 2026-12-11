# V4 Baseline Snapshot (P0.1)
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/baseline-v4.md`; see [what `docs/archive/` means](../README.md).

> Date: 2026-11-08 15:41 local (07:41 UTC). Method: SSH read-only. No device write, no reboot, no load test.
> Raw evidence is stored outside git in (local workstation capture) with a SHA-256 manifest.

## 1. Identity

| Item | Value |
|---|---|
| OS | OpenWrt 23.05.0 r23497-6637af95aa |
| Target | gem6xxx/evb6990_cpe_mt7992_emmc |
| Kernel | 5.15.134 aarch64 |
| Boot slot | a (`bootslot=a`) |
| Uptime at sample | 42072 s (about 11 h 41 m) |
| Loadavg at sample | 7.32 / 7.47 / 7.61 |
| Rootfs mount | `/dev/root`, 100% used (squashfs) |
| `/data` | 45% used (1,040,080 KiB of 2,495,936 KiB) |

## 2. Boot control and partition hashes

`p1` offset 2060, 10 bytes:

```text
0f 00 01 00 00 0e 00 01 00 00
```

Decoded: A priority 15, A TRY 0; B priority 14, B success 0. The A slot is current and TRY_A is clear.

| Partition | Name | SHA-256 |
|---|---|---|
| p1 | misc (bootctrl) | `1b99e9a8ad3e031ae3cab819aeacc3e95136553fd678d9c2741ec71f6b8e231f` |
| p25 | boot_a | `50a0cea5de78a61c5aeb6bd6ae4e665fb820dd0e3d5d5e6931538492f7f02844` |
| p26 | rootfs_a | `ba6da0b4f43dd1919240b83def2b833b24417d7e5640c410eb93b9a6e69b0c5b` |
| p39 | rootfs_b | `f07559293a0d208c143ff0b3d418795b0ddc158ada13998c79479ad0feaa93e2` |

**Important observation:** p25 and p38 (boot_b) have the same SHA-256. The V4 custom firmware changed the rootfs (p26), not the boot image. The official B slot is therefore `p38` + `p39`, and its boot image is the same stock boot as the current A slot.

GPT header/entries (first 34 sectors) SHA-256: `f16118d4143d61ccf26fafc441468882a3d9206aa7195417de97129fccaf3079`.

Full 46-partition geometry: [gpt-layout.tsv](../../reference/gpt-layout.tsv).

Key partitions:

| Partition | Name | Start sector | Size |
|---|---|---:|---:|
| p1 | misc | 64 | 512 KiB |
| p23 | lk_a | 573504 | 1 MiB |
| p24 | tee_a | 575552 | 1 MiB |
| p25 | boot_a | 577600 | 32 MiB |
| p26 | rootfs_a | 643136 | 128 MiB |
| p36 | lk_b | 1118272 | 1 MiB |
| p37 | tee_b | 1120320 | 1 MiB |
| p38 | boot_b | 1122368 | 32 MiB |
| p39 | rootfs_b | 1187904 | 128 MiB |
| p46 | user_data | 2447424 | 2.49 GiB |

## 3. B0 hashes

All A/B pairs are byte-identical at this baseline. This is the rollback floor; V5 must not write these partitions.

| Partition | Name | Size | SHA-256 |
|---|---|---:|---|
| p15 / p28 | md1img_a / b | 80 MiB | `6e574886e6a8434bc06ad29d88857f16f1c5df852ac1dab3b5c597a89d27c550` |
| p16 / p29 | md1dsp_a / b | 10 MiB | `83bb51c52edd7eebf289e45d4ac2f000a55710bd0f9307f8f41379e9618b479d` |
| p17 / p30 | spmfw_a / b | 1 MiB | `00e8a609b341db5efac27ec6e4b4a7c9ab3bca3265097055674d5aced01b212a` |
| p18 / p31 | pi_img_a / b | 1 MiB | `549d7e4fa4be498df9873f2d3da661595baad99a4e12fb8f04c2e0b218e52549` |
| p19 / p32 | dpm_a / b | 1 MiB | `428ee95a243d58a7c460260e30dea07995e3903509498876e4f685a5b83a73d7` |
| p20 / p33 | medmcu_a / b | 1 MiB | `2934811d0da8c1f613506ab82c2bf7044fa63ffad32cd5c979cbb85f9b29bbe7` |
| p21 / p34 | sspm_a / b | 1 MiB | `0af743c54e611fefaefe6c1c8fafcfde119174ab80e9308c963ef0867d681f4a` |
| p22 / p35 | mcupm_a / b | 1 MiB | `ef58b83e24b5a42adf8978ca8b08fa6cfd5130ed0542c22d3b9fae00e3eb34ab` |
| p23 / p36 | lk_a / b | 1 MiB | `5550839c536a822b32896b0f9297eaa7180447c3d76baf18bbd9ea41f7244717` |
| p24 / p37 | tee_a / b | 1 MiB | `6e0bff0cc6e3a9bc01db31bc2ed3996f6151daad73cd23f19687ffac3a0b9d72` |
| p25 / p38 | boot_a / b | 32 MiB | `50a0cea5de78a61c5aeb6bd6ae4e665fb820dd0e3d5d5e6931538492f7f02844` |

Machine-readable table: [b0-hashes.tsv](../../reference/b0-hashes.tsv).

## 4. Rootfs and service inventory

| Item | Count / value |
|---|---|
| `/etc/init.d` scripts | 80 |
| `/etc/rc.d` links | 81 |
| Loaded modules | 163 |
| Processes in `ps w` | 275 |
| Vendor WiFi modules | 14 (mt_wifi/mt7992/mtk_* / connac_if / conninfra / wifi_md_coex / hw_nat / mapfilter) |
| Vendor firmware/EEPROM files | 11 relevant files under `/lib/firmware` |

Vendor services present at baseline include ccci_fsd, ccci_mdinit, ccci_rpcd_com, ql_ril_service, mipc_wan_cli, atcid, atci_service, hostapd/wpad, dnsmasq, dropbear, uhttpd, and the vendor ql_* set. These are inventory facts, not V5 dependencies.

## 5. Thermal and storage

| Item | Value |
|---|---|
| `soc_max` | 52.4 C |
| Hottest zone at sample | 52.5 C (gpu1) |
| Fan | 0 (both pwm-fan cooling devices) |
| `/` | 47,872 KiB total, 100% used |
| `/data` | 2,495,936 KiB total, 45% used |
| `/tmp` | 869,092 KiB total, 1% used |

## 6. Caveats

- This is a read-only snapshot under load 7.3, not a quiet boot baseline. Boot time and throughput are P0.1b, deferred to the night window.
- The rootfs is 100% full by design (squashfs). Do not use free space on `/` as a health signal.
- No RTC. Absolute device time is unreliable until NTP sync; this snapshot records UTC from the device and the sample time from the host.
- The p39 hash is the baseline for every future session. A change is an incident, not a variance.

## 7. Evidence

```text
(local workstation capture)
(local workstation capture)
(local workstation capture)
```

Raw serial logs and future drill evidence stay outside git.
