# P4 WiFi: source mt76/mt7996e on the MT7992 radio

## Question

The V5 image is supposed to drive the WiFi radio with the in-tree mt76 driver
(mt7996e) instead of the vendor mt_wifi7 stack. Three things have to hold: the
module stack has to load, the stock (B0) MT7992 firmware blobs have to be
acceptable to mt76 under the names it asks for, and hostapd has to bring an AP up
on 2.4 GHz and 5 GHz. This document records what is verified about each of those,
the capability matrix that decides what V5 may promise, and the decision rule for
the case where the probe fails.

Status: host phase complete, device probe **not yet run**. Nothing in this
document claims a working AP.

## Method

1. Every claim is tagged `verified` (two independent sources agree),
   `observed` (single reproducible source) or `unverified`.
2. Sources:
   - the night rootfs tree under `_local/build/rootfs-v5-ssh` (module set,
     firmware set, `etc/rc.d/S20wifi`);
   - the mt7996 sources used for the night kernel build, read directly
     (`mt7996/mcu.c`, `mt7996/eeprom.c`, `mt7996/init.c`, `mt7996/mt7996.h`,
     `net/wireless/reg.c`, `net/mac80211`);
   - the stock V4 rootfs exported into the V4 analysis tree (`lib/firmware`,
     `usr/sbin`, `lib`, `fhrom/fhshell/fac_start_wifi.sh`, `sbin/smp.sh`, opkg
     file lists) - B0/B2 material, never copied into git;
   - the live device, read-only through the night broker
     (`_local/tools/devctl.py run --readonly`).
3. Container analysis tooling and raw dumps live outside git under
   `_local/work/p4-wifi/tools/` and (local workstation capture).

## Evidence

### E1. The module stack is complete (verified)

`lib/modules/6.18.44-v5` in the night rootfs carries exactly five modules, and
`modules.dep` matches the load order S20wifi already uses:

```
cfg80211 -> mac80211 -> mt76 -> mt76-connac-lib -> mt7996e
```

| module | bytes | depends |
|---|---:|---|
| cfg80211 | 20,412,256 | - |
| mac80211 | 34,099,672 | cfg80211 |
| mt76 | 8,343,072 | mac80211, cfg80211 |
| mt76-connac-lib | 2,376,088 | mt76, mac80211, cfg80211 |
| mt7996e | 7,390,056 | mt76, mac80211, mt76-connac-lib, cfg80211 |

All five report `vermagic=6.18.44-v5 SMP mod_unload aarch64`. Two independent
facts agree on the dependency order: each `.ko` carries the same `depends=`
string, and `modules.dep` and S20wifi list the same order.

**No mt76-pci module is required.** `CONFIG_MT76_PCI=m` is set in the kernel
config, but that symbol only builds the PCI glue for the older chips
(mt76x0/mt7615/mt7915, all disabled); for this family the glue is
`mt7996/pci.c` inside `mt7996e.ko`, and no `mt76-pci.ko` is produced by the
night kernel build. `cfg80211` and `mac80211` are both present, so the stack has
no missing dependency.

### E2. mt7996e asks for firmware by chip id, and the rootfs has the wrong chip (verified)

`mt7996/mcu.c` selects firmware through `fw_name(dev, ...)`: it switches on
`mt76_chip()` (the PCI device id) and then on `dev->var.type`. For this board
(PCI id `0x7992`, see E5) the names are:

| purpose | name requested |
|---|---|
| ROM patch | `mediatek/mt7996/mt7992_rom_patch.bin` (or the `_23` variant for var type 23) |
| WM firmware | `mediatek/mt7996/mt7992_wm.bin` |
| DSP firmware | `mediatek/mt7996/mt7992_dsp.bin` |
| WA firmware | `mediatek/mt7996/mt7992_wa.bin` |
| EEPROM default | `mt7992_eeprom.bin`, `_2i5i`, `_2i5e`, `_23`, `_23_2i5i` |

The night rootfs ships only the MT7996 ("mt6990") set -
`mt7996_wa.bin`, `mt7996_wm.bin`, `mt7996_dsp.bin`, `mt7996_rom_patch.bin` and
`mt7996_eeprom.bin` as symlinks to `mt7996_*_mt6990.bin` - and its eeprom
default declares chip id `0x7990`. Consequence, predicted before touching the
device: a bare `insmod mt7996e.ko` fails at ROM-patch load with `-ENOENT` and no
PHY appears. The firmware must therefore be served from the writable partition:
`/sys/module/firmware_class/parameters/path=/data/v5/firmware`.

### E3. Stock to mt76 firmware mapping (layout verified, MCU ABI unverified)

Stock files come from the V4 rootfs `/lib/firmware` (B0, device-local, never in
git).

| mt76 name | stock file | bytes | sha256 |
|---|---|---:|---|
| `mt7992_rom_patch.bin` | `WIFI_MT7992_PATCH_MCU_1_1_hdr.bin` | 20,640 | `4c67fcff0b1232e58a704d6df82820b5f29b93daa36b412bef9ceb00e31e4909` |
| `mt7992_wm.bin` | `WIFI_RAM_CODE_MT7992_1_1.bin` | 1,652,000 | `6c09e5b7259b95e27ed9187acf7b2cc6bd420e7125d100695291f74a4a6f65cc` |
| `mt7992_wa.bin` | `WIFI_MT7992_WACPU_RAM_CODE_1_1.bin` | 506,800 | `7a5fe4a267934908757f19b6156c782df25deec9ba25423fe2c7336371aee011` |
| `mt7992_dsp.bin` | `WIFI_MT7992_PHY_RAM_CODE_1_1.bin` | 63,536 | `f14cb7f6990456edd2e2c271dcf3fd01bff6f917270971cfa39f8adde55ab258` |
| `mt7992_eeprom.bin` (fem EXT) | `MT7992_MT7976_MT7977_EEPROM_BE7200_ePAeLNA_midFEM.bin` | 7,680 | `996af9ab600568a818dcd260a1e6a0355db68e4979f8ca628385fac225d9147e` |
| `mt7992_eeprom_2i5i.bin` (fem INT) | `MT7992_MT7975_MT7979_EEPROM_BE7200_iPAiLNA.bin` | 7,680 | `e460f4daf364d5a5432ed31a90d7808f7139ca1c4daa5bd49d9735dd2478b018` |
| `mt7992_eeprom_2i5e.bin` (fem MIX) | `MT7992_MT7975_MT7977_EEPROM_BE7200_2i5e_sky_nonlinear.bin` | 7,680 | `e7dedb96147eee8c7eab325cf2dd8992fe4974e1fb7d2494144d095c43cc51c6` |
| `mt7992_eeprom_23.bin`, `_23_2i5i` | `MT7992_MT7978_MT7979_EEPROM_BE6500_iPAiLNA.bin` (inference) | 7,680 | `e08f38e1bab2e538da4c2173090be9854ddcb89e111d58c00640feb484afafbe` |

Container check, from two independent directions (the mt7996 structures read from
source, and a host script that only walks the bytes):

- the ROM patch parses exactly as `struct mt7996_patch_hdr`: platform `ALPS`,
  build stamp 2024-11-15, `n_region=1`, one `PATCH_SEC_TYPE_INFO` section at
  offset 160, length 20,480, load address `0x900000`, ending exactly at EOF;
- WM, WA and DSP parse exactly as `struct mt7996_fw_trailer` (format version 2,
  flag 1) with plausible region tables: WM 8 regions, WA 3, DSP 2, with load
  addresses in the ranges the driver expects for each RAM type.

Not verified: the MCU ABI version. The driver prints the firmware build date and
version but never validates them, and the stock blobs (2024-11-15) are newer than
the OpenWrt reference blobs the driver was built against (2024-05-10). A mismatch
would surface as `Failed to send patch` or `Failed to start patch` at insmod.

Residual unknown: the sum of region lengths is 36 B (WA, DSP) to 124 B (WM)
smaller than the payload area in front of the region table. The OpenWrt reference
blobs show the same slack (36, 148, 36), and mt76 sends regions sequentially from
offset 0 without validating that slack, so it is tolerated - but only a
successful probe turns that static reading into a fact.

### E4. EEPROM: the driver can overwrite factory calibration (verified)

`mt7996_eeprom_load()` reads the on-chip efuse through the MCU. Then
`mt7996_eeprom_check_or_use_default()` always requests the default blob matching
the detected variant and runs `mt7996_eeprom_variant_valid()` on it. If the file
does not match the variant, the driver copies the **file** over the efuse data and
sets `flash_mode = true`. The variant itself is detected from `MT_PAD_GPIO` straps
(`var.type`) and the ADIE chip id (`var.fem`: `0x7975`, `0x7979`, `0x7976-C`
internal, `0x7977` with `adie_comb=1` mixed, otherwise external).

That makes the eeprom blob a safety-critical input, not a convenience default:
staging a wrong one silently replaces calibrated per-board power and antenna data.
The stock set contains four `0x7992` candidates plus `MT7992_EEPROM.bin`, and the
last one declares chip id `0x7990` despite its name, so it is not a valid default
for this board. Probe rule: stage all candidates, and if dmesg shows
`eeprom load fail, use default bin`, treat the calibration as replaced, stop and
report rather than continue. The efuse cannot be compared from user space before
and after, so that dmesg line is the observable.

### E5. Live device baseline (observed, read-only)

Through the night broker, before any module work:

```
uname -r                                 -> 6.18.44-v5
wc -l of /proc/modules                   -> 0
0001:01:00.0 vendor                      -> 0x14c3  (MediaTek)
0001:01:00.0 device                      -> 0x7992  (MT7992)
0001:01:00.0 class                       -> 0x028000 (network controller)
/sys/class/ieee80211                     -> does not exist
```

The booted image also has no `/lib` at all: no `/lib/modules` and no
`/lib/firmware`. It is the minimal P1 rootfs, not the ssh candidate. `/data/v5`
exists as a writable directory. Two consequences: the probe can only run on the
ssh rootfs that carries `/lib/modules`, and the WiFi firmware must travel with the
stage tarball because no image provides it for MT7992.

### E6. hostapd and iw for the probe (verified)

The V4 rootfs provides `usr/sbin/hostapd`, `usr/sbin/iw` and the libraries they
need (aarch64, musl, PIE). The V4 musl loader `ld-musl-aarch64.so.1` is
byte-identical (sha256
`542e5c08787bd59c27dd06cbe0fc8a725ab8897b19abeec2f77c8a8a4dcfb41a`) to the loader
in the night rootfs, which is why these binaries load on V5 at all; the rest of
the closure has to be staged: `libcrypto.so.3`, `libssl.so.3`,
`libubox.so.20230523`, `libubus.so.20230605` and `libnl-tiny.so.1`, plus
`libgcc_s.so.1` and musl, which the rootfs already has.

`hostapd -v` under qemu-user reports `hostapd v2.11-devel`, and the binary is
MediaTek-patched: it carries EHT/802.11be keywords (`ieee80211be`,
`eht_oper_chwidth`, `eht_mu_beamformer`, `eht_su_beamformee`) and an MLO path
that is driven by vendor driver events (`hostapd_event_bss_mlo_info` and
`mtk_set_mlo_preset_link_id`, plus the string "no standard mlo ie, try to get ml
info from mtk vendor ie").

Two limits follow. First, `CONFIG_CFG80211_WEXT` is not set in the night kernel,
so `iwconfig` and `iwpriv` are useless and `iw` (nl80211) is the only tool.
Second, this hostapd is a vendor binary staged for the probe only; a source-built
hostapd stays open P4.3 work, and no OpenWrt or hostapd source tree is staged on
this host, so it cannot be produced inside tonight's window.

### E6b. This hostapd rejects a plaintext passphrase (verified)

Running the staged binary under qemu-user with `hostapd -t` (config validation
only, no radio needed) gives a hard constraint that a stock hostapd does not
have:

```
Line 8: invalid WPA passphrase length 0 (expected 8..63)
WPA-PSK enabled, but PSK or passphrase is not configured.
2 errors found in configuration file
```

A minimal config with only `wpa=2`, `wpa_key_mgmt=WPA-PSK` and
`wpa_passphrase=<valid 8..63 char value>` fails, while the same config with
`wpa_psk=<64 hex>` passes, and `wpa_key_mgmt=SAE` with `sae_password=` passes.
The vendor patch therefore consumes the passphrase somewhere before the length
check, so a plaintext WPA2 passphrase cannot be used with this binary at all.

The skeleton adapts instead of guessing: `wifi-runtime-conf.sh` emits
`wpa_psk=` for WPA2 (the secret file must hold the pre-derived 64-hex PSK) and
`sae_password=` for WPA3, and it fails closed if WPA2 is asked for with a
passphrase. Both generated configurations - 2.4 GHz WPA2 and 5 GHz WPA3-SAE -
then validate with **zero errors and zero warnings** under `hostapd -t`
(`dump_file` had to be dropped as DEPRECATED). The PSK is derived out of band
with a host helper that reads the passphrase on stdin, so the passphrase never
appears in a process list; the derivation is checked against the published
wpa_supplicant test vector (SSID `IEEE`, passphrase `password`).

### E7. Regulatory domain: 2.4 GHz usable, 5 GHz blocked by default (verified from source)

The night kernel sets `CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=y` and
`CONFIG_CFG80211_USE_KERNEL_REGDB_KEYS=y`, but the image ships
`lib/firmware/regulatory.db` without `regulatory.db.p7s`. cfg80211 therefore
rejects the database and stays on its built-in world regdomain. Reading
`world_regdom` in `net/wireless/reg.c`:

| range | flags | AP possible |
|---|---|---|
| 2412-2462 MHz (ch 1-11) | no NO_IR | yes |
| 2467-2472 MHz (ch 12-13) | NO_IR | no |
| 5180-5240, 5260-5320, 5500-5720, 5745-5825 MHz | NO_IR, plus DFS on the middle two | no |

A 2.4 GHz AP on ch 1-11 is permitted, while **every 5 GHz range is NO_IR** under
the world regdomain, which blocks an AP there regardless of hostapd's
`country_code`. The kernel has no early-hint path that would let a module
parameter alone set a country, so a country has to be resolved through a signed
database.

**Mitigation staged:** a signed pair from wireless-regdb 2026.09.03
(`regulatory.db` 6,348 B sha256 `7e236cae...`, `regulatory.db.p7s` 1,085 B
sha256 `50332f0d...`) now sits in the stage at
`firmware/regulatory.db` and `firmware/regulatory.db.p7s`. cfg80211 loads the
database through `request_firmware` at module init, so the probe must set
`/sys/module/firmware_class/parameters/path=/data/v5/firmware` **before**
`insmod cfg80211.ko`; after that `dmesg` either reports a loaded regulatory
database (5 GHz becomes testable) or reports the rejection reason, which is then
recorded verbatim. Neither outcome is claimed until it is observed on the device.

Channel planning follows from the CN rules in that database, which is why the
5 GHz skeleton targets `channel=36` with `vht_oper_chwidth=1` (80 MHz):
CN allows 5150-5250 MHz at 23 dBm with no DFS, allows 5250-5350 MHz only with DFS,
does not allow 5470-5725 MHz at all, and allows 5725-5850 MHz. A 160 MHz channel
would have to span the DFS range, so 80 MHz below 5250 MHz is the only DFS-free
wide channel available for a first AP test.

### E8. 802.11be and MLO (verified from source, matrix-level unverified)

`mt7996` sets `WIPHY_FLAG_SUPPORTS_MLO` and advertises EHT capabilities. In the
night kernel, mac80211's MLO plumbing (the MLO wiphy flag, `NL80211_ATTR_MLD_ADDR`
and `req.ap_mld_addr`) is the station-side path; there is no AP-MLD interface
creation path for an access point, and mt7996 has no AP-MLO code. The vendor
hostapd's MLO support depends on MTK vendor driver events that source mt76 never
emits. Conclusion: EHT PHY features are plausible on this driver, **AP multi-link
(MLO) is not available on the source path**, and claiming it would require the
vendor WiFi exception.

### E9. Boot-log evidence: this board is MT7992 var type 23 (observed)

The first boot of the night rootfs ran S20wifi unmodified. cfg80211, mac80211,
mt76 and mt76-connac-lib loaded, and mt7996e probed `0001:01:00.0` and asked for

```
mediatek/mt7996/mt7992_rom_patch_23.bin
```

which does not exist in the image. `request_firmware()` then fell back to the
userspace helper, waited out the 60 s timeout, and the probe failed with -110
(ETIMEDOUT).

Two facts follow. First, `var.type` is `MT7992_VAR_TYPE_23` (the
`MT_PAD_GPIO_ADIE_SINGLE` strap is set), so the driver will ask for the whole
`_23` name family - `mt7992_rom_patch_23.bin`, `mt7992_wm_23.bin`,
`mt7992_wa_23.bin`, `mt7992_dsp_23.bin` - and for the eeprom default
`mt7992_eeprom_23.bin`, or `mt7992_eeprom_23_2i5i.bin` when `var.fem` turns out
to be internal. Second, a missing blob is not a fast failure: it costs a 60 s boot
delay, which is worth a guard (E11).

### E10. Official linux-firmware set becomes the primary mapping (verified layout)

The stock RP0103 blobs are dated 2024-11-15 and have no var-type-23 variant at
all, so the `_23` family has to come from upstream. The official
linux-firmware set (13 files, staged under `firmware/mediatek/mt7996/`) is now
primary; the stock blobs stay under `stock-fallback/`, deliberately outside the
driver search path.

| name | bytes | sha256 |
|---|---:|---|
| mt7992_rom_patch_23.bin | 20,896 | `1577fb68e31bb6535ec7d5757fa07d0df5aa0c0024f6fa9d2da1423b3ca73248` |
| mt7992_wm_23.bin | 1,704,688 | `74dc06194134a79e30d8ebd1d1fbe0a62f1deabda9efa592a4a0d32743811381` |
| mt7992_wa_23.bin | 517,552 | `667a345e351d1a3c3d0d34989794aa8c615e478dc6b785a1fe5f9aee1f587c20` |
| mt7992_dsp_23.bin | 63,568 | `43f2db9152dd9aaeb9c27848215445ee8a48978fb2d2f15b13a3af5ecb77e631` |
| mt7992_eeprom_23.bin | 7,680 | `ccc92839a805320e5f3708dcd9559bbfe5f741b4e8628f384e9f500aaf372275` |
| mt7992_eeprom_23_2i5i.bin | 7,680 | `f88ad725f82aa54269eba65f8e10b7eb9d652a3da46edde53c6a48f3960c7376` |
| mt7992_rom_patch.bin | 20,896 | `836ab41cb5c7266fc60e16c5312c9726a1bf3ab8e1cbd50fb8a8d340236b0e29` |
| mt7992_wm.bin | 1,745,440 | `8df1e82b58a64df7c693af01849a1a961f9f8a34cd3273512b771c00b8f9293f` |
| mt7992_wa.bin | 517,552 | `5c982d6c7f7346096d165374ce70c21beb2fc1a7d97d7ae1b837dfbe887c3f78` |
| mt7992_dsp.bin | 63,568 | `1a90a88c0da90dc8e4259472b91cb0e1cb37ba131652da0530c8af6fe7b1e540` |
| mt7992_eeprom.bin | 7,680 | `9dde8b84b9c2308d264a2aee5a1a87fe6549884226c4e44047bdb48d0a2257f3` |
| mt7992_eeprom_2i5i.bin | 7,680 | `454ce57758188e1aab934863d0a67a64b66ac88c509c41c1283f2d226fb2fd48` |
| mt7992_eeprom_2i5e.bin | 7,680 | `898439862ecc00a00a0896d7327f319e425e04e466937434728966b2d68c22a8` |

Container check on the `_23` set: the rom patch parses as `struct
mt7996_patch_hdr` (platform `ALPS`, build 2026-03-10, one INFO section at
offset 160, length 20,736, address `0x900000`), and WM/WA/DSP parse as
`struct mt7996_fw_trailer` with 8, 3 and 2 regions respectively - the same shape
as the stock blobs, so the driver's readers accept them.

Prediction table for the eeprom choice, computed from the PA/LNA bytes at
`MT_EE_WIFI_CONF + 6/7` that `mt7996_eeprom_variant_valid()` reads:

| file | FEM bytes | matches `var.fem` |
|---|---|---|
| mt7992_eeprom_23.bin | 3,3 | external |
| mt7992_eeprom_23_2i5i.bin | 0,0 | internal |
| mt7992_eeprom_2i5e.bin | 0,3 | mixed |

So a `var.type=23` board with an internal FEM is served
`mt7992_eeprom_23_2i5i.bin` (which matches), an external FEM is served
`mt7992_eeprom_23.bin` (which matches), and a *mixed* FEM would be served
`mt7992_eeprom_23.bin` whose 3,3 bytes do not match - that is the one case where
the driver would overwrite efuse data, and it is a stop condition, not a retry.

### E11. Proposed S20wifi guard against the 60 s firmware timeout (not applied)

The boot log in E9 shows the cost: 60 s of boot dead time whenever the MT7992
firmware is not staged. The proposal (diff kept outside git, sent to the Lead
for image v2) wraps the mt7996e load in a presence check on the rom-patch blob:

```diff
-    load kernel/drivers/net/wireless/mediatek/mt76/mt7996/mt7996e.ko
+    fw_root=$(cat /sys/module/firmware_class/parameters/path 2>/dev/null || echo /lib/firmware)
+    if [ -f "$fw_root/mediatek/mt7996/mt7992_rom_patch_23.bin" ] ||
+       [ -f /lib/firmware/mediatek/mt7996/mt7992_rom_patch_23.bin ]; then
+        load kernel/drivers/net/wireless/mediatek/mt76/mt7996/mt7996e.ko
+    else
+        log "wifi: mt7996e skipped: no mt7992_rom_patch_23.bin under $fw_root or /lib/firmware"
+    fi
```

It keeps the rest of the script untouched and degrades the missing-firmware case
from "60 s delay plus a failed probe" to "one log line". It is a boot-time
workaround, not a fix; the fix is the firmware staging itself.

### E12. Device probe result: firmware fixed, wiphy registration blocked (observed)

First full probe on rootfs v1 (2026-11-09 01:31 local, kernel 6.18.44-v5, no
reboot). Firmware now loads - the filename blocker from E9 is gone:

```
[  812.262391] mt7996e 0001:01:00.0: HW/SW Version: 0x8a108a10, Build Time: 20260310125531a
[  812.282544] mt7996e 0001:01:00.0: WM Firmware Version: ____000000, Build Time: 20260310125612
[  812.316313] mt7996e 0001:01:00.0: DSP Firmware Version: ____000000, Build Time: 20260310125457
[  812.325048] mt7996e 0001:01:00.0: WA Firmware Version: ____000000, Build Time: 20260310125526
[  812.536317] mt7996e 0001:01:00.0: eeprom load fail, use default bin
[  812.537860] mt7996e 0001:01:00.0: registering led 'mt76-phy0'
[  812.539917] WARNING: CPU: 0 PID: 1888 at wiphy_verify_iface_combinations+0xd4/0x138 [cfg80211]
[  812.546758] lr : wiphy_register+0x244/0x7a0 [cfg80211]
[  812.575538] mt7996e 0001:01:00.0: probe with driver mt7996e failed with error -22
```

The probe took 440 ms instead of 61.4 s, all ten `mt7992_*` names were found, and
`/sys/class/ieee80211` stayed absent (`phy_count=0`). The probe script's own
`eeprom_override=yes` stop condition fired, so no hostapd and no AP were
attempted.

**Calibration caution.** `mt7996_eeprom_check_or_use_default()` copies the
default blob over the efuse image and sets `flash_mode = true` when it takes that
branch, and the branch was taken once on real hardware. No efuse write was
performed by V5 (the chip's flash is only read through the MCU), but the driver
has been running with file calibration since that moment. Treat the board's
calibration state as *possibly modified* and require a vendor-side check
(vendor stack boot or factory tool efuse readback) before the next attempt. Do not
boot the vendor WiFi stack casually to "see if it still works" without recording
that readback.

#### Root-cause matrix

| Hypothesis | Evidence for | Evidence against | Weight |
|---|---|---|---|
| Efuse unprovisioned or too sparse on this board (`free_block_num >= 59`, or the LE16 chip-id check on efuse data fails) | the driver took the default-bin branch on the first probe; no efuse readback exists to compare | none yet - needs a vendor-side efuse dump | most likely for the "use default bin" line |
| EEPROM variant mismatch (file FEM `3,3` vs chip FEM) | the same message is emitted when `mt7996_eeprom_variant_valid()` rejects the file | the driver asked for `mt7992_eeprom_23.bin`, i.e. it detected a non-internal FEM; E10 predicts external -> `3,3` should match | possible, but the message alone cannot separate it from the row above |
| cfg80211 rejects the driver's interface-combination table | the WARN is at `wiphy_verify_iface_combinations+0xd4`, and the call chain is `mt7996_register_device -> mt76_register_device -> ieee80211_register_hw -> wiphy_register` | none - this one is decidable from source | **proven, and independent of the eeprom** |

Disassembly of `cfg80211.ko` (aarch64, symbol size 0x138) puts the WARN at
symbol+0xd4 at a `brk #0x800` reached only when a combination's `types` include
`BIT(NL80211_IFTYPE_ADHOC)` **and** `beacon_int_min_gcd` is non-zero - the check
"an IBSS interface cannot coexist with a fixed beacon-interval contract".

`mt7996/init.c` sets both: `if_limits_global` advertises
`STATION | ADHOC | AP`, and `if_comb_global_7992` sets `beacon_int_min_gcd = 100`.
So `wiphy_register` returns -EINVAL for the *combined radio* table no matter what
the calibration says. The per-radio table (`if_comb`) is consistent and is
verified first, which is why the WARN fires on the global pass.

Consequence for interpretation: **the -22 is a driver-table inconsistency, not
proof that the eeprom is wrong.** Two separate problems were observed in one run,
and only the first one (eeprom default) is a calibration question.

#### Decision (P4.2 / P4.7 stay open)

No further EEPROM or variant permutations tonight: the efuse-override branch
already fired once and the risk of pushing another default blob at a possibly
uncalibrated board is not worth an unverified gain. The capability matrix below
therefore records **no phy and no AP**, and nothing in this document claims a
working radio.

Next-window options, Lead decision required:

- **(a) Vendor EEPROM provisioning investigation** - read back what the vendor
  stack sees (efuse dump, calibration presence, EEPROM selection), which settles
  the first two matrix rows. Needs the vendor WiFi stack or the factory tool, i.e.
  an R1-scoped activity, and must be read-only on the efuse.
- **(b) Vendor WiFi as the one R1 exception** - per ADR-0004, a Lead-signed
  bundle; M6 must then state that WiFi is not source-controlled.
- **(c) Stop WiFi for V5** - honest and cheap; the product loses AP capability
  but nothing else is blocked.
- Optional cheap experiment inside (a), if the Lead wants one more probe: the
  interface-combination table can be corrected (drop `BIT(NL80211_IFTYPE_ADHOC)`
  from `if_limits_global`, or clear `beacon_int_min_gcd`) so that registration
  reflects only the eeprom question. That is a kernel-source change, not a
  device write, and it would make the next probe conclusive instead of mixed.

#### Correction: the regulatory verdict in that run was a false positive

The probe script printed `regdb=rejected`, but that was my script reading the
whole kernel ring buffer: the "failed to load regulatory.db" line it matched is
from boot (`[   64.500253]`, before `/data/v5/firmware` existed, so -ENOENT).
In the actual probe window cfg80211 only printed
`Loading compiled-in X.509 certificates for regulatory database` with no
regulatory error. The real status is **unknown**, not rejected. The script is
fixed to baseline the ring-buffer length before loading and to evaluate only the
lines the run itself produces, so the next probe reports it honestly.

### E13. Host-only iface-table correction (analysis, not applied)

E12 separated two failures. The `-22` at `wiphy_register()` is a kernel-table
inconsistency independent of EEPROM calibration: cfg80211 warns when an iface
limit advertises `NL80211_IFTYPE_ADHOC` and the same combination sets
`beacon_int_min_gcd`. In `drivers/net/wireless/mediatek/mt76/mt7996/init.c`
the shared `if_limits_global` includes ADHOC while `if_comb_global`,
`if_comb_global_7992` and `if_comb_radar` all set `beacon_int_min_gcd = 100`.
V5 does not need IBSS/Ad-hoc, so the minimal correction is to drop the ADHOC
bit from `if_limits_global.types` (AP, STA and MESH_POINT remain).

The patch is at `_local/work/p4-wifi/proposals/iface-table-fix.patch` and was
verified with `patch --dry-run -p1` against the pinned 6.18.44 lab tree
(hunk succeeded, fuzz 1). It is **HOST-ONLY**: not built, not signed, not flown,
not applied to any tracked source. Its purpose is to make the next probe
measure only the EEPROM question instead of two failures at once.

Hard precondition unchanged: the E12 run took the `eeprom load fail, use
default bin` branch, so calibration may have entered `flash_mode`. A vendor
efuse readback is required before any further on-device WiFi attempt; this
patch does not program efuse and does not authorise a retry by itself.

Build/flash plan for a future attended window: apply the patch to a disposable
kernel source copy, rebuild `Image`/DTB/modules with `kernel_build.sh`, strip
debug info as in the Plan B image, reassemble + MTK-sign a p25 boot image via
`bootimg.py` and the p1-dsa signing recipe, then use the p25 flash gate in
[dsa-an8855.md](dsa-an8855.md) (p25 only, p26/p39 untouched, four-fold gate
before any TRY_A change).

## Capability matrix

State after the first hardware probe (E12): **no phy, no AP**. Every row that
needs a running driver is therefore unverified; nothing was measured on air.

"Available" means the source path can do it once the probe succeeds. "Blocked"
means a known kernel or firmware limit that a config change alone cannot lift.
"Unverified" means nothing on the host decides it and the device run must.

| Capability | Verdict | Basis |
|---|---|---|
| 2.4 GHz AP (ch 1-11) | **on air** | source-built `hostapd` 2.12 beaconing WPA2 11ax on ch6, confirmed by an external receiver (E14); no client has associated yet |
| 5 GHz AP | **on air** | signed regdb loads, `iw reg set CN` applies, and the AP beacons on ch36 at 80 MHz with WPA2 and with WPA3-SAE (E14); no client has associated yet |
| 160 MHz on 5 GHz | unverified, DFS-bound | a 160 MHz channel on 5 GHz spans 5170-5330 MHz, which in the CN regulatory domain includes the DFS range 5250-5350; without CAC it is not reachable, so the DFS-free target is 80 MHz on ch 36-48 |
| WPA2-PSK | **advertised** | beacon carries RSN/WPA2-CCMP and an external receiver reports WPA2-Personal; the 4-way handshake is still untested |
| WPA3-SAE | **advertised** | `wpa_key_mgmt=SAE` + `ieee80211w=2` starts and an external receiver reports WPA3-Personal; SAE authentication is still untested |
| 802.11ax (HE) | **on air** | the beacon carries HE capabilities and an external receiver classifies both BSS as 802.11ax (E14) |
| 802.11be (EHT), single link | **on air** | `ieee80211be=1` starts and an external receiver reports the BSS as 802.11be on ch36 at 80 MHz (E14) |
| AP MLO / multi-link | blocked | no AP-MLD path in mac80211 6.18, and vendor hostapd MLO needs MTK vendor events (E8) |
| 6 GHz band | unavailable | MT7992 is a 2.4/5 GHz part; no 6 GHz radio enumerated |
| DFS / CAC | unverified | with the signed regdb the DFS ranges become usable in principle; whether mt76 does CAC on this hardware has not been observed |
| Guest BSS isolation | measured from one station | the guest BSS ships as `ap-guest` - a second 2.4 GHz BSS from its own hostapd process with its own secret, bridged to `br-guest` - and the 2026-11-17 drill put a phone on `V5-WiFi-Guest` where it took 192.168.10.199 from the guest pool while `http://192.168.9.1` did not open ([ADR-0022](../adr/0022-guest-plane.md), [runbook](../runbooks/guest-isolation-drill.md)). Two stations on the air at once are still unverified; since 2026-11-26 they have a different thing to prove - `ap_isolate` is gone and two guests must reach each other (ADR-0022, amended) |
| 20 clients over 24 h | not attempted | P4.5 work, needs an AP first |
| Throughput vs stock baseline | not attempted | P4.5 work, needs an AP first |

## Failure decision record

The probe has exactly three outcomes; anything else is stop and report.

1. **Probe succeeds** (PHY appears, all four blobs load, no eeprom override):
   record dmesg, the iw phy and iw dev dumps and `iw reg get`; then 2.4 GHz AP, then
   the association, DHCP and ping test; then stop before any 24 h or throughput
   claim. Move on to P4.3 with the mapped firmware set.
2. **Probe fails on firmware** (`-ENOENT`, `Invalid firmware`, `Failed to send
   patch`, MCU timeout, or `eeprom load fail, use default bin`): do not continue
   to hostapd. Retry once with the alternate mapping if, and only if, the failure
   names a missing `_23` variant or a missing eeprom candidate that the driver's
   own dmesg line identifies. If the retry fails the same way, stop and report the
   exact dmesg line, the blob used and its sha256. **The vendor WiFi exception is
   not taken here**: ADR-0004 requires a Lead-signed R1 bundle, and that is a
   decision, not a fallback.

   *State: this branch has been exercised once.* The first boot failed on
   `mt7992_rom_patch_23.bin` (E9); the retry is the upstream `_23` set from E10,
   which is staged and waiting for the next device window. A second identical
   failure on the upstream set is a stop, not another retry.
3. **Probe succeeds but no AP can start** (`could not set channel`, `-EREGDOMAIN`,
   or hostapd exits on a missing kernel feature): classify it as a regulatory or
   kernel-feature limit, keep the driver loaded, and hand the Lead the choice
   between a signed regdb in the image, a kernel config change, or the vendor
   exception. Do not silently downgrade the band plan.

Stop conditions that override all of the above: any dmesg line indicating the
efuse was replaced by a default eeprom; any write outside `/data/v5`; any need to
touch p25, p26 or p1, bootctrl or the bootloader; any request for a reboot outside
a device-ops window.

## Proposed device command sequence

**Executed once (E12) and now paused**: steps 1-4 ran, step 4 hit the eeprom
override and the probe STOP condition, so steps 5-7 never ran. The sequence is
kept because the next window reuses it verbatim once the Lead picks an option
from the E12 decision list.

Only through `_local/tools/devctl.py`, in this order, capturing output at each
step:

1. Unpack the stage tarball under `/data/v5/stage` and run
   `sh /data/v5/stage/install.sh /data/v5`. It writes only inside `/data/v5`.
2. Place the passphrase out of band at `/data/v5/secrets/wifi_psk` (mode 0600).
   It is never typed on a command line that reaches the serial log.
3. Put the signed regulatory database in place first:
   `install.sh` already copies `regulatory.db` and `regulatory.db.p7s` into
   `/data/v5/firmware/`, and `wifi-probe.sh` sets
   `/sys/module/firmware_class/parameters/path` **before** it insmods cfg80211,
   which is the only point where cfg80211 reads the database.
4. Run `sh /data/v5/stage/bin/wifi-probe.sh`. It loads the five modules in
   dependency order, stops at the first failure, and dumps the PCI ids,
   `/sys/class/ieee80211`, the net devices, the regulatory-database dmesg line and
   the firmware and eeprom dmesg lines.
5. Capture `iw dev`, `iw phy` and `iw reg get`; then start the 2.4 GHz AP with
   `V5_WIFI_IFACE=<iface> sh /data/v5/stage/bin/wifi-ap.sh up 2g`, then check the
   beacon from the PC with `netsh wlan show networks`.
6. Stop the AP with `... wifi-ap.sh down 2g`, then attempt 5 GHz on an unused
   channel: either it starts (record the beacon and `iw reg get`) or the refusal
   is captured verbatim.
7. Unload the stack only after both APs are down, and restore the PC WLAN
   adapter.

## Open items

- **P4.2 and P4.7 are open.** The probe reached the driver and stopped at wiphy
  registration: eeprom default-bin override (calibration question) plus a proven
  cfg80211 interface-combination rejection (driver table question), see E12.
- Next-window options awaiting a Lead decision: (a) vendor EEPROM provisioning
  investigation, (b) vendor-WiFi R1 exception with signature, (c) stop WiFi; plus
  the kernel-table correction is now analysed and dry-run verified as a host-only patch (E13), but still needs a kernel rebuild, signing and an attended p25 flash gate.
- Source-built hostapd (P4.3): no source tree staged on this host.
- Signed `regulatory.db` plus `regulatory.db.p7s`: staged in the probe firmware
  path; still needs an image-level home before any 5 GHz claim survives a reboot.
- S20wifi firmware guard (E11): proposed, not applied; Lead owns the image change.
- Whether the official 2026-03-10 blobs match the MCU ABI of this mt76 snapshot;
  the stock-blob ABI question is now moot for the primary path but still decides
  whether the `stock-fallback/` set is worth trying.
- Whether `var.fem` is internal or external - it decides which `_23` eeprom the
  driver asks for, and a mixed FEM is the one case that risks an efuse overwrite.

## E14. Source-built module and source-built hostapd on hardware (2026-11-10)

Status: the driver and the AP control plane now work on real hardware; **no
frame reaches the air**, so the capability matrix is unchanged. Evidence:
(local workstation capture).

### What changed

- The tracked E13 correction was built into `mt7996e.ko` from the pinned
  6.18.44 source. The build `.config` is byte-identical to the device
  `/proc/config.gz` (6083 lines, empty diff), the module carries
  `vermagic=6.18.44-v5 SMP mod_unload aarch64`, and it loads on the alpha.8
  kernel **without a reboot, a kernel rebuild or a p25 write** - in this tree
  the defect is entirely inside the module.
- `wiphy_register()` now succeeds: `phy0` appears, `wlan0` is created, and the
  E12 `-EINVAL` is gone. The E13 patch is validated on hardware, not only on
  paper.
- `hostapd` 2.12 was built from the `sources.lock` pin (sha256
  `f4350256...` verified) against libnl 3.7.0 and OpenSSL 3.0.16 with the
  aarch64 musl toolchain: static-pie, 5,248,752 B. The AP control plane reaches
  `AP-ENABLED` on 2.4 GHz (ch6) and 5 GHz (ch36) and the interface is
  correctly `type AP` on the requested channel.
- The signed regulatory database loads when
  `/sys/module/firmware_class/parameters/path` is set **before** cfg80211
  init: `iw reg set CN` is accepted and yields the CN rules
  (5150-5250 @ 23 dBm, 5250-5350 DFS, 5725-5850 @ 33 dBm). Boot-time cfg80211
  still keeps the world regdomain because the path is not set in the image.

### The AP is on air, and the first verification method was wrong

A radiotap frame counter on a monitor vif showed neighbour beacons but never
one from our BSSID, on both bands, with both firmware sets. That looked like a
firmware beacon-offload failure, and the driver agreed: an instrumented module
reported success for every MCU call in the AP start path, including the
8-byte response payloads `02 00 00 00 00 00 00 00` (status 0).

The conclusion was wrong, and the method was the reason. **mt76 does not
deliver the device's own transmissions back to a monitor vif on the same
phy**, so a local capture can never show our own beacons. Only an independent
receiver can.

An external receiver settles it. Forcing a real scan through the Windows
`WlanScan` API (an idle adapter only refreshes its list on its own schedule,
which is why plain `netsh wlan show networks` kept showing one SSID while the
air had eleven) then reading the list gives:

| BSS | Authentication | Radio | Band | Channel | Width |
|---|---|---|---|---|---|
| `V5-WiFi-2G` | WPA2-Personal, CCMP | 802.11ax | 2.4 GHz | 6 | 20 MHz |
| `V5-WiFi-5G` | WPA2-Personal, CCMP | 802.11ax | 5 GHz | 36 | 80 MHz |
| `V5-WiFi-5G` (WPA3 profile) | WPA3-Personal, CCMP | 802.11ax | 5 GHz | 36 | 80 MHz |

All three report the same BSSID under the MediaTek OUI `00:0c:43:xx:xx:xx` and 97-100% signal from a host about
a metre away. So the source-built path beacons on both bands, in HE, with
WPA2 and with WPA3-SAE, and the MCU offload works.

A client has completed the whole path. hostapd's debug trace shows the 4-way
handshake finishing (`EAPOL-4WAY-HS-COMPLETED`, `AP-STA-CONNECTED`) and
dnsmasq 2.93, built from the `sources.lock` pin, answers with
`DHCPACK(wlan0) 192.168.99.45 ... MRO-W00`. So beacon, association, WPA2 and
DHCP are all verified on hardware with the source-built stack; the first
"cannot connect" report was a missing DHCP server, not a radio failure.

EHT works too: with `ieee80211be=1` (and `eht_oper_chwidth=1`,
`eht_oper_centr_freq_seg0_idx=42`) hostapd starts the 5 GHz BSS and the
external receiver reports its radio type as **802.11be**. That is EHT
single-link; AP multi-link (MLO) remains unavailable on the source path.

### What the 80 MHz refusal was

`vht_oper_chwidth=1` alone was rejected with "80/80+80 MHz: no second channel
offset" from `hostapd_common_add_bss_config()`: hostapd requires a secondary
channel offset for an 80 MHz BSS. Adding `ht_capab=[HT40+]` to the 5 GHz
skeleton fixes it, and the AP then reports `width: 80 MHz, center1: 5210 MHz`.

### Configuration findings

- `vht_oper_chwidth=1` (80 MHz) on ch36 is rejected by hostapd 2.12 with
  "80/80+80 MHz: no second channel offset"; 20 MHz starts. The 5 GHz skeleton
  needs a channel-width review before 80 MHz is retried.
- The earlier vendor `hostapd` cannot start an AP here at all: START_AP is
  rejected with `-ERANGE` from netlink attribute policy validation
  (`Attribute failed policy validation`, `Beacon set failed: -34`), for both
  the 11ax and the 11g-only configuration. It is a dead end for AP work.
- alpha.8 ships no `S20wifi`, so nothing autoloads the stack; the five modules
  are loaded by hand from `/data/v5/modules`.
- `wifi-probe.sh` matched `/proc/modules` by file name and therefore
  re-insmodded `mt76-connac-lib.ko` (kernel name `mt76_connac_lib`) until the
  name translation was added.

## E15. The EEPROM the radio runs, read back (2026-12-03)

Checklist row 36 stayed `partial` on one sentence: a variant-correct efuse
readback is unproven. The boot log of `5.0.0-alpha.43.dev.4` shows why that
matters - `mt7996e 0001:01:00.0: eeprom load fail, use default bin` at every
probe - and nothing said what the line had replaced. Three readings, the
first two under the device lock with debugfs mounted for the length of the
read (evidence (local workstation capture)):

1. **What the driver loaded** (`eeprom-read.txt`). mt76 keeps the EEPROM it
   settled on at `/sys/kernel/debug/ieee80211/phy0/mt76/eeprom`, 7,680
   bytes. It is byte-identical to the image's `mt7992_eeprom_23.bin`
   (sha256 `ccc92839...`): the var-type-23 bin with an external FEM - the
   PA/LNA bytes at 0x196 and 0x197 read `8b 2b`, bits 1:0 of each are 3 -
   device id 0x7992, two streams on band 0 and three on band 1. So the
   radio runs a per-variant default, not per-board data. The MAC at offset 4
   differs from every address the interfaces use (compared on the device,
   never printed): V5 assigns its own.
2. **The two inputs of the variant** (`eeprom-read-2.txt`). `MT_PAD_GPIO`
   reads `0x000bdc00`: bit 15, `ADIE_SINGLE`, is 1, so `var.type` is 23 -
   the `_23` firmware set the driver asks for. The A/D chip answers through
   the MCU at `0x0f00002c`: id 0x7976, revision 0x8a20. Upstream's 7976C
   test names revisions 0x8a10, 0x8b00 and 0x8c10, and 0x8a20 is not among
   them, so the decision fell to the efuse byte at 0x470 - and to
   "external" when that did not say 0x0c. That is how the external-FEM bin
   was chosen.
3. **What the efuse itself holds is the part no reading gave.** Whether it
   is provisioned at all (the driver's own test is "59 or more free
   blocks"), and what its PA/LNA bytes and its 0x470 say: the driver
   answered none of it - one warning, then the default bin over the data.
   The vendor stack keeps its calibration in a file
   (`EfuseBufferMode=1`, the static notes of 2026-11-09), which is
   consistent with an efuse that holds nothing per-board; that is an
   inference, not a reading.

So the driver says it now ([patches/wifi/0001]
(../../patches/wifi/0001-mt76-mt7996-eeprom-source-log.patch), applied to
the module copy by `wifi_module_build.py` and in no kernel Image): two
`dev_info` lines at every probe, one from the EEPROM load naming the source,
the reason, `var.type`, `var.fem`, the device id, the first `WIFI_CONF`
byte and the free efuse blocks, and one from the variant code naming the
strap, the A/D id and revision and the byte at 0x470. The MAC is never
printed. One behaviour change rides along: that byte was read from an
uninitialised buffer when the read answered `-EINVAL`; it is zeroed first.

4. **What the driver then said** (`dev5-verify-1.txt`, `5.0.0-alpha.43.dev.5`
   on slot B, 23.2 s into the boot):

   ```
   mt7996e 0001:01:00.0: variant: type 1 (strap 0x000bdc00), adie[0] 0x7976 rev 0x8a20, efuse 0x470 read 0 byte 0x00: fem ext
   mt7996e 0001:01:00.0: eeprom: mediatek/mt7996/mt7992_eeprom_23.bin, replaced: efuse unreadable or not this device (var.type 1, var.fem ext, devid 0x0000, wifi conf 00, free blocks 23)
   ```

   - `type 1` is `MT7992_VAR_TYPE_23`, the enum's second value - the same 23
     that names the `_23` files.
   - **The efuse gave the driver no EEPROM image.** `mt7996_eeprom_load()`
     did not take the "too sparse" exit: the MCU counts 23 free blocks, and
     that exit needs 59 or more. It read block 0 and found no device id, so
     the buffer stayed at `0x0000` and the load was replaced. The efuse is
     not empty by the driver's own test, and its first block is not the
     start of a calibration - or the MCU answered `valid = 0`, which prints
     the same; this line cannot tell the two apart.
   - The byte at 0x470 reads 0, so `var.fem` is `ext` and the bin is the
     external-FEM one for the 23 type: the file of reading 1, chosen for the
     reasons reading 2 gave.
   - So the radio runs `mt7992_eeprom_23.bin` in flash mode at every boot,
     and will until something writes a calibration into the efuse, which
     nothing in V5 does. E4's caution - that the default bin replaces a
     factory calibration - has nothing readable to replace on this board.

Two facts about the module set came with the image. The three mt76 modules
are the kernel's own in-tree build now (`wifi_module_build.py`: `make
modules` on a copy of the tree and its build directory): `mt76.ko` and
`mt76-connac-lib.ko` are byte-identical to the 2026-11-25 set except the
20-byte GNU build-id, and `mt7996e.ko` grew from 239,648 to 242,048 bytes
with the two lines. Any `M=` build leaves out `MODULE_INFO(intree, "Y")`
(`modpost.c`: `if (!external_module)`), so the overlay comment's old `M=`
recipe never described the shipped set. And the kernel's taint on dev.5 is
4096, `O`, from one module: `mt6361-pwrkey.ko`
([ADR-0044](../adr/0044-power-key.md)), which is built out of the tree by
design; the five WiFi modules and the three SPMI controllers carry
`intree=Y` (`dev5-verify-2.txt`).

What remains is the Lead's call on row 36, whose target reads
"variant-correct efuse". One more image would turn "the first block is not
a calibration" into a map of the efuse: a line listing which blocks answer
`valid` (block numbers only, no content - a block can hold a MAC), the
block-0 read's return code, and the two PA/LNA bytes that the present line
does not print.

## E16. Per-board factory EEPROM from `fh_data` (2026-12-07)

Read-only inspection of the device's stock partitions resolved where per-board
calibration lives when the chip's efuse holds no image (E15): **`/fhdata/wlan/e2p`**
on `mmcblk0p44` (`fh_data`, 7,680 B, file date 2025-06-14, sha256
`133a71806981e6a0ca4efd0cf28d63ee51b7e4877d054986be2c87b51ab0daa0`), written at
factory provisioning by stock `fhrom/fhshell/customer.sh` from `/etc/e2p`:

- **Identity & variant match:** `chip_id = 0x7992`, `WIFI_CONF` `0x196/0x197 = 8b 8b`
  (low 2 bits `3,3` = external FEM, matching `var.type 1, var.fem ext`).
- **Comparison against stock and built-in blobs (excluding MAC `0x04..0x09`):**
  differs from stock `/etc/e2p` (`fe689c6d...`) by **45 bytes** of per-unit RF
  trim (`0x44c/0x44e/0x450`, `0xb91/0xb95/0xb99/0xba8/0xbaa`, `0x126f`,
  `0x131f-0x1324`, `0x132b-0x1348`), and from the generic upstream
  `mt7992_eeprom_23.bin` (`ccc92839...`) by **319 bytes**. Two other blobs on
  the unit were ruled out: `/mnt/vendor/nvcfg/e2p` (`82290f26...`, `chip_id=0x7990`,
  `2b 0b`) and `/fhdata/wireless/mediatek/e2p` (966,656 B `MT7991_BE5040_iPAiLNA`).
- **Implementation:** `rootfs/usr/sbin/v5wifi-eeprom.sh` (hooked by
  `v5wifi-bringup.sh` right before `modprobe mt7996e`) locates `fh_data`, mounts
  it strictly `-t ext4 -o ro,noload`, validates `7680` B, `chip_id=0x7992`, and
  external-FEM `0x196/0x197` low-2-bit flags `3,3`, copies `/wlan/e2p` to
  `/run/v5/firmware/mediatek/mt7996/mt7992_eeprom_23.bin`, sets
  `/sys/module/firmware_class/parameters/path`, unmounts `fh_data` immediately,
  and never logs MAC offsets. Any refusal cleans up and falls back to built-in
  `/lib/firmware/mediatek/mt7996/mt7992_eeprom_23.bin`.
- **A/B verification (`5.0.0-alpha.47.dev.3` Slot A -> `5.0.0-alpha.48.dev.1` Slot B, `ae7a725`):**
  1. Baseline A (`phy0/mt76/eeprom` = `ccc92839...`): `ap-mld0` UP (`V5-WiFi`,
     2.4G ch 6 / 5G ch 36 MLO), PC (`RZ616`) BSSID scan `99%` / `100%`,
     `health: overall ok`.
  2. Candidate B on fresh Slot B boot (`phy0/mt76/eeprom` = `133a7180...`,
     byte-identical to `/fhdata/wlan/e2p`, `fh_data` unmounted): `dmesg` shows 0
     `BUG`/`WARNING`/`Oops`, `ap-mld0` UP (`wifi.mlo=1`, `wifi.ap=ok`), PC
     (`RZ616`) BSSID scan **`93%` / `100%`** (802.11be MLO colocated links
     intact), `health: overall ok` (`51 ok / 0 degraded / 0 down / 3 unknown`).
     Evidence: (local workstation capture).
- Row 36 closes `done` on this Lead-selected B1 verification.
