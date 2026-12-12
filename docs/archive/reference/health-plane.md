# The health plane: the registry, the ledger, and the bounds on its verbs
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/health-plane.md`; see [what `docs/archive/` means](../README.md).

> **One sentence:** every health criterion is a row in
> [configs/health/checks.tsv](../../../configs/health/checks.tsv), `v5health`
> observes, folds four values (`ok|degraded|down|unknown`) and records
> edge-triggered rows with dwell and coalescing, and
> [healthcheck.py](../../../tools/check/healthcheck.py) fails the build when a
> manifest has no row or a row breaks a closed set. The decision is
> [ADR-0018](../../adr/0018-health-plane.md); the contract it serves is
> [reliability.md](../../reference/reliability.md) (R1.1-R1.4, R2.1-R2.6, R3.4, R4.1).

## What this file owns, and what it does not

| Fact | Owner |
|---|---|
| The shape: values, fold, verbs, the ten rules | [ADR-0018](../../adr/0018-health-plane.md) |
| The columns, their defaults, the row inventory | [configs/health/checks.tsv](../../../configs/health/checks.tsv) (this page explains them) |
| The gate and the R4.1 coverage table | [tools/check/healthcheck.py](../../../tools/check/healthcheck.py) |
| The judge itself | [src/v5health/v5health.c](../../../src/v5health/v5health.c) |
| The ledger format, retention bands, the audit | this page |
| The free-space floor (`data.free`) | [storage-budget.md](../../reference/storage-budget.md) via `partition_bytes - reserve_bytes` |

## The columns, and the two derivations

The fifteen columns are ADR-0018 rule 2. Two derivations are this page's to
state, because the ADR names them as decisions the table makes:

- **`max_detect_ms` defaults to `cadence + dwell_ms`**, not to the cadence
  alone. A committed value must hold the dwell before the plane shows it, so
  a promise that ignored the dwell would quote a latency a display never
  sees - a false fast, which the honesty rule forbids like a false green.
  The gate refuses an explicit value under `cadence + dwell`. An `event:`
  row has no period to lean on and must declare single-digit milliseconds.
- **`staleness_ms` defaults to `3 x cadence`; `0` means no bound.** A local
  observation (`statvfs:`, `age:`) is never stale, and a producer that
  publishes only on transition (`v5logd`'s disk fact) carries `0` - its
  liveness is the producer's own process row.

One observer is wider than the ADR's list: **`age:<path>`** judges the age
of a file's mtime. It exists because the ADR's own five observations include
"the age of state.json" while its observe vocabulary had no form for it; it
is local, bounded and cheap like `statvfs:`. Its users are the three liveness
markers below: `bus.snapshot`, `stats.reader` and `web.serve`.

**An `age:` row reads the wall clock once per touch** (2026-11-23). The
board's RTC restarts at power-on: it boots at the epoch, and the first NTP
answer steps the clock
by fifty-six years (`v5timed`: `time stepped ... offset=1795433702788ms`, at
+42 s of the boot of 11:35Z). The row used to judge "wall clock now minus
mtime", so a marker touched before that step read that old: `stats.reader`,
whose beat is 60 s apart, went down at seventeen boots of seventeen on
record, and the step caught `web.serve`, touched every 5 s, inside its dwell
in two of them ([wedge-2026-11-23](../../investigations/wedge-2026-11-23.md)).
The judge now places each new touch on the monotonic clock - mtime minus the
wall offset of that moment - and ages it from there:

- a step changes nothing until the producer touches again, and a producer
  that stopped before a step is still caught at its bound;
- the wall clock may place a touch only while its offset from the monotonic
  clock has not moved since the row's last look; when a step fell in between,
  the touch is dated at the observation - younger than the truth by less
  than one observation interval, never older;
- an mtime outside this boot's range in the current clock - a marker stamped
  before a step the plane slept through, i.e. the plane started after it -
  is **unknown** until the next touch, never `down`; so is a changed mtime
  the clock did not write (a file copied with its old stamp);
- the clocks are read **after** the look, not before. Sampled first, with a
  state-bus round trip in between, a rewrite of `state.json` that landed in
  that window carried an mtime newer than "now" and the look called it a
  clock it never saw: four looks in seventy-five seconds on the box, each
  recovered at the next rewrite, and at boot - where the publishes come in
  bursts - one cost four seconds of unknown. Read after the look, a touch
  that look saw can never be ahead of now.

The arithmetic is `v5_health_age_of` in
[v5health.h](../../../src/v5health/v5health.h), tested with the boot's own
numbers in [p2_unit.c](../../../tests/unit/c/p2_unit.c) and through the real
daemon in the P2 scenario `health_age_clock` (ADR-0018 rule 2, amended).

## The row inventory (2026-11-18)

| row | kind/L | observe | why these numbers |
|---|---|---|---|
| `service.v5state` | process L1 | `proc:v5state` | the single state source; down is SEV1 |
| `service.v5logd` | process L1 | `proc:v5logd` | log lines, not service; SEV2 |
| `service.v5health` | process L1 | `proc:v5health` | the judge's own row, verb `none` - a component never restarts itself (rule 8) |
| `service.v5disk` | process L3 | `proc:v5disk` | a oneshot (`respawn = never`): healthy is **absent**; a failed pass shows in `data.free`, not here |
| `service.v5modemd` | process L2 | `proc:v5modemd` | the bearer's resident fact producer (`v5modemd --keep`), supervised; its death costs the facts, not the data path |
| `service.v5led` / `service.v5hwmon` / `service.v5timed` | process L2/L2/L3 | `proc:` each | the hardware surface's three display/telemetry services (2026-11-17); none is boot-critical (`required = 0`), so each is a health row, not a boot dependency |
| `service.v5fw` | process L2 | `proc:v5fw` | the firewall control's schedule (2026-11-18, port-surface F4): with it down the ruleset is still installed but nothing looks at it, so it costs the drift repair, not the firewall - the `fw.ruleset` row then goes stale and reads *unknown* |
| `service.v5netd` | process L2 | `proc:v5netd` | the resident reconciler; with it down the boot-time LAN still works, so it costs the drift repair, not the network. Its verb is **`none`**: `v5super` respawns an exited process and `network.converged` catches a hung one, so a false restart costs more than a missed one |
| `service.dnsmasq` | process L2 | `proc:dnsmasq` | the LAN's DHCP and DNS server for both families (2026-11-17, rows 24/26); a restart re-reads the lease file and is cheap, so unlike `service.v5netd` this row acts |
| `service.v5uplink` | process L2 | `proc:v5uplink` | the plugin supervisor (ADR-0054; the row dates from 2026-11-17): with it down the boot login still stands, so it costs renewal, not the uplink. Its verb is **`none`** for the reason `service.v5netd`'s is - `v5uplink status` is the same binary, and a query must not read as a second instance |
| `service.ubusd` | process L2 | `proc:ubusd` | the ADR-0024 compatibility bus (2026-11-18). Nothing that boots the box waits for it (`required = 0`), but every application admitted to the plane talks to it, so a missing process is SEV2 and the row's verb is the supervisor restart. Device drill: stop -> down -> verb -> ok in 7 s |
| `service.urngd` | process L2 | `proc:urngd` | the first application admitted under [ADR-0024](../adr/0024-openwrt-package-source.md)'s five rules (2026-11-18, [record](../../investigations/openwrt-first-app-urngd.md)). It publishes no fact of its own - entropy belongs to the kernel, and a row that invented a number for it would be the fake-zero defect this plane exists to prevent; the row judges the process and the supervisor's `restart` is the verb |
| `uplink.login` | claim L3 | `fact:uplink.wan.state` = `ok` | the last plugin run's verdict, published on every round. L3 because the bearer still carries the box; a box with **no** login publishes `absent` on the disk and `unknown` on the bus, never down - the row's fact was renamed with the link design's per-link state (2026-12-05), and the old `uplink.state` is history |
| `network.converged` | claim L2 | `fact:network.converged` = `true` | the model matches the kernel. The producer republishes on every 15 s reconcile tick on purpose: a fact published only on change goes stale on an idle, healthy box, and the plane would read unknown where the truth is "nothing to do". A persistent false means something outside the daemon is rewriting links, addresses, routes or sysctls; the verb is `none` because a restart only re-applies a model that is already loaded |
| `fw.ruleset` | claim L2 | `fact:fw.ruleset_ok` = `1` | the running ruleset IS the model, judged by re-running `v5nft status --config ... --nft ...` every 10 s (2026-11-18, closes port-surface F4). L2/SEV2 because a drifted or missing table can leave the wildcard-bound SSH and DHCP reachable from the WAN ([port-surface](../../reference/port-surface.md) F3) - a control failure, not an inconvenience. Staleness 30 s: a dead `v5fw` reads *unknown* here and is `service.v5fw`'s business instead; dwell 0 because a re-apply flips the fact inside one tick and the panel should show the repaired truth at once |
| `uplink.wire` | claim L3 | `fact:network.wire_probe` = `up` | the arbiter's own observation (ADR-0021): the wire's first hop answers. Published whenever the wire has an address to probe from, so a box that is not using the wire reads `unknown`, never down - no address means nothing to measure. L3 because the bearer still carries the box while it is red, and by then the arbiter has already demoted the path; the 2 s probe cadence is why the dwell is 30 s and the staleness is three publishes (45 s) |
| `bus.snapshot` | resource L1 | `age:/run/v5/state.json` | v5state republishes on its 5 s heartbeat, so 15 s means the bus stopped |
| `table.rejected` | claim L2 | `stats:rejected` = `0` | the fact table's own refusal count, read from `state.json`'s top level (audit A3). A SET past the cap or with an invalid key/value is refused with an ERR no producer reads; before this row the loss was silent (2026-11-18: two producers lost their facts and the clock stuck at 1970). A refusal now bumps the generation, so the snapshot is re-read, and `error` names `full:<key>`. SEV2 and no verb: data loss in the control plane, and a restart throws the facts away |
| `data.free` | resource L1 | `statvfs:/data` | used bytes under `partition_bytes - reserve_bytes` from the storage table; also publishes `health.disk` / `health.free_bytes` |
| `logd.disk` | claim L3 | `fact:health.logd_disk` | v5logd's own verdict, staleness 0 (transition-published). The sink also publishes `health.logd_lost` (dropped + bad_writes + truncated, on change and at start); it has no row because the table's 1.5x headroom has two rows of slack and the sink's liveness is already `service.v5logd` |
| `modem.bootstrap` / `modem.rpcd` / `modem.filesrv` | process L1 | `argv0:v5mdboot` / `argv0:v5rpcd` / `argv0:v5mdfs` | the boot chain owns their recovery - no restart verb, because none is a supervisor service, and no manifest, because `S30modem` builds their cmdline itself (the identity rule is below) |
| `bearer.control` | claim L1 | `fact:modem.md1` = `4` | `md1:4`, refreshed by the keep loop every 5 s |
| `bearer.registration` | claim L2 | `fact:modem.registered` = `1` | poll-only on this board (no hot-plug IRQ, no URC - ADR-0018 rule 5); the keep loop refreshes the registration reports (`+C5GREG`, then `+CEREG` and `+CREG` until one reports registered) every 5 s while the registry promises the 30 s cadence. `1` is home or roaming: `modem.reg` is the word, `modem.registered` the claim (2026-12-03). `down` **withdraws** the bearer's claim and exempts upstream outages (R3.4) |
| `bearer.path` | claim L3 | `delta:modem.bearer_rx:modem.bearer_tx:120000` | never one ping: a bearer takes ~90 s to start forwarding, so the window is 120 s, dwell 30 s. It is a **pair** - traffic offered with nothing returned inside the window is `down`; an idle path is `unknown`, because nothing was asked of it. **2026-11-25:** the producer publishes the pair only while the bearer carries the default route (`modem.path_active`), because on a wire-default box the kernel's own stray frames (IPv6 ND/DAD) moved tx with no rx and the row held a healthy bearer `down` while `ping -I wwan0` answered 3/3; not being the default path now reads `unknown`, which is what that sentence always meant. **2026-11-26:** "the default path" is the one the kernel would *pick* - under `ethernet_preferred` the bearer's default stands by at metric 1000 beside the wire's 100, and asking only whether a default existed on `wwan0` judged that idle standby, 19 false downs in the 24 h soak on alpha.38 ([soak24-alpha38](../../investigations/soak24-alpha38.md), finding B) |
| `hw.thermal` | claim L2 | `fact:hw.temp_ok` = `1` | the producer owns the band (v5hwmon_core: 90 C degraded / 105 C critical, measured idle 42.4 C over 13 zones); the kernel's own governor trips stay where the DT put them - this row reports, it does not throttle |
| `hw.fan` | claim L3 | `fact:hw.fan_ok` = `1` | a commanded fan (`pwm > 0`) reporting < 300 rpm is the fault; a commanded-off fan agrees with silence; the tach-less second fan is not judged at all |
| `service.v5fan` | process L2 | `proc:v5fan` | the fan's only writer (`v5fan.svc`, 2026-12-03): the device tree keeps `pwm-fan` out of the thermal governor and the vendor's userspace curve is not carried, so the ladder is this daemon's; a dead writer leaves the fan at its last duty, so SEV2 and the supervisor's restart |
| `fan.beat` | resource L2 | `age:/run/v5/fan.beat` < 30 s | the V4 lesson (fan_mgr v1.4): a cooling part must not stall silently. The beat is stamped every pass (5 s), so 30 s without one is a daemon that is alive and not turning; **its verb is `restart:v5fan`** (`web.serve`'s shape) |
| `fan.writeback` | claim L3 | `fact:fan.write_ok` = `1` | a duty that will not read back for three passes is a fact about the wiring, SEV3 (`led.readback`'s shape); `hw.fan` above stays the fault about the fan itself. The ladder and its thresholds are below |
| `led.readback` | claim L3 | `fact:led.errors` = `0` | a brightness that will not read back for the 30 s dwell is a wiring fact, SEV3 - the panel is a display, not a control; `led.errors` is published only when the panel exists (absence reads unknown). The panel's own verdict travels beside it as `led.signal` (`dark|red|amber|green`; the policy is below) |
| `service.v5webd` | process L2 | `proc:v5webd` | the gateway GUI (2026-11-19, [ADR-0026](../adr/0026-gui-plane.md)): the box is fully manageable over SSH and the serial console without it, so its death is SEV2 and the verb is the supervisor restart. `required = 0` in the manifest |
| `web.serving` | claim L3 | `fact:web.serving` = `1` | the GUI's own statement that the TCP listener is up, republished every 5 s. Deliberately separate from the process row: a daemon can be alive and not serving (unprovisioned, bind failed), and that is exactly the state the plane must not call green. Staleness 15 s, no verb - a restart cannot provision a token |
| `web.serve` | resource L1 | `age:/run/v5/web.serve` | the poll loop touches the file at most every 5 s, so 15 s means the loop stopped turning - the liveness `web.serving` cannot express, because its fact is latched while the daemon lives (ADR-0034; the same shape as `bus.snapshot`). **Its verb is `restart:v5webd`** (2026-11-23): it is the only row that can see a hung loop, so it is the row that asks for the restart, at the default budget. Until then it carried `none`, and a loop that stopped at 10:36:56 stayed stopped for two and a half hours while the process row stayed green ([wedge-2026-11-23](../../investigations/wedge-2026-11-23.md)) |
| `service.v5probe` | process L2 | `proc:v5probe` | the prober (2026-11-23): its death leaves the two claims below stale, so they read *unknown* and this row says which half of "present but not answering" went missing |
| `service.dropbear` | process L1 | `proc:dropbear` | SSH access (`dropbear.svc`, 2026-12-02, [ADR-0050](../../adr/0050-dual-v5-ab-slots.md)): moved under `v5super` supervision (`required=1`) so an OOM or crash respawns immediately (`kill -9` respawn verified in < 2 s without dropping the session) |
| `service.v5trial` | process L2 | `proc:v5trial` | A/B slot trial timer (`v5trial.svc`, 2026-12-02, [ADR-0050](../../adr/0050-dual-v5-ab-slots.md)): armed when booting a trial slot, counts down monotonic uptime and auto-rolls back `bootctrl` if un-committed |
| `service.v5wdog` | process L2 | `proc:v5wdog` | the supervised stage of the hardware watchdog feeder (`v5wdog.svc`, 2026-12-02, [ADR-0050](../../adr/0050-dual-v5-ab-slots.md)): takes `/dev/watchdog` (`mtk-wdt`, 31 s timeout) from the boot stage once `rcS` has returned, and feeds only while `v5super`, `v5netd` heartbeat, and the SSH port `S40ssh` serves stay healthy |
| `dns.answers` / `ssh.banner` | claim L2 | `fact:svc.dns_answers` / `fact:svc.ssh_banner` = `1` | the listeners a process row cannot judge (2026-11-23, [wedge](../../investigations/wedge-2026-11-23.md) open item 3): dnsmasq stopped answering at 02:37:38 with its process row green, and `ssh.banner` probes the banner on the port `S40ssh` serves. The probe is its own process and blocks only its own loop; 30 s cadence, 90 s staleness. `dns.answers` carries verb **`none`** (`service.dnsmasq` owns restarts), while **`ssh.banner` carries verb `restart:dropbear`** since `dropbear.svc` came under `v5super` (2026-12-02) |
| `wifi.ap` | claim L2 | `fact:svc.wifi_ap` = `1` | every BSS hostapd serves answers its control socket with `state=ENABLED` (2026-11-25). The AP is the one access surface outside the supervisor: `S20wifi` builds two hostapd cmdlines itself, so no process row can see a hostapd that is alive and not beaconing - and on 2026-11-25 the boot ran the dual-BSS fallback while `/data/v5/etc/wifi.env` said `WIFI_MLO=1`, with every row green. The probe binds its own control-socket path (hostapd replies to the sender) and asks `STATUS`; 30 s cadence, 90 s staleness. **Verb `none`**: restarting the prober would not restart the AP, and the AP's recovery is `v5wifi-apply` - turning that into a supervisor verb is a new recovery path, not a row's side effect. **Since 2026-12-01 this row is also the wifi lamp's claim**: `v5led` reads `health.check.wifi.ap` (the panel policy below) |
| `usb.gadget` | claim L3 | `fact:usb.gadget` = `1` | a gadget is bound to a UDC and every function it declares has its netdev (2026-11-25). It says the gadget is *ready*, not that a host is attached: `usb.link` carries the UDC's `configured` state as data with no row, because no cable is this box's normal state. The image's gadget offers ECM and NCM (`ecm.usb0` / `ncm.usb0`), not RNDIS |
| `time.sync` | claim L3 | `fact:time.synced` = `1` | the producer publishes on transition (staleness 0), so a boot before the first NTP answer reads `unknown`, not down; policy owned by [time-service.md](../../reference/time-service.md) |
| `service.v5keyd` | process L3 | `proc:v5keyd` | the Reset key's reader ([ADR-0043](../../adr/0043-reset-key.md), 2026-11-27): with it down the box loses the gesture and nothing else, so L3 and the supervisor's restart |
| `key.stuck` | claim L3 | `fact:key.stuck` = `0` | the rule that makes a jammed key safe: a key that is down when `v5keyd` starts is ignored until it is seen up, and `1` says so. Published on transition (staleness 0); SEV3, because a jammed key is a fault and not an outage. `key.presses` and `key.panel` are data with no row: a count and what the panel shows |
| `slot.fallback` | claim L3 | `fact:system.fallback_from` = `none` | the other slot is marked failed ([ADR-0050](../../adr/0050-dual-v5-ab-slots.md)): Preloader gave it up at its fourth `TRY` and fell back to this one, leaving its `TRY` byte behind, and `S98v5boot` republishes that on every boot. Down for exactly as long as the box runs beside a slot it must not boot - until a deploy rewrites that slot and switches to it. SEV3 and verb `none`: this box is serving, and there is nothing here to restart. `system.slot` and `system.slot_pending` are data with no row: which slot runs, and whether it is an uncommitted trial - the GUI's footer shows both |

**Three facts travel with these rows and are judged by nobody.** `wifi.clients`
(the associated stations, summed over the BSSes), `wifi.mlo` (1 when the AP
interface is the MLD `ap-mld0`, 0 in the dual-BSS mode) and `usb.link` (the
UDC's `configured` state) are published by the same probe every 30 s. They are
deliberately row-less: zero clients is what a quiet night looks like, no cable
is this box's normal state, and the MLO mode is a decision recorded in
`/data/v5/etc/wifi.env` rather than a health verdict. A reader that wants them
reads the state bus (`/run/v5/state.json`), not `health.json`'s `checks`.

**A process row judges an identity, and the row says which one.**
`proc:<unit>` is the unit's manifest: the observer reads `exec` and `args` from
`/etc/v5/services/<unit>.svc` and requires that exact cmdline in `/proc`
(`v5_proc_roster`, one walk for every process row, the observer attested into
any slot its own cmdline matches). It is the only form that tells an instance
from a client of the same binary - and on the first boot of alpha.27.dev.2 a
`v5netd status` client was counted as a second reconciler, so that row's
restart verb killed the daemon twice (2026-11-17). **A match is not yet an
instance** (2026-11-26): a unit that forks workers keeps its argv in each of
them, so a match whose parent is also a match is that instance's worker, and
the row counts instances (`v5_proc_classify`; the detail names the workers
when there are any). dnsmasq forks one per TCP query, and "matches=31" for
one healthy resolver filed SEV2 and restarted it - twice in the 24 h soak
([dnsmasq-workers](../../investigations/dnsmasq-workers.md)). **A script unit names
its interpreter** (2026-12-02): the exact cmdline is what the kernel made of
the exec, and a script run by its shebang is `/bin/sh <script>` in `/proc`,
so a manifest whose exec is the script alone never matches its own row -
`v5trial` read `down` at every boot, and with it every deploy's audit, until
its manifest said `exec = /bin/sh`, `args = /usr/sbin/v5trial`
(`test_p2_services.py` refuses a script as an exec).
`argv0:<token>` is the weaker first-token identity, kept only for the three
CCCI helpers whose launcher builds their cmdline itself. Two gates keep the
weak form from spreading: `healthcheck.py` refuses `argv0:` for anything a
manifest already declares and refuses `proc:` for a unit with no manifest. A
row that cannot name what it judges reads `unknown` with the reason in its
detail (`unit v5netd: no identity`), never `ok` - and that is also what retired
the `v5modemd --once` hazard: a one-shot diagnostic is not the unit's cmdline.

**Facts are boot-scoped; their owner retires them.** `/run/v5` is tmpfs, so a
fact never survives a reboot, and v5state's load path only continues a snapshot
inside the same boot (a v5state respawn). Within that boot retirement belongs to
the producer: `v5super` remembers the roster it published and DELs the five
`services.<name>.*` keys of a service that leaves it through a SIGHUP reload -
the bus cannot know who owns a key, so it cannot retire one. A producer that
dies leaves its facts behind; its row's staleness is what turns that into
`unknown`, not a delete. A registry row cannot disappear without an image
change (and a reboot clears `/run`), so no `health.check.*` key is orphaned
inside a boot. There is deliberately no per-fact TTL: transition-published
facts (`time.synced`, `uplink.wan.state`) are legitimately old, and a TTL would
delete exactly the honesty the plane relies on.

**A bus refusal is a claim too.** `stats:<field>` reads the top-level telemetry
of `state.json` (`rejected`, with `error` beside it), not a fact: the fact table
is where writes are lost, so judging it through its own table would be circular.
The row has staleness 0 because the file's freshness is `bus.snapshot`'s
business; its verdict is the count. A refusal bumps the generation, which is
what makes the generation-gated snapshot re-read (ADR-0033) - without that, the
alarm would land in the file and nobody would look.

**The roster has one slot per process row, and a full roster is silent.**
`V5_PROC_ROSTER_MAX` ([v5proc.h](../../../src/common/lg_proc.h)) bounds it, and a
row past the cap gets slot -1, which reads `unknown` - `no identity` -
forever, with nothing else to say so. Measured 2026-11-18: `service.v5fw`
became the 17th row needing a slot while the cap was 16, and
`service.urngd` (the last process row in the registry) went `unknown` on the
drill's first boot of the image carrying it, taking `overall` with it. The
cap is 32 (bumped from 24 when `service.netagent` pushed the count past the
previous headroom) and `healthcheck.py` rule 6 reads both `V5_PROC_ROSTER_MAX`
and `V5_HEALTH_MAX_CHECKS` (currently 64 in [v5health.h](../../../src/v5health/v5health.h),
with 50 checks and 23 manifests) out of the C headers and refuses a registry that
exceeds either cap, so the next row cannot repeat it quietly.

**The bearer's producer is `v5modemd --keep`, not v5rpcd.** The ADR named
v5rpcd because the modem's semantic facts can only come from whoever holds
the channel; the channel the facts actually ride is the MIPC query path,
which is v5modemd's (v5rpcd holds the responder channel and publishes
nothing). The keep loop is a supervised service that touches no MIPC port
while `/run/v5/modem.keep` is absent - `v5modem-up.sh` owns the channel
while it dials, and writes the marker back when the route is in - so the
dial and the producer never contend, and a re-run of the bring-up stands
the producer down until the new dial finishes.

**Two measurements shaped the bearer rows** (2026-11-16, first device boot
of the plane). On this modem `AT+CREG?` and `AT+CEREG?` both answer `0,0`
while an NR bearer is up and passing traffic - `AT+COPS?` answers
`+COPS: 0,2,"46015",11` (AcT 11 = NR) - so the registration fact was
COPS-based from alpha.25: an operator named meant registered, published as
`home`, and home could not be told from roaming. **A third measurement
ended that** (2026-12-03): `AT+C5GREG?` answers `+C5GREG: 0,1` on the same
bearer - the registration report of NR SA, the one nobody had asked. The
keep loop reads the three RAT reports now and asks COPS for the access
technology only; `modem.reg` carries the modem's own word (home, roaming,
searching, denied, none) and `modem.registered` is the claim the rows
judge. And a single-counter delta called an idle
gateway `down` two minutes after boot (rx frozen at 0 with no traffic
offered), so the path check is a receive/transmit **pair**: offered traffic
with nothing returned is `down`, an idle path is `unknown` - no claim
either way.

`bearer.registration` expects `modem.registered=1`: registered on either
location, because roaming is registered - the word still tells them apart.
The two
thresholds the ADR marked "can be wrong for a while" - `dwell_ms` 2000 and
`coalesce_ms` 60000 - are the table's `#default` lines and are re-measured
against R1.2's bands, not edited in code.

## The ledger

`/data/v5/incidents.tsv` (the `incidents` storage class caps it; see
[storage-budget.md](../../reference/storage-budget.md)). Nine columns, R1.1's fields plus
the two the ADR adds because the clock is at the epoch until NTP:

```
ts  boot_id  uptime_ms  severity  category  component  duration_ms  evidence_ref  detail
```

- a `#` header line is written on create; consumers skip `#`;
- `severity` is the row's `sev` when the check enters `down`, and `SEV3`
  for every other entry (degraded, unknown, recovery - R1.2's "general
  events");
- `duration_ms` is how long the **previous** value held;
- a coalesced repeat appends a tenth field `repeat=N` on that row.

**Retention is the writer's** (R1.3): SEV1 90 d, SEV2 30 d, SEV3 7 d. The
bands need a sane wall clock; a board that boots at the epoch has none, so
until a time service lands the bound is rotation at 4 MiB (the file moves
to `incidents.tsv.1`) and the bands apply as soon as the clock is real.
A row written before the clock is real carries `ts=boot+<seconds>`, never a
fabricated `1970-01-01` - the marker is rejected by the ledger's own date
parser, so a mixed ledger reports the band as undecidable instead of
counting the fake date as its oldest row (audit R2).
`v5health --retention-audit` prints per-tier rows/bytes/oldest_age_days
with PASS/FAIL, or UNKNOWN with the reason when the clock is unsynced
(R1.4). The rate limit is 12 rows per source per minute
(`#rate_rows_per_min`), suppressed rows are counted and reported on the
next allowed row.

**A serious incident leaves the box as it was (2026-11-23).** When a row
enters `down` at SEV1 or SEV2, the judge writes one snapshot beside the
ledger, `incidents.tsv.snapshot-<13 digits of boot ms>`, and one `snapshot`
row (SEV3) into the ledger that says so: every task in D state with its
kernel stack and wchan, the load average, and the last 8 KiB of the kernel
ring ([snapshot.h](../../../src/v5health/snapshot.h)). One per two minutes,
however many rows follow the first one down; six kept, the oldest unlinked;
each at most 32 KiB, inside the `incidents` class because the class's glob is
the ledger's name. It is taken before the row's verb runs, so it shows the
box still broken. The ring is read only when the manifest hands it over
(`--kernel-ring /dev/kmsg`; ADR-0018 rule 4 as amended) - the box wedged on
2026-11-23 and the reboot took the only copy of what was wrong
([wedge-2026-11-23](../../investigations/wedge-2026-11-23.md)).

**The intake: rows other components leave (2026-12-06;
[ADR-0056](../adr/0056-crash-retention-and-log-plane.md), amending
[ADR-0018](../../adr/0018-health-plane.md) rules 4 and 7).** A check row sees a
fact or a process. It does not see a daemon die by a signal, the kernel
panic, or a boot arrive after a power cut - and until 2026-12-05 each of
those was written by the component that saw it, in its own window, and
nowhere the ledger looked. They leave a row at `/run/v5/incidents.intake`
instead: one line, six tab-separated fields - `severity`, `category`,
`component`, `duration_ms`, `evidence_ref`, `detail` - which
`v5health --intake PATH` reads (the path given by the manifest, never
assumed) at its start and once a cycle while it runs.

| who leaves it | the row |
|---|---|
| `v5super`, a unit dead by a signal | `SEV2 process <unit>`, the death as the detail |
| `v5super`, a new instance inside one boot | `SEV1 process v5super` |
| `v5logd`, a kernel crash signature in the ring | `SEV1 system kernel.oops`, one a minute however many follow |
| `S05v5logd`, a panic or an oops record archived | `SEV1 system kernel.panic` or `kernel.oops`, the archive file as evidence |
| `S05v5logd`, a boot with no orderly shutdown, or a trial that returned by itself | `SEV1 system boot.unclean` |

The file is claimed by a rename, read, and gone: a producer appending
meanwhile starts a new file, and no row is read twice. Each component has
the rate a check has (`#rate_rows_per_min`), and what the rate holds back is
said on the next row it lets through. A line that is not a row - fewer
fields, a severity that is none of the three, a category the ledger does not
have, no component - moves nothing, and the count of them is one row of its
own (`SEV3 system intake`), as is a file past one read. The line is
`v5_health_intake_parse`'s ([v5health.h](../../../src/v5health/v5health.h));
`v5super` and `v5logd` write it through `v5_incident_intake`, `S05v5logd`
with one `printf`; the `health_intake` scenario in
[test_p2_services.py](../../../tests/unit/test_p2_services.py) is the behaviour
under the real binary. What a crash looks like in the log itself is
[logging](../../reference/logging.md).

## The verbs, their budgets and their cooldown

Exactly three, per rule 6: `none`, `restart:<service>` (through the
supervisor socket, inside `verb_budget` n/window), and `withdraw:<set>` - a
render, not an action: the plane sets `health.withdraw.<set>=<id>` on the
bus when the check is down and deletes it on recovery, so a consumer that
derives an address or a route from the fact retracts it by construction. A
row with `excludes=upstream` sets `health.exempt.upstream` the same way
(R3.4). **There is no dial** - a redial belongs to the modem chain and its
attempt counter.

The cooldown is structural: verbs fire only on a committed transition into
`down`, so a verb cannot re-fire until the check has recovered and fallen
again, and the budget window bounds even that. When a budget is spent the
plane publishes `health.verb_exhausted` (a count) and keeps reporting.

## What the plane publishes

`health.check.<id>` per check, `health.overall`, `health.count.{ok,
degraded,down,unknown}`, `health.state_age_ms`, `health.disk` /
`health.free_bytes` (from the `data.free` row - the
free-space contract [storage-budget.md](../../reference/storage-budget.md) names), and
`health.verb_exhausted`. Two facts have generation-gated semantics
([ADR-0033](../adr/0033-generation-gated-snapshot.md)):

- `health.state_age_ms` is whole seconds since the state plane last answered
  a `DUMP` - `0` while it answers, `3600000` when it does not - not the
  birth time of `state.json`. A state that has not changed is not stale.
- there is no `health.state_generation` on the bus: that fact would publish
  the generation of the parsed snapshot, every change of it would bump the
  live generation ahead of what it describes, and the gate would never go
  quiet. The number lives in `health.json`.

The file view is `/run/v5/health.json`, schema
`v5.health.v2`: per check `{kind, level, value, since_ms, sev, verb,
verb_exhausted, budget, detail}`, plus `counts` so a display can render
"1 unknown" instead of guessing, and the ops telemetry `state.parses` /
`roster.scans` - how many full snapshot re-parses and `/proc` walks the
plane has done, the counters an idle-box question gets answered with. A
restart **seeds**: every check takes its
current value, one `plane.started` row is written, and no transition, verb
or marker is replayed (rule 10).

**Assembly masking refines the seed - and it is bounded:** a check that has
never held a real value (ok or degraded) cannot be `down` *while the plane is
assembling* - a sibling the supervisor has not spawned yet, a producer whose
marker has not landed, a oneshot still running - it reads `unknown`, and its
first real value settles silently (the plane assembling is not an incident). A
check that has been real goes down honestly, however soon after the start;
landing straight from unknown into `down` is a real fault and is recorded.
This is what keeps every boot from writing a recovery row for each
late-spawning service, without a wall-clock grace that the box cannot keep.

**The window is the row's own dwell, counted from the plane's start, and that
bound is the 2026-11-18 fix.** Unbounded, the mask was a latch: a plane that
restarted while a producer was *already* failing read `unknown` for ever:
no ledger row was ever written, and the same fact was judged `down` by the
instance before the restart. Past the window
the honest value commits and is recorded. A one-shot query (`v5health
--once`) never masks: it has no assembly to hide behind. The evidence is the
2026-11-17 soak ([investigation](../../investigations/health-verdict-flap.md)),
and the regression is `tests/unit/p2_scenarios.py`'s `health_verdict`.

**A row that has never been real is sampled at the plane's tick, not at its
cadence - the 2026-11-19 fix.** The cadence is the producer's promise, and the
plane uses it as the period it *looks* at that row; a fact that lands a second
after a cadence tick then stays invisible for a whole cadence, on top of the
dwell it has yet to serve. On a boot that is the whole convergence time:
`uplink.login` and `time.sync` read one-shot facts published by scripts that
run before the plane exists, and a 60 s cadence charged 60 s for arriving 300 ms
late (`overall` ok at 276-278 s of uptime where the floor was 215 s, measured
over eleven drills on 2026-11-19). So while a row has never held a real value - and only inside its
assembly window - it is re-read every `V5_HEALTH_ASSEMBLY_TICK_MS` (1 s); the
cadence resumes with the first real value or with the end of the window, and a
row that has been real is never sampled faster. The dwell is untouched: this
changes when the plane *looks*, never how long a value must hold
([`v5_health_sample_gap_ms`](../../../src/v5health/v5health_core.c)).

**`eq:` and the plane's own four words.** A `claim` row compares the fact's
string with its expectation, with one reservation: `ok`, `degraded`, `down`
and `unknown` are the plane's vocabulary and mean exactly what they say. A
producer that publishes `unknown` is saying "I have no claim" - it is not
saying "the string is not `up`, so fail". Producers need that word: the
arbiter publishes `network.wire_probe=unknown` when the wire has no address
to probe from, and `v5uplink` publishes `uplink.wan.state=unknown` for a box with
no operator login configured (`absent` on disk, "no claim" on the bus).
Before the rule, both read `down` - the rows' own comments promised the
opposite - so a red row could appear with nothing measured behind it at all.

## The coverage gate

`make check` runs `healthcheck.py`; `make health-coverage` writes
`out/health/coverage.tsv` - every manifest service, the init-respawned
supervisor, and every registry process row with what supervises it (R4.1 as
a build artifact, not a claim).

## Not decided here, not yet

- `event:` rows have a syntax and a gate rule, but no listener in this
  build; a row that declares one reads `unknown` until the listener lands
  with its producer.
- `bearer.path`'s threshold: the idle side is now measured - through a
  7-hour soak (2026-11-17, readings hourly plus quiet stretches of tens of
  minutes) the pair check read `unknown` on idle and `ok` under traffic,
  never `down`; the throughput side still needs real load before the
  120 s window is called final.
- No initial row emits `degraded`; the value exists per the fold, waiting
  for the first threshold pair that needs it.
- **The fold is worst-wins, so one row can speak for the box** - and on
  2026-11-17 it did, twice, both by design: a carriered wire that stopped
  answering reads `uplink.wire down`, which carries `overall: down` while the
  bearer is carrying traffic, and a path drill that drops the wire for a minute
  leaves `time.sync` at `unknown` (SNTP cannot step without it) for about four
  minutes after the wire is back. A reader who wants "is the box serving" must
  read the rows, not the fold; the plane's own record of the decision is the row
  transition, which is why the probe's `uplink.wire` exists even though
  `v5netd` logs nothing durable.
- **An L3 row's `unknown` is a non-claim, not a fold input** (2026-11-21, audit
  A15): `bearer.path` is unknown whenever the standby bearer is idle, and the
  device read `overall: unknown` for ever on a healthy box (34 ok / 0 down / 1
  unknown). An L3 unknown therefore contributes `ok` to the top signal; L1/L2
  unknowns still fold to `unknown`, because silence in the control plane is a
  defect rather than a non-claim. `health.count.unknown` still counts every
  unknown, so a display keeps its "1 unknown"
  ([ADR-0018](../../adr/0018-health-plane.md) section 3 amendment).
- The **hardware watchdog is fed by `v5wdog`, in two stages** (2026-12-02,
  [ADR-0050](../../adr/0050-dual-v5-ab-slots.md); built after
  [the audit](../../investigations/ab-slot-serial-free-audit-2026-12-02.md) of
  that day found the first stage missing). The **boot stage**
  (`v5wdog --boot-stage`) is started at the top of `rcS`, before `/data`, and
  kicks the dog every 5 s while `rcS` runs. When `rcS` returns it hands the
  device over; when its 180 s budget is spent it lets go instead. Either way
  it closes without the `V` magic, so the dog stays armed: a hung `rcS` is
  reset 31 s after the budget and `TRY` advances towards the peer slot. The
  **supervised stage** (the row above) takes the device once `rcS` has
  returned and feeds only while its three signals answer; after the 120 s
  grace, three failed intervals withhold the kick. It writes `V` on a
  graceful stop, so a reboot is not reset on the way down. Both stages put
  what they decided into the kernel log as well as the supervisor's: on
  this board a watchdog reset leaves no panic (the `mtk_wdt` device node has
  no interrupt, so there is no pretimeout), and the `console-ramoops` record
  `S05v5logd` archives to `/data/v5/crash/` is where the reason is read after
  the reset. The stages
  are proved with the real binary on the host
  (`tests/c/wdog_stage_test.c`); the reset of a hung `rcS` on the box is
  open item 1 of the audit. A hang can be requested for that drill: `rcS`
  blocks for up to five minutes when `/data/v5/run/boot-hang` names a
  number of boots, at most four, and drops the request on a boot that
  cannot prove the peer slot is under its `TRY` limit ([recovery
  runbook](../../runbooks/recovery.md), section 1.1).
- **The fan has a ladder of its own, `v5fan` (2026-12-03).** Until then the
  fan ran at the duty the kernel boots it at - `pwm1` 100, about 2570 rpm at
  43 C idle as at any other temperature - because the device tree keeps
  `pwm-fan` out of the thermal governor (`soc_max`'s four `fan_*` trips bind
  no cooling device; the vendor drove the fan from a userspace controller
  that is not carried). `v5fan` is the fan's only writer: every 5 s it reads
  `soc_max`, puts the fan on the ladder's level and reads the duty back.
  Levels 1 to 5 are the vendor's table, which V4 ran for its whole life
  (`fan_mgr` v1.7); 6 and 7 were measured and added on 2026-12-03, because
  nothing else slows this SoC before its 115 C shutdown and the fan had a
  third more to give than the ladder ever asked for. `fan_core.c` holds it:

  | level | duty (`pwm1`) | entered at | tachometer, V5 kernel (2026-12-03) |
  |---:|---:|---|---|
  | 0 | 0 | below 52 C | stops within 3 s |
  | 1 | 60 | 55 C | about 1900 rpm |
  | 2 | 85 | 61 C | about 2330 rpm |
  | 3 | 105 | 67 C | about 2680 rpm |
  | 4 | 130 | 73 C | about 3080 rpm |
  | 5 | 140 | 79 C | about 3240 rpm |
  | 6 | 180 | 85 C | about 3850 rpm |
  | 7 | 230 | 91 C | about 4500 rpm; also where no reading goes |

  The tach read 6 to 14 % lower on V4's own node (1663 to 3046 rpm for
  levels 1 to 5). The duty never reaches 254: there the tach reads 0 within
  three seconds (V4 saw the same at 255) and whether the rotor stops or the
  tach goes blind was not measured. A level holds until the temperature falls
  3 C below its entry; `silent` (`/data/v5/etc/fan.conf`, `mode=silent`)
  raises every threshold by 6 C. No reading of `soc_max` is the top level,
  never off - a cooling part must not stall silently (V4, `fan_mgr` v1.7).
  A clean stop writes the kernel's boot duty (100) back. **There is no
  kick.** The vendor's controller stopped the fan for three seconds before
  every change of level and V4 copied it; on this kernel a direct write is
  followed within five seconds and the fan starts from rest at 60 within
  two (4 of 4 starts), so `v5fan` writes the duty and nothing else.
  **Walked on the box (2026-12-03).** The same binary, run from `/data` on
  `alpha.43.dev.3` against a scripted `soc_max`, took the real fan up all
  eight levels and down again - 22 level changes in its log, each the one
  the table asks for, each followed by the real tach within five seconds
  and with no stop between two speeds: the hysteresis (88.5 C still level 7,
  87 C level 6 ... 53.5 C still level 1), a missing reading to level 7
  within two seconds, off at 51.9 C, and a start from rest at 56 C. The
  board does not get that hot from its CPUs: with the fan off, four cores
  of busy shell warmed `soc_max` from 43.3 to 47.2 C in three minutes and
  four of `/dev/urandom` to 52.0 C in nine, still rising - level 0
  throughout, so the upper levels were walked by the script and not by
  heat. **The first level needs no load: an idle box cycles it by itself**
  (measured on `alpha.43.dev.4`, 2026-12-03 12:44Z, nine minutes, the
  daemon's own log): on at 55.0 C, about two minutes at duty 60 (about
  1860 rpm) taking `soc_max` to 51.9 C, then about four minutes off and
  back to 55 C. Where the boot duty held the SoC at 43 C, an idle box under
  `v5fan` lives between 52 and 55 C.
  Nothing throttles on this board besides the fan: `cpufreq` and `devfreq`
  are not registered, so the two passive trips at 95 C bind nothing, and the
  critical trip at 115 C is the kernel's shutdown. Evidence
  (local workstation capture) (`measure-1.txt` the duties,
  `drill-1.txt`, `walk-1.txt`) and (local workstation capture)
  (`idle-cycle.txt`, the deploy and its audit).
- `v5super` has a feeder of its own - `--watchdog`, or the
  `/run/v5/watchdog.enable` marker; feeds from its poll loop (<= 200 ms) and
  disarms with the `V` magic on a clean stop (drilled 2026-11-17: armed
  60 s, fed 20+ s, clean disarm, no reset -
  [the bringup page](../../investigations/hw-surface-bringup.md)). Nothing in
  the image enables it, and it is not the box's watchdog.

  **The watchdog is not the box's only automatic reset.** Since 2026-11-25 a
  completed boot arms the kernel's panic path as well (`hung_task_panic` at
  120 s, soft and hard lockup panics; [ADR-0042](../../adr/0042-completed-boot-arms-reset.md)),
  because a D-state wedge can leave `v5super` answering a probe while its
  work never finishes.
- The panel policy (`v5led`): each lamp says what its own verdict says, and
  **no lamp carries the fold** (2026-12-01). The wifi lamp is the AP's: lit
  while `wifi.ap` is `ok`, dark while it is `down`, and where the plane is
  silent - no verdict yet, or the prober has not answered - the AP netdev's
  IFF_UP stands in; each change is one line, `wifi on->off wifi.ap=down
  ap-mld0=up health=ok`. Until 2026-12-01 the lamp was also the panel's only
  beacon and blinked while `health.overall` was `down`, whatever row had
  said it: on a box serving through the wire, a card pulled for a test
  blinked "WiFi" for 4 min 5 s and again for 41 s while the WiFi clients
  noticed nothing - 25 s after the 4G/5G columns had gone red for the same
  card ([hw-surface-bringup](../../investigations/hw-surface-bringup.md), the
  fifth report). The Lead's decision: a box whose uplink is down still
  serves its WiFi clients, and the lamp is theirs. A fault is read where it
  has a lamp of its own - no data plane is red on both signal columns, a
  wire egress that is down is a dark WAN lamp - and everywhere in
  `health.json` and the incident ledger; a row with no lamp of its own (a
  dead `v5webd`, a full disk) shows on the panel no longer.
  The signal columns say one thing - **is the data plane there, and how good
  is it**:
  **red** means no data plane. Two facts can say it: `modem.sim` is
  `absent` or `locked` (the card's own answer from `AT+CPIN?`), or
  `modem.data_if_up=0`. SIM absence outranks a stale bearer and reds at once:
  pulling the card leaves the old `wwan0` address behind, so `data_if_up` can
  still read 1 while there is no data plane (2026-11-23). A registration fact
  cannot overrule a live bearer, and a `reg=none` read beside a live bearer is
  a contradiction that paints *amber*, not red - the reports say `none`,
  `searching` or `denied` for seconds while a cell is re-selected, and on
  2026-11-18 that reddened a panel on a box passing traffic (the three words
  are read alike since 2026-12-03, when the fact stopped being COPS-based). With
  no bearer claim at all, such a `reg` is the
  only evidence there is and it still reds. Red lights *both* columns because
  the radio carrying nothing is beside the point;
  **green/amber** are the quality bands
  while the box is online (`AT+CSQ` >= 20 green, >= 12 amber, else amber - a
  working link is never red); the column follows `modem.act` (>= 11 = NR).
  **An unknown reading is dark, never red**: CSQ 99 ("not known or not
  detectable") and any out-of-range number are no reading at all. A worse
  colour has to hold for 15 s (three 5 s samples) before the panel believes
  it, good news lands at once, an absent fact goes dark at once, and green is
  given up only at CSQ 17 - so a box sitting on the 20/19 edge does not paint
  two colours. The front panel's top lamp - `LED-WAN` in
  [board-io-registry](../../reference/board-io-registry.md), the channel `5g_evb_voice` - is a
  separate claim: it is lit only when `network.path` is `ethernet` (or `split`) and
  `network.wire_probe=up`; a cellular-only path, a down/unknown probe, or an
  absent fact leaves it dark. The 5G DT labels are historical names, not
  colours: physical order is green (`5g-good`), orange (`5g-bad`), red
  (`5g-fair`), and `v5led` maps logical amber/red to the matching channel.
  The panel publishes its own verdict as `led.signal`
  (`dark|red|amber|green`) **and the reason behind it as `led.why`**
  (`none|no_fact|sim_not_ready|no_bearer|not_registered|reg_conflict|
  no_rssi|quality|hysteresis`), and writes one `info` line to the log per
  colour change naming every input that decided it (`reg`, `sim`,
  `data_if_up`, `rssi`, `act`, `health.overall`) - that is what a drill
  reads instead of poking brightness files. A verdict without a reason is a verdict nobody can audit: the panel
  showed red on 2026-11-18 with no reason on the bus and no transition in any
  log, and it could not be attributed afterwards. A richer display (per-check detail, a GUI) is R2.3/R2.4 and
  open.
