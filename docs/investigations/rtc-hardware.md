# The board's RTC: an MT6685 cell, and it restarts at power-on

> **Verdict (2026-11-24): the board has RTC hardware.** It is a cell of the
> MT6685 companion chip on the application SPMI bus (USID 9), its register
> block starts at `0x580`, and the vendor kernel's `mt6685-rtc` driver bound
> it as `rtc0` on this box. What it is not is *battery-backed*: the counter
> restarts at zero on every power-on, measured on the running V5 kernel.
> The old sentence "the board has no RTC" is wrong about the hardware and
> right about its consequence - the clock at boot is still not a date.

## 1. The board's own device tree declares it

The stock boot DTB (`_local/work/vendor/vendor.dtb`, md5
`686160767c2340a09919ad0f0e10a68b`, model `evb6990_cpe_mt7992_emmc`) puts
the node under the SPMI controller:

```
/spmi@12804000/mt6685_mfd          compatible = "mediatek,mt6685", reg = <0x09 0x00>
  mt6685_rtc                       compatible = "mediatek,mt6685-rtc",
                                   interrupts = <0x09 0x00>, base = <0x580>
    fg_init / fg_soc / ext_32k     nvmem cells at 0x0, 0x1 and 0x2 bit 6
```

and `vendor.dts`'s aliases name the same paths (`mt6685_rtc =
"/spmi@12804000/mt6685_mfd/mt6685_rtc"`). The vendor kernel was built for
that declaration: `CONFIG_MFD_MT6685=y`, `CONFIG_RTC_DRV_MT6685=y`,
`CONFIG_RTC_HCTOSYS=y` with `CONFIG_RTC_HCTOSYS_DEVICE="rtc0"`.

The V5 DT carries the same node - it is the stock DTB's spmi block in
[the board DTS](../../board/lg6151m/mt6990-fiberhome-lg6151m.dts) - and on
the box `/proc/device-tree/spmi@12804000/mt6685_mfd` reads back compatible
`mediatek,mt6685`, `reg` cell 0 = 9, child `mt6685-rtc` with `base` `00 00
05 80`. Nothing binds it there: the image's kernel has `CONFIG_SPMI=m` and
no MT6685 RTC driver (`CONFIG_RTC_DRV_MT7622` is the only RTC driver), and
`/sys/class/rtc` is empty.

## 2. The vendor kernel drove it on this box

Four vendor-slot boots were recorded on COM6 (2026-11-10, 11-13 and twice on
11-14). Every one shows the same probe:

```
mtk_rtc_probe: rtc->addr_base =0x580
mt6685-rtc: mtk_rtc_probe, bootmode:0
mt6685-rtc: read al time = 1970/01/01 00:00:00 (0)
mt6685-rtc: registered as rtc0
mt6685-rtc: setting system clock to 2010-01-01T00:02:31 UTC (1262304151)
```

So the cell answered over SPMI, the alarm registers read zero, the driver
registered `rtc0`, and `hctosys` took the system clock from it. The date it
took (`2010-01-01` plus a few minutes) is the vendor driver's "power-on
time" restore: the Image carries `mtk_rtc_save_pwron_time`,
`mtk_rtc_set_pwron_time`, `mtk_rtc_is_pwron_alarm` and the log string
`get pwron time = %04d/%02d/%02d ...`, i.e. the driver writes its default
and the last known time into RTC-domain registers instead of relying on a
battery.

## 3. What the running V5 kernel measures

`src/lg6151m-pmic/mt6685-peek.c` binds the live DT's `mediatek,mt6685` device,
reads 64 bytes at `0x580` one SPMI byte at a time (no write, no RTC
registration) and prints them. Five snapshots on 2026-11-24
06:29-06:31 UTC, 41-43 minutes after the 05:48 power-on:

| snapshot | kernel uptime | RTC read | d_t | d_rtc |
|---:|---:|---|---:|---:|
| 1 | 2451.11 s | 00:40:54 | | |
| 2 | 2476.81 s | 00:41:20 | 25.70 s | 26 s |
| 3 | 2541.08 s | 00:42:24 | 64.27 s | 64 s |
| 4 | 2593.33 s | 00:43:16 | 52.25 s | 52 s |
| 5 | 2600.49 s | 00:43:23 | 7.16 s | 7 s |

All five reads succeeded (0 failed) and the block has structure beyond the
clock (what looks like fuel-gauge data at `0x5a8..0x5b3`). The clock part:

- block `+0x12` is the seconds counter and `+0x14` the minutes, both
  **binary** (the seconds byte went `0x36 -> 0x14` across 25.7 s, so 54 -> 20,
  wrapping at 60), not the BCD layout mainline `rtc-mt6397` uses;
- `+0x16` reads 0 (hours), `+0x18` reads 1 (day) and `+0x1c` reads 1
  (month) - the calendar's reset values, not a date;
- the RTC equals kernel uptime plus a constant **+3 s** (preloader and LK
  run before the kernel's clocksource), so its counter started *at
  power-on*;
- the year field is not assigned yet: the first three snapshots' candidate
  pairs tracked the minute value, which is why the probe's early
  "classic-map" line decoded a nonsense year.

## 4. No retention: the arithmetic

The last vendor boot left `rtc0` at `2010-01-01 00:12:29` on 2026-11-14
12:35 CST. The box was then power-cycled and booted at 2026-11-24 05:48 UTC.
Had that time survived, the 2026-11-24 read would have been `2010-01-11
02:08`; it was `...-01-01 00:40:54`, with the minutes equal to the uptime.
The RTC domain lost its state at the power cut, so there is no battery-backed
time on this board - whether because no cell is populated or because the
rail does not back the domain is not distinguishable from software and does
not change the consequence.

This is why the vendor firmware always booted at `2010-01-01`: every vendor
boot found the RTC invalid (alarm `1970/0`), wrote its default and restored
its saved power-on time. And it is why V5 boots at the epoch today.

## 5. What changes, and what does not

- [board-facts.md](../reference/board-facts.md) section 5 now says the RTC
  exists and restarts at power-on, instead of "there is no RTC"; the time
  policy in [time-service.md](../reference/time-service.md) is unchanged -
  `v5timed` still owns boot time, because the RTC cannot supply it.
- ADR-0018's decision (judge the clock, mark it unknown until NTP) stands;
  only its context sentence about the hardware needed the correction.
- Nothing in the image changes. A V5 RTC driver would register an `rtc0`
  that `CONFIG_RTC_HCTOSYS` would read at boot - and it would read
  `1970-01-01 00:00:0x`, so the driver's own value must be an epoch, not a
  date. A driver is only worth it for what an RTC offers without retention:
  a monotonic power-on clock and alarms.

## 6. Open

1. **The register map is partial.** Seconds and minutes are measured;
   hour/day/month are read but have only been seen in their reset state; the
   year field, the alarm/timer registers and the `ext_32k` bit are not
   assigned. Recovering the vendor driver's map (as was done for the
   MT6361's rails) would settle them.
2. **No driver.** Mainline 6.18's `rtc-mt6397` does not know
   `mediatek,mt6685-rtc`; MediaTek's driver is out of tree. Writing one
   needs the map, and a decision on what it should do at boot (register
   `rtc0` with an epoch so `hctosys` cannot install a fake 2010 date).
3. **No retention, so no boot time.** The time service's design does not
   change. Whether an RTC that only knows "seconds since power-on" is worth
   a driver at all is a design question, not a hardware one.
4. **The physical question.** Whether the board has an unpopulated battery
   pad is a schematic/board question; the measurement here can only say the
   RTC does not keep time across a power cut.

Evidence: (local workstation capture) (the probe's snapshots, the
uptime table, the live DT and config, the vendor DTS/config/boot extracts).
