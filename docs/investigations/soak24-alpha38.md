# The 24 h soak on alpha.38: the fallback carried the box, and one row judged a path nobody used

> Window 2026-11-25 20:37 to 2026-11-26 20:37 local, on the release image
> `5.0.0-alpha.38` (p26 `90ee57d4...`), boot `b9687493`, one boot for the
> whole 24 hours. Client-side record:
> (local workstation capture).

## 1. What ran

| | |
|---|---|
| image | `5.0.0-alpha.38`, git `9b2c44d`, p25 `f9597ed6...` unchanged |
| window | 24 h 00 min (20:37:09 to 20:37:09 local), boot `b9687493` throughout |
| sampler | [`soak_poll.py`](../../tools/devkit/soak_poll.py), 300 s, one SSH round trip per sample |
| samples | **259**, 21.7 h of the 24 - the last 2 h 15 min have no samples (section 6) |
| device ledger | `/data/v5/incidents.tsv`, 50 rows for this boot |

Nothing on the box was written during the window: no flash, no `p25`/`p26`
write, no control write. One operator action happened inside it (a SIM swap at
23:02 local, section 3), and it is the reason the window is worth reading.

## 2. The night cut: the egress fallback took over and carried traffic

The venue's wired 802.1X fails between 00:00 and 06:00. What the box did, from
its own ledger (finer than the 300 s sampler):

| time (local) | row | transition | what it says |
|---|---|---|---|
| 00:10:53 | `bearer.path` | unknown -> ok | the bearer became the path: `rx=3368 tx=2629` |
| 00:11:01 | `uplink.wire` | ok -> unknown | no wire route, so no first hop to probe |
| 00:12:58 | `uplink.login` | ok -> down | `uplink.state=failed`, the declared night cut |
| 06:07:21 | `uplink.wire` | unknown -> ok | the wire authenticates again |
| 06:09:03 | `uplink.login` | down -> ok | |
| 06:15:18 | `bearer.path` | ok -> unknown | the bearer handed the default back |

Between those ends the bearer forwarded **1,020,555 received and 619,602
transmitted packets**. Over the 71 night samples: **0 % loss in every one**,
median RTT **37.8 ms** against **6.06 ms** for the 188 wire-path samples.
`ethernet_preferred` demoted the wire when it stopped forwarding, promoted the
bearer to metric 0, and demoted it again at dawn - with no re-dial and no
manual step.

One honest wrinkle: `uplink.wire` reads `unknown`, not `down`, for those six
hours. The arbiter's probe target is the *wire's* gateway, and with the wire's
default route gone there is nothing to probe. The row reports that it cannot
measure, which is correct; the `down` was carried by `uplink.login`.

## 3. Finding A: the cellular standby was not armed for the first 6 h 25 min

From the first sample (`12:37:16Z`) to `14:58:51Z` - 29 consecutive samples -
`bmetric` was empty: **there was no default route on `wwan0` at all**, while
the bearer held an address (`10.99.22.2/30`) and reported `data_if_up=1`.

Under `ethernet_preferred` the arbiter keeps the bearer's route at the standby
metric (`BEARER_STANDBY_METRIC`, [`v5netd.c`](../../src/v5netd/v5netd.c)), so
that losing the wire is a metric change rather than a re-dial. It was not
there. The operator's SIM swap at 23:02 forced a fresh dial
(`redial trigger=sim-return`), and the route appeared at metric 1000 `onlink`
with a **new** gateway (`10.67.227.250`).

What that means: had the venue cut arrived in the state the box booted into,
the fallback would have had no route to promote. The measured fallback in
section 2 is evidence that the mechanism works - and evidence that it was not
armed by the boot that preceded it.

The cause is established in section 10 (2026-11-26), and it is neither of the
two candidates this page first named: netd never touched the route, because
the dial never installed one. It named `10.99.22.3` as the gateway for
`10.99.22.2/30` - that /30's broadcast address - and an unbound probe
answered through the wire.

## 4. Finding B: `bearer.path` judged a path nobody used, 19 times

With the wire carrying the default, `ip route get 223.5.5.5` answers `dev
eth1` - and `modem.path_active` was still `1`, because
`modem_default_route_is()` asks whether a default route **exists on** `wwan0`,
not whether the kernel would **pick** it. So the row judged the standby.

The standby of a healthy box is nearly silent, and the row's judge is
`delta:modem.bearer_rx:modem.bearer_tx:120000`, which wants both counters to
move. This boot's ledger holds **19 `down` transitions in 24 h** (one every
~76 min, each about two minutes, `SEV3`, verb `none`), and the row's own detail
names why: `rx_still=46,596,504` ms (12.9 h frozen) and `tx_still=30,002` ms -
`bearer_tx` moved from `619,602` to `619,616` over ten hours.

Each episode turned `overall` to `down`. The 300 s sampler saw **three** of the
19 (`03:52`, `04:58`, `05:53` Z): a two-minute failure against a five-minute
sampler. Both halves are correct and the gap between them is the lesson - the
device ledger is what judges a row whose schedule is not the sampler's.

The fix is one condition: the route must be the *effective* one (lowest
metric, what `ip route get` selects), not merely present. An idle standby then
reads `unknown`, which is what the row always meant, and the plane stops
filing two ledger rows an hour against a healthy box.

## 5. Two operational defects the window surfaced

- **`dnsmasq` spawned duplicates twice** - `14:19:05Z` (`matches=3`, SEV2) and
  `18:32:43Z` (`matches=2`, SEV2). Each wrote a snapshot (8,408 / 8,438 B),
  asked for the restart and recovered in 150 s and 7 s. This is the defect
  alpha.37's notes left open ("what spawns the extras is open"); it was
  dnsmasq's own TCP workers, and the 150 s was the restart's doing
  ([dnsmasq-workers](dnsmasq-workers.md), 2026-11-26).
- **Two unexplained WAN blips** on the wire path: `14:23:28Z` one sample at
  **100 %** loss and `05:23:27Z` one at **25 %**. The target is an IP literal,
  so DNS is not the explanation, and both recovered inside one cadence.
  Open.

## 6. The sampler stopped 2 h 15 min before the window did

The last sample is `2026-11-26T10:21:44Z` (18:21 local); the window closed at
`12:37:09Z`. `poller.log` has no exit line, and no `soak-run.sh` process
existed at close: the host-side wrapper and its child went with whatever
stopped the WSL session, which is the risk this instrument carries - it lives
on a workstation.

The device ledger covers that tail (its last row is `12:21:56Z`), so the 24 h
claim still rests on evidence, but the *client-side* series does not cover the
whole window, and this document says so rather than rounding.

## 7. Verdict against the judged set

| criterion | result |
|---|---|
| one boot for the window | **met** - `b9687493`, 24 h 04 min of uptime at close |
| health `ok` at every sample, or explained | **partly** - 185 ok / 74 down: 71 night (declared), 3 Finding B; 19 episodes on the device side |
| no watchdog poke, no panic | **met** - no reboot; `/sys/fs/pstore` still holds only the 112,216 B record from 2026-11-25 05:14 |
| no unit restart outside its budget | **met** - two `dnsmasq` restarts, each inside its 2-per-hour budget |
| the path is where the box expects it | **met after the swap** - wire `metric 100`, bearer standby `1000 onlink` at close |
| `MemAvailable` drift under 5 % | **met** - 1,536,284 to 1,498,100 kB, min 1,496,592, **-2.49 %** |
| client-side coverage of the window | **not met** - 21.7 h of 24 (section 6) |

Checklist row 31 moves to `partial`: the box held for 24 h on the release
image and the fallback is proved under load, but the window was not clean - a
row judged the wrong thing 19 times, the standby was not armed for its first
six hours, and the sampler did not reach the end.

## 8. What the next window needs

1. Finding B fixed first: a row that files 19 false alarms a day against a
   healthy box will hide a real one. **Done 2026-11-26** (section 10).
2. Finding A answered at a boot: read `ip -4 route show default` and
   `v5netd status`'s `bearer_metric` in the first minute, before anything
   touches the SIM. **Answered 2026-11-26 from this boot's own logs**
   (section 10) and fixed; the first-minute read stays the check that the
   fix holds on a dial whose + 1 is a broadcast address.
3. A sampler that survives its host, or a judgement that reads the device
   ledger as the primary series and the samples as corroboration - the
   ledger kept the last two hours and the sampler did not.
4. The same cadence is too coarse for a two-minute failure: either 60 s, or
   the close-time check reads `incidents.tsv` for the window and treats a
   sampler sample as a confirmation, not the count.

## 9. Where the record is

(local workstation capture): `samples.tsv` (259 rows),
`alerts.log` (15 transitions), `poller.log`, `start-state.txt` (the pre-window
device state) and `README.md`, which carries the window's own running account
including the declared night-cut exception written before the fact. The
release it ran on is `docs/releases/v5.0.0-alpha.38.md` (pre-beta archive).

## 10. What the findings were (2026-11-26)

Read from the box's own logs the day after, read-only
((local workstation capture): `03-ledger-and-modem-log.txt`,
`07-soak-boot-first-minutes.txt`).

**Finding A - the dial named a gateway the kernel refuses, and proved it on
the wire.** `modem-up.log` for this boot:

| clock | line |
|---|---|
| 00:00:21 | `csq=+CSQ: 99, 99` - `dial rc=3` - `FAIL dial: ...` (5 s after `md1=4`) |
| 00:01:53 | a second bring-up, `redial trigger=no-bearer attempt=1` |
| 00:02:04 | `bearer ccmni2 10.99.22.2/30 gw=10.99.22.3` - `internet ok via 10.99.22.3 after 1s` |

`10.99.22.3` is the broadcast address of `10.99.22.2/30`. The vendor client's
rule is address + 1, right whenever + 1 stays inside the subnet, and the
script already knew a /30 can break it: the kernel refuses it - `Error:
Nexthop has invalid gateway.`, with or without `onlink` (reproduced on a host
kernel 6.18.58, on a dummy interface). Three things then lined up:

1. `route_via` sent the refusal to `/dev/null`;
2. the probe that decides "up" was an **unbound** `ping 8.8.8.8`, and with the
   wire up the kernel sent it out `eth1` - so it answered for a bearer that
   had no route;
3. `ALT`, the subnet-side address from tag `0x8121`, was tried only after a
   failed probe - and the probe never failed.

The script concluded `internet ok`; v5netd's log holds no route operation on
`wwan0` for the whole window, so the first candidate above was rightly not
the cause; and the standby stayed unarmed until the SIM swap dialled an
address whose + 1 is a host. On this carrier that is the luck of the draw:
of the three dials in the log, `10.57.64.82/30` (the boot before) and
`10.99.22.2/30` put the device on the /30's upper address - + 1 is the
broadcast - and only `10.67.227.249/30` did not. **With the wire up, two dials
in three left the cellular fallback with nothing to promote.**

Fixed in the bring-up's own gateway pick
([`v5modem-up.sh`](../../src/lg6151m-modem/lg6151m-modem-up.sh), section 6): a candidate
counts only if the kernel took its route *and* `wwan0` itself carries the
probe (`ping -I "$IF"`); a refusal is said, and the next candidate is
installed at once. The unit test runs the block with a stub under which every
unbound ping answers and no bound one ever does, and requires `FAILED`; and
with a stub that refuses the first gateway, requires the second one to be
reported.

**Finding B - the row judged a route the kernel would not pick.** As section 4
says. `modem_default_route_is()` now asks whether the kernel would *use* the
bearer's default - a default on another interface with a lower metric means
no; an equal metric is a real share
([`modemd_query.c`](../../src/lg6151m-modemd/modemd_query.c)). An idle standby
publishes nothing and the row reads `unknown`. The row was still flapping the
day after (13:25:27Z `down`, 13:27:27Z back), so `alpha.38` had not fixed it.

**The boot that carries both** - `alpha.39.dev.1`, 2026-11-26 22:55 local,
first nine minutes (`16-verify-after-deploy.txt`, `17-bearer-after-deploy.txt`):
the dial answered `10.69.186.224/26 gw=10.69.186.225` - a /26, so + 1 is a
host and this dial did not need the refusal path - and the arbiter holds the
bearer's default at `metric 1000 onlink` beside the wire's 100. The
conclusion line is now the bound probe's: `internet ok via 10.69.186.225
after 0s`, and `ping -I wwan0` carried 5/5, 4/5 and 4/5 nine minutes later
on a weak signal (`csq 18`). `bearer.path` has read `unknown` since the
plane's first answer, with no transition. **Not yet seen on the box:** a dial
whose + 1 is a broadcast address - the refusal path is proved by the unit
test and on a host kernel, and it waits for the carrier to hand out that
shape again. On this boot the card was ready 5 s after `md1=4` (`csq 18`),
so the first dial succeeded; the +93 s case below is the boot where it is not.

**The `dnsmasq` "duplicates"** were its own TCP workers
([dnsmasq-workers](dnsmasq-workers.md)): counted as instances, and then
restarted by a path that never sent the SIGTERM it meant to send.

**The first dial of the boot failed because the card was not ready yet** -
`csq 99,99` 5 s after `md1=4` on every cold boot in the log, the modem
registered some 20 s later, and the keep loop's `no-bearer` settle re-dialled
at +93 s. It is not what Finding A was, and it is **not fixed**: waiting for
the card inside rcS would hold the LAN and the AP back by as much on every
cold boot, and shortening the keep loop's settle would spend a cardless box's
redial budget before a card arrives. It wants a decision about which of the
two matters more, and it is left open on purpose.

**The sampler** that stopped 2 h 15 min early (section 6) lives on a
workstation, and so does its fix; nothing on the box was involved. The two
`WAN loss` blips (section 5) stay unexplained: one sample each, an IP
literal, nothing in the ledger to read.
