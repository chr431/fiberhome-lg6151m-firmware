# The radio went silent at 18:12: p25 and p26 drifted apart

## Conclusion

Between `dev.6` and `dev.7` the **boot image (p25) was rebuilt while the WiFi
module set in the rootfs (p26) was not**, and from that boot on the radio never
registered: `mt7996e` probe died at its first MCU command with
`Failed to get patch semaphore` (`-E11`), `/sys/class/ieee80211` stayed empty,
`S35lan` waited 20 s for `wlan0`, gave up and left the AP down. No PHY means no
beacons - the AP was not misconfigured, it had no radio.

The two halves are the same kernel: `CONFIG_MODVERSIONS` is **off**, so a
module compiled against one build of the tree loads silently against another
and misbehaves at the first structure it touches. The Image in p25 was built
from the QoS tree (`boot-g17`, kernel `#32`); the five WiFi modules in p26
came from the previous build (sizes differ by a few hundred bytes, e.g.
`cfg80211.ko` 1,437,320 vs 1,436,856 - close enough to look identical, far
enough for a struct field to move).

The proof is an experiment, not a guess: the **same driver sources rebuilt from
the tree that built the running Image** pass the handshake on the same board -
WM/DSP/WA firmware load, `phy0` registers - and the frozen p26 modules fail
identically on a warm reboot *and* after a mains power cycle.

## How the timeline was pinned

`/data/v5/logs/boot.log.1` holds thirteen boot verdicts. The first seven end
`wifi: wlan0 present after 0s`; from the eighth they end
`wifi: FAIL wlan0 did not appear after 20s`. Pairing each verdict with the
first timestamped line after it gives the wall clock of that boot:

| boot | verdict | wall clock (UTC) |
|---|---|---|
| 5 | ok | 02:54 |
| 6 | ok | 04:57 |
| 7 | ok | 05:03 |
| 8 | **FAIL** | 10:12 |
| 9-13 | FAIL | 10:26 - 11:16 |

`dev.7`'s update chain wrote p25 at **10:09** (`v5update`, 18:09 local). The
first failing boot is the first boot on that image. Nothing else changed: the
five modules are byte-identical in `alpha.34`, `dev.1`, `dev.6`, `dev.12` and
`dev.18`, and the two kernels' configs differ by four symbols
(`NET_SCH_INGRESS`, `NET_CLS_MATCHALL`, `IFB`, `NET_REDIRECT`; 12 lines in
total).

## What was ruled out

| Hypothesis | Test | Result |
|---|---|---|
| PCIe link or power | `/sys/bus/pci/devices/0001:01:00.0/*` | Gen3 x2, D0, config readable, BAR0 16 MB - link is fine |
| Stuck chip state cleared by power | `power_socket.py cycle` | still fails on the cold boot - not a latch |
| Register poisoned by an RMW | read `MT_WF_SUBSYS_RST` (0x70028600) through the BAR0 remap | `0x00010340`, bit0 clear - WFSYS not held in reset |
| Function-level reset | `echo 1 > .../reset` then rebind | `reset via flr` succeeds, probe still `-E11` |
| Firmware missing or wrong | nothing is requested yet | the failure is *before* `request_firmware` |
| Rootfs scripts | `S20wifi`/`S35lan` diff dev.12 vs dev.18 | only the band/MLO keys; the probe never runs hostapd |

## The experiment that settled it

The five modules were rebuilt from `/root/v5-kernel-g15` (the tree and config
that produced the running Image, with `patches/kernel/0001-mt76-mt7996-drop-global-beacon-gcd.patch`
applied), stripped, and loaded over the running system:

    mt7996e 0001:01:00.0: HW/SW Version: 0x8a108a10, Build Time: 20260310125531
    mt7996e 0001:01:00.0: WM Firmware Version: ____000000, Build Time: 20260310125612
    mt7996e 0001:01:00.0: DSP Firmware Version: ____000000, Build Time: 20260310125457
    mt7996e 0001:01:00.0: eeprom load fail, use default bin
    mt7996e 0001:01:00.0: registering led 'mt76-phy0'

with the frozen set, the same command sequence stops at
`Failed to get patch semaphore` before any firmware line. Nothing else about
the board changed between the two runs.

`mt76` and `mt7996e` alone are not enough: with the *old* `cfg80211`/`mac80211`
still loaded, registration oopses in `nl80211_put_iftypes` - a second proof
that these five files form one ABI unit.

## The fix

`tools/build/wifi_overlay.py` now ships **the whole set** (cfg80211, mac80211,
mt76, mt76-connac-lib, mt7996e) built from the tree that builds the Image, with
each file pinned by size and SHA-256, instead of the single `mt7996e.ko`. The
rule the defect bought: *a kernel Image and its modules are one artifact*; a p25
build that does not also refresh p26's modules is a broken pairing, and with
`CONFIG_MODVERSIONS` off nothing will say so.

Image `5.0.0-alpha.35.dev.19` is `dev.18` plus that set; p25 is unchanged.

## The second reason the beacons were missing, and its fix

Restoring the radio exposed a second defect with one cause, and it is the one
the operator could see: **the document's channel and width never reached
hostapd**, so hostapd fell back to ACS on both bands - and an AP that is stuck
scanning never beacons, however healthy the driver looks.

`S35lan` read `wifi.env` with `.`, which *sets* `WIFI_5G_CHANNEL=36` in its own
shell, and then ran `wifi-runtime-conf.sh` as a **separate process**. A
variable that `.` sets and does not `export` is invisible to a child, so the
renderer's `band_override()` saw nothing, `emit_band_keys()` returned early,
and the rendered config had no `hw_mode` and no `channel` - the same for 2.4.
The MLD profile then failed too: `S35lan` appends `ieee80211be=1` for the MLD
shape, and hostapd refuses `be` without `ax`, which only the renderer emits
(`Cannot set ieee80211be without ieee80211ax`), so every boot fell back to
dual-BSS.

`S35lan` now exports the four keys. Measured on the box after the fix: the
rendered 5 GHz config carries `hw_mode=a`, `channel=36`,
`vht/he/eht_oper_chwidth=1` and centre 42, the 2.4 GHz one `hw_mode=g`,
`channel=6`, and hostapd reaches `ap-mld0: AP-ENABLED` with the document's
topology (`wifi: MLD up (ap-mld0 = <the MLD address>, links 2g+5g)`) instead of
ACS. `tests/unit/test_v5wifi_conf.py` now asserts the four exports, so the
link cannot silently disappear again.

**On air, measured from outside the box.** A forced `WlanScan` through
`wlanapi.dll` on the operator's PC (the lab's independent receiver) lists the
AP after the fix:

    SSID 6 : V5-WiFi
         Signal : 100%
         Band: 2.4 GHz,  Channel: 6
         Signal : 100%
         Band: 5 GHz,  Channel: 36

Both links of the MLD beacon, on the channels the document names - which is
also the live channel read-back the previous round could not get: an outside
receiver reporting channel 6 and 36 is stronger evidence than a driver
counter. (A plain `netsh wlan show networks` kept showing the cached scan of
the connected adapter; the scan has to be requested through
`WlanScan`, `_local/scan.ps1`.)

**Evidence:** (local workstation capture) - the two probe logs,
`scan-after-fix.txt`, and the rendered configs.

## Evidence

- (local workstation capture) - the frozen set's
  probe, boot after a mains cycle.
- (local workstation capture) - the rebuilt set on
  the same board, same boot: firmware lines and `phy0`.
- (local workstation capture) - the rendered 5 GHz
  config with no channel.
- `_local/state/config-running-g17.txt` - the running kernel config the modules
  must match (`CONFIG_MODVERSIONS` not set).
