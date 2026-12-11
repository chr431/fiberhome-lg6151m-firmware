# Time service policy (v5timed)

> One page owns how this box knows the time: the sources, the step rules,
> the failure behaviour and the facts. The board's RTC is an MT6685 cell
> that restarts at power-on
> ([rtc-hardware](../investigations/rtc-hardware.md),
> [board-facts](board-facts.md) section 5), so it cannot supply boot time:
> until a server answers, every timestamp the system writes is wrong - this
> service is what stops that, and the health plane says so until it does.

## 1. Shape

`v5timed` is a supervised resident SNTP client
([manifest](../../rootfs/etc/v5/services/v5timed.svc)), pure decision core
in [time_core.h](../../src/v5timed/time_core.h) (host-tested,
[run_hw_surface_tests.sh](../../tests/unit/c/run_hw_surface_tests.sh)),
server list installed to `/etc/v5/time/servers.conf` from
[configs/time/servers.conf](../../configs/time/servers.conf) (public
stratum-2 pools, round-robin, order is preference not dependency; nothing
private may ever appear there - the leak gate reads this file's owner).

## 2. The loop

| Rule | Value | Why |
|---|---|---|
| Route gate | query only when `modem.registered=1` and `modem.data_if_up=1` | a query with no route burns radio and reads as a server failure; the gate is the bearer's own facts |
| Poll | every 64 s once the clock is real; before the first sync 10 s, doubling per failed query, never past 64 s | a synced clock needs a cadence, not a hurry; a box with no clock wants its first answer as soon as the bearer's facts appear, and a server that cannot be reached must not be hammered. Measured 2026-11-19: a flat 64 s meant the query at 67 s found no bearer and the next at 131 s set the clock, one minute after the bearer was usable |
| Timeout | 2.5 s, one server per poll, round-robin | move on, the next poll tries the next name |
| Validation | mode 4/5, version 1-4, stratum 1-15 (0 = kiss-of-death, rejected), non-zero sane transmit stamps (2022..2100), non-negative delay, offset within bound | every rule is a host test case; a hostile or broken answer may never move the clock |
| Offset bound | 10 years **when the local clock is sane**, 100 years when it is not | a 1970 boot clock makes decades of offset the normal case - the first step is the service's whole point; once the clock is real, a 10-year offset means the answer is wrong |
| Step | before first sync: always on a validated answer; after: only when \|offset\| > 500 ms | no flapping server may yank the clock |
| Sync mark | `time.synced=1` when \|offset\| <= 2 s | a small offset still proves the clock |
| Lost service | 3 consecutive failures -> `time.synced=0` + a warn log line | one lost packet is not a lost clock; three is |

Every step is one structured log line with its offset and source; every
failed attempt logs its stage (resolve / send / timeout / parse reason) -
the silent failure is what hid defect 2 below for an hour.

## 3. Facts and the health row

Published on transition (logd.disk-style) so a pre-sync boot reads
**unknown, not wrong**: `time.synced` `time.offset_ms` `time.source`
`time.stratum` `time.epoch_ms`. The plane's row `time.sync`
(`eq:1`, SEV3, dwell 120 s) is owned by
[health-plane.md](../archive/reference/health-plane.md).

## 4. What the first night measured (2026-11-17)

- first step: `2026-11-16T18:42:06Z`; steady state offset 4 ms, stratum 2,
  `ntp1.tencent.com`;
- defect 1 (found on the box): the route gate never opened because
  `modem.data_if_up` read 0 on a **live** bearer - the dial renames
  `ccmni1` -> `wwan0` and v5modemd's address scan read the dead name
  (fixed in v5modemd; the fact now re-asks on the wan.map name);
- defect 2: the offset bound rejected the first honest answers on the 1970
  clock ("offset beyond bound") - the sane-clock rule above is the fix.

## 5. Not this service's problem

- timezone: the box stores and speaks UTC (ledger, logs, facts); a local
  display timezone is a GUI question;
- the modem's own clock (`+CCLK`, `ccci_cfg` timezone): open, small, see
  the [audit](../archive/reference/hardware-driver-gaps.md) modem tail;
- NTS/authentication: out of scope until the crypto backend question
  (WPA3 row) is settled.
