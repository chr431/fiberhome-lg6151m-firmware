# The hardware surface comes up: LEDs, telemetry, watchdog, time (2026-11-17)

> The 2026-11-16 [audit](../archive/reference/hardware-driver-gaps.md) called the LED
> branch dead and the monitoring surface unowned. This page owns the
> measurements that closed it on 2026-11-17 (kernel boot-g15, image
> `alpha.26.dev.1/2`), and the residuals. Evidence:
> (local workstation capture).

## 1. The LED branch was double-dead, and both keys were one line each

The audit blamed a compatible mismatch. The truth on the box: the board DT
has carried every channel the case needs - the stock `gpio_leds` node (four
EVB `5g_evb_*` channels, of which `5g_evb_voice` drives the front panel's WAN
lamp; the case has no lamp for the other three) **plus** seven physically
verified front-panel channels
(`lg6851f:{wifi,4g-good,4g-fair,4g-bad,5g-good,5g-fair,5g-bad}`, pio
191/194-199, transcribed with the V4 GPIO map) - and it never bound because

1. `CONFIG_LEDS_GPIO` was not set (the V5 hwmon fragment now sets it), and
2. the separate `pwmleds` node said `mediatek,pwm-leds`, which no 6.18
   driver matches ([patch 0012](../../patches/kernel/0012-dts-lg6151m-pwm-leds-compatible.patch)
   says `pwm-leds`).

With both keys turned (kernel boot-g15, sha256 `d303fca6…`), p25 was
flashed behind the standard gates and `/sys/class/leds` went from one entry
(`mt76-phy0`) to **twelve**. Every channel writes and reads back.

**Residual, not a gap:** the `pwmleds` node now *matches* (the probe runs)
but defers forever - `dmesg: probe of pwmleds returned 517`
(-EPROBE_DEFER) - because its PWM provider never appears on this board. The
node's only child is `lcd-backlight` and the case has no LCD; recorded in
[board-facts](../reference/board-facts.md) section 4.

## 2. The panel has a policy now (v5led, R2.4)

The health plane's first display consumer. It rewrites **absolute levels
every 2 s and reads each one back** - both V4 LED lessons
(CLM-LED-WRITE) made into a daemon, and the scenario test proves the
rewrite by wiping a brightness file mid-run and watching it return
(`tests/unit/p2_scenarios.py`, scenario_led; that scenario also caught a
real bug - the snapshot fill wiped the caller's non-fact inputs).

Mapping ([health-plane.md](../archive/reference/health-plane.md) owns it):

| Channel | Driven by |
|---|---|
| `lg6851f:wifi` | lit = the AP serves (`wifi.ap` ok; the AP netdev's IFF_UP where the plane is silent); dark = `wifi.ap` down, or no verdict and no AP. It was the panel's only beacon, blinking on `health.overall down`, until 2026-12-01 (the fifth report below) |
| `lg6851f:4g-*` / `5g-*` | **red** = no data plane (`modem.sim=absent|locked`, or `modem.data_if_up=0`; with no bearer claim at all, `modem.reg=none`), lit on *both* columns - SIM absence is a hard fact that outranks a stale bearer, and a `reg=none` read beside a **live** bearer is a contradiction that paints amber, not red (the 2026-11-18 note below); **green/amber** = the quality of an online link (CSQ >= 20 green, >= 12 amber, else amber) in the column `modem.act` names (>= 11 = NR); **dark** = no reading. The 5G DT labels are historical: physical order is green (`5g-good`), orange (`5g-bad`), red (`5g-fair`) |
| `5g_evb_voice` | the front panel's top lamp, `LED-WAN` ([register](../reference/board-io-registry.md)): lit when `network.path` is `ethernet` (or `split`) and `network.wire_probe=up`; dark on a cellular-only path, a down/unknown probe, or an absent fact |
| everything else | dark when the fact is absent - an indicator reflects the data plane, not a hope |

Measured: `led.bound=7 led.driven=2 led.errors=0`, 5G-good lit on
NR/rssi 22. The `modem.act` fact is new (COPS AcT, v5modemd).

### The false red (2026-11-17)

The panel showed red while the box was passing traffic, for seconds to
minutes, and the criterion - not the radio - was the defect. Two of them:

1. **CSQ 99 was drawn as "bad".** 99 is the modem's "not known or not
   detectable"; `modem_parse_csq` passed it through unchanged,
   `v5_led_signal_quality` called it unreadable (-1), and `v5_led_levels` fell
   into its last branch - the *bad* column. Every document about the panel says
   the opposite ("dark when the fact is absent"), and the host test pinned that
   for the `-1` spelling only, so a positive out-of-range number slipped
   through the contract.
2. **No dwell, and no gate on the data plane.** One 2 s pass was a verdict from
   a 5 s-old sample, and the criterion never looked at the bearer at all - red
   meant "weak or unknown signal" while the panel's readers read "no internet".
   Measured on the box: CSQ alternated 19 <-> 20 (the good/fair edge) and the
   panel followed it, four colour changes in 80 s.

Fixed the same day: **unknown is dark**, **red is the data plane's verdict**
(both columns), green/amber carry quality with a 17/20 hysteresis, a worse
colour waits 15 s (three 5 s samples), good news and an absent fact are
immediate, and the panel publishes its verdict as `led.signal`
(`dark|red|amber|green`). `led.driven` counts a column when it carries a claim,
so a red pass reads 3 (wifi plus both columns). The C host test grew the cases
that were missing (99, 32, `reg=none`, bearer down, the dwell window, the
hysteresis edge) and the p2 scenario proves the path through a real `v5state`
(`dark_on_unknown_csq`, `red_only_without_bearer`, `green_returns_at_once` -
(local workstation capture)).

### The second red report (2026-11-18)

Reported again while the box was passing traffic. A 3.5-minute read-only watch
did not reproduce it (`led.signal=green` throughout, `rssi` 19/20,
`reg=home`, `data_if_up=1`), so the criterion was re-read rather than the
symptom chased - and the criterion still had two ways to red a healthy box:
registration could overrule a live bearer (COPS answers `+COPS: 0,2` for
seconds during a cell re-selection), and `data_if_up` was derived from
`/run/v5/wan.map`, so a stale map read as "no data plane" on a live bearer.
**Red is now the data plane's word only**, and the panel explains itself:
`led.why` carries the deciding reason
(`none|no_fact|no_bearer|not_registered|reg_conflict|no_rssi|quality|hysteresis`)
and every colour change writes one `info` line naming `reg`, `data_if_up`,
`rssi`, `act` and `health.overall`. The mapping, the reason vocabulary and the
open question live in
[health-plane.md](../archive/reference/health-plane.md) and
[health-verdict-flap.md](health-verdict-flap.md).

### The third report: a red lamp under a healthy fair reading (2026-11-22)

Reported as "5G sometimes red" while the box was passing traffic. The signal
word was **amber**, not red (`led.signal=amber`, `led.why=quality`, rssi 11-12,
`data_if_up=1`), and no red transition existed in the record. The defect was
physical, not a verdict: the 5G channels are wired green/orange/red as
`475/473/474`, while the DT labels call them `5g-good`/`5g-bad`/`5g-fair`.
The logical **fair** colour was therefore driving the **red** lamp, and the
logical **red** colour was driving the orange one. The front panel's top
lamp (`LED-WAN`, the channel `5g_evb_voice`, GPIO 292) was not in the policy
at all, so it stayed dark while `eth1` carried the uplink. `v5led` now maps logical amber to the orange
channel and logical red to the red channel, and drives the WAN lamp from
`network.path` + `network.wire_probe`. Evidence:
(local workstation capture).

### The fourth report: card out stayed amber (2026-11-23)

Reported as "the card is out, and the 5G lamp is only orange". The bus agreed:
`modem.reg=none`, `modem.data_if_up=1`, `modem.rssi=99`,
`led.signal=amber`, `led.why=reg_conflict`. Pulling the card does not tear
down the dial's old netdev, so `wwan0` kept its address and the 2026-11-18
contradiction rule - "reg=none beside a live bearer is amber" - read a stale
bearer as live. The card's own answer was already available and unambiguous:
`AT+CPIN?` returned `+CME ERROR: 10` (SIM not inserted). `v5modemd` now
publishes `modem.sim` (`ready|absent|locked|unknown`) from `AT+CPIN?` every
keep pass, and `v5led` reds both columns at once on `absent` or `locked`
(`led.why=sim_not_ready`), ahead of the bearer/registration rules and without
the 15 s dwell - a card that is out is not a sample. A ready card leaves the
2026-11-18 amber rule intact. The fact table's reviewed cap moved from 256 to
320 for the new key (the gate's conservative demand is 171, so 1.5x is 257).
Host proof: `test_hw_surface`, `test_modemd_query`, the `led` P2 scenario
(absent reds under `data_if_up=1` and `reg=none`), and `test_state_capacity`.
Device proof on `alpha.37.dev.11` (git `7972df3`, clean; card still out):
`modem.sim=absent`, `led.signal=red`, `led.why=sim_not_ready`,
`4g-bad=1`, `5g-fair=1`, `5g-bad=0`; the deploy audit's only down row was
`bearer.registration` (the pulled card), exempted by a second audit that
passed the down bar in 60.9 s. Evidence:
(local workstation capture).

### The fifth report: a blink for a card that was out (2026-12-01)

Reported before a release as "the WiFi lamp sometimes slow-blinks, or goes
dark, for a minute or two, while devices on the WiFi can still reach the
internet - is the criterion wrong?". The box's record held exactly two
`overall: down` episodes that boot, and both were the operator's own SIM swap
for the SMS test: the card out at 20:48:22 local, both signal columns red
(`sim_not_ready`) five seconds later, `bearer.registration ok->down
(modem.reg=none)` 25 s after that - and from there the wifi lamp blinked for
4 min 5 s, until the registration came back; the swap back did the same for
41 s. Every `v5led` line through both windows says `path=ethernet wire=up`:
the box was serving through the wire, the cellular bearer was the standby,
and the WiFi clients had no reason to notice. The lamp was telling the truth
about the box and a lie about the WiFi: it was "the panel's only beacon",
and the fold is worst-wins over every row. The criterion was the defect, in
three ways - a cellular fault, already red on the 4G/5G lamps, was repeated
on the WiFi lamp 25 s late; the beacon's start and stop were logged nowhere;
and the lit claim was IFF_UP of `ap-mld0`, "the netdev exists", the very
criterion V4 retired after its 2026-10-21 incident (WiFi fully down, lamp
steady), while the plane's `wifi.ap` row - every BSS answers `state=ENABLED`
- sat unread since 2026-11-25. No continuous dark of the wifi lamp exists in
that boot's record (`ap-mld0` up since boot+29 s, hostapd and `v5led`
started once); what did go dark, about 20 s after each re-insertion, was the
4G/5G lamp, on the redial's `reg=unknown`.

The Lead's decision: **as long as the box serves its WiFi, the WiFi lamp is
lit, whatever the uplink does.** `v5led` now lights the lamp on the plane's
`wifi.ap` verdict (`ok`), darks it on `down`, and reads the AP netdev's
IFF_UP only where the plane is silent; `health.overall` drives no lamp, and
each change of the lamp is one log line. A row with no lamp of its own shows
on the panel no longer - it is in `health.json` and the ledger. Host proof
((local workstation capture)): red first - the `led`
scenario run against HEAD's `v5led` 0.3.0 fails on the two new claims
(`dark_through_fold_down`, `wifi_lamp_follows_wifi_ap`) and on nothing else
- then green with 0.4.0; `test_hw_surface` 206 checks, 0 failures. The rule
itself: [health-plane.md](../archive/reference/health-plane.md), the panel policy;
the register: [board-io-registry](../reference/board-io-registry.md) row 4.
Device proof on `5.0.0-alpha.41.dev.11` (git `0c4b0ec`, clean; kernel `g25`
unchanged, three files different from `dev.10`), by the update chain in 149 s,
audit at the down bar (44 ok / 0 down / 3 unknown at 60.1 s), committed:
`v5led 0.4.0` on the box, the boot's line `wifi unknown->on wifi.ap=?
ap-mld0=up health=?` at boot+31 s, `health.check.wifi.ap=ok`, the lamp lit.
Then under the lock, `v5keyd` stopped for seconds - `service.v5keyd
ok->down`, the verb `restart requested`, `down->ok` 7.000 s later - while a
0.2 s sampler read the lamp at 1 in all of its 300 samples, 30 of them
inside the fold's `down`, and `v5led` logged no change of the lamp; the
plane's own verb brought the unit back. Evidence:
(local workstation capture) and
(local workstation capture).

## 3. Telemetry without a second curve (v5hwmon)

The kernel already runs thirteen thermal zones and pwm-fan under the
thermal governor; v5hwmon **reads** them and publishes `hw.*` facts
(`hw.temp_max hw.zones hw.temp_ok hw.fan_pwm hw.fan_rpm hw.fan_ok`). The
curve stays the governor's. Measured at idle: `temp_max 42.37 C`,
`fan_pwm 100`, `fan_rpm 2545`, both ok facts 1. The tach-less second fan is
deliberately not judged; every fact is published only when its source
exists, so absence reads unknown, never a fake zero.

## 4. The watchdog is feedable, and off by default (v5super)

`v5super` gained an opt-in feeder: `--watchdog PATH` or the
`/run/v5/watchdog.enable` marker at startup, timeout 10-120 s, fed from
the poll loop (bounded at 200 ms), and **disarmed on a clean stop**
(WDIOS_DISABLECARD + the `V` magic) so a flash session's LK dwell is never
bitten by a dog the departing supervisor left armed.

Drill (scratch supervisor instance, zero impact on the running plane):
`/sys/class/watchdog/watchdog0` identity `mtk-wdt`, nowayout 0; timeout
31 -> 60 on arm, facts `super.watchdog=1`/`super.watchdog_timeout_s=60`
on the bus, 20+ s of feeding, SIGTERM -> clean exit, no reset.

**Still open (by design):** the deliberate-hang proof - stop the feeder,
watch the box reset inside the timeout - is an attended-window drill; it
ends in a hardware reset and belongs where a human is watching. Until it
runs, the feeder ships dark (nothing passes `--watchdog`, no marker).

## 5. Time discipline landed (v5timed, P6.3)

The board's RTC is an MT6685 cell that restarts at power-on
([rtc-hardware](rtc-hardware.md)); see
[time-service.md](../reference/time-service.md) for the policy. Two
device-found defects shaped the final form:

1. `modem.data_if_up` stayed 0 on a live bearer (the dial renames
   `ccmni1` -> `wwan0`; the address scan read the dead name), and
   v5timed's route gate - correctly - never opened. The fact now re-asks
   on the [wan.map](../archive/reference/health-plane.md) name.
2. The NTP offset bound rejected every honest answer on a 1970 boot clock;
   the bound now trusts a sane local clock only (the answer's own
   timestamp sanity is the gate while the clock is wrong).

Measured: first step to `2026-11-16T18:42:06Z`; steady state
`time.synced=1 offset 4 ms stratum 2 source ntp1.tencent.com`; the health
plane's `time.sync` row settled ok and `overall ts` is real.

## 6. What this does not close

- guest BSS isolation (audit item 3, rows 29/41): deliberately untouched
  in the unattended window - the change reaches into S35lan/hostapd and a
  mistake there costs the management path;
- the modem tail (`md_log`, SPM sleep, `ccci_mdinit` F1-F3, SMS, 24 h);
- the LCD backlight PWM provider (section 1 residual);
- the V4 throughput baseline (needs the V4 workspace, not this round);
- the watchdog deliberate-hang proof (section 4).

**One precondition that did land:** the audit's blank-NVRAM hazard (its
item 11) wanted "a verified backup" before anyone tests the `FILE_VER`
path - taken read-only the same night:
`/data/v5/backup/nvram-20261117/` holds `mmcblk0p{3,4,5,6,13}` (nvcfg,
nvdata, protect1, protect2, nvram per
[gpt-layout.tsv](../reference/gpt-layout.tsv), 127 MB total), sha256 in
`SHA256SUMS`, every file read back clean and pinned against the storage
sweeper. A restore from these images is a **disaster-exception operation**
([ADR-0003](../adr/0003-p39-disaster-restore.md) rules apply - p3/p4/p13
are not in the normal write set); they exist so the first-boot path can be
*tested*, not so it can be routinised.
