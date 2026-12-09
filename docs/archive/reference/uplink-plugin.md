# The uplink plugin: what V5 runs, and what it will believe

> **Superseded 2026-12-05.** This page is the historical record of the
> ADR-0019 runtime - `uplink.conf`, `AUTHD_CMD` and the root-executed
> program - which shipped from alpha.27 until alpha.43.dev.11. The root
> program is deleted: `AUTHD_CMD` is no longer read or executed. The
> decisions now are [ADR-0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md)
> and [ADR-0055](../../adr/0055-address-controls-are-a-trial.md); the runtime
> is [../../reference/uplink-plugin-design.md](../../reference/uplink-plugin-design.md), and the document,
> controls and page are [../../reference/uplink-links-design.md](../../reference/uplink-links-design.md).
> The measurements below stay as evidence for the plan's rules, which did
> not change.

**Conclusion (historical):** the operator's uplink login was a program under
`/data/v5/plugins/`, run bounded with no shell and no arguments, believed only
as far as one JSON object on its stdout. What it asked for reached the kernel
through `v5netd` and nothing else. [ADR-0019](../adr/0019-uplink-plugin-boundary.md)
decided that; [the frozen names](uplink-socket.md) were `uplink.conf`,
`AUTHD_CMD`, `uplink_*` and `plugins.js`. The plan's rules survived the
replacement unchanged; the path that ran a program did not.

## 1. The two files

| path | who owns it | what it says |
|---|---|---|
| `/data/v5/etc/uplink.conf` | the operator, mode 0600 | `AUTHD_CMD` = the hook's name in the plugin directory; `UPLINK_ENABLE=0` turns it off; `UPLINK_INTERVAL` sets the `supervise` cadence. Every other key belongs to the hook, and V5 never reads it. |
| `/data/v5/plugins/<AUTHD_CMD>` | the operator, root-owned, mode 0755, a regular file, no symlink | the program itself. A name that is a path, a symlink, or a file that escapes the directory is refused before anything runs. |

Nothing from the image or the repository is executed, and the repository
contains no credential, hostname or address of any private network
([rule 4](../../../AGENTS.md)).

## 2. How the hook runs

- no arguments, and never a shell: `execve` with a fixed argv;
- a fixed environment: `PATH`, `HOME=/root`, `V5_UPLINK_CONF`;
- a deadline (15 s by default, `--timeout-ms`): at the deadline the process
  group is killed and its output is ignored;
- stdout is the only channel back, capped at 4096 bytes - a hook that prints
  more is refused rather than truncated; stderr is recorded in the audit line's
  reason, never shown as an answer.

## 3. The plan

One JSON object, schema `v5.uplink.plan.v1`, in one of two shapes.

**A network plan** - the login produced an address and a way out:

```json
{"schema":"v5.uplink.plan.v1","address":"203.0.113.10","prefix":24,
 "gateway":"203.0.113.1","metric":100,"note":"free text, logged only"}
```

`address`/`prefix` are optional (a link that already holds an address needs only
the route). `gateway` and `metric` are required, and `v5uplink` refuses:

- an address or gateway that is not a usable IPv4 host address;
- a gateway outside the plan's own subnet;
- an address that overlaps the LAN (`192.168.9.0/24`) or the bearer's subnet;
- a metric outside 1..1000;
- any field it does not know. There is no field for a firewall rule, a table, a
  rule, a second interface or a MAC: the hook describes an address, not a box.

**A session plan** - the protocol authenticates the link itself and has nothing
to install:

```json
{"schema":"v5.uplink.plan.v1","ttl_s":180}
```

`ttl_s` (1..3600) is how long V5 may believe the session is up. A session plan
installs nothing and **removes** a plan left by an earlier round, so a login
that stops refreshing loses the address it once asked for.

## 4. What V5 does with it

1. `v5netd` merges the plan as `--uplink-plan /run/v5/uplink-plan.json`: one
   address on `eth1` and a default route in the main table, through
   `nm_merge_uplink_plan()`. It is the only route writer
   ([ADR-0007](../../adr/0007-network-single-writer.md)).
   The fragment also names `interfaces: ["eth1"]` - the interface the plan
   *owns*, whether or not it fills it. That is what lets a later round take the
   address away again: the model reaps the addresses of an interface it owns but
   does not declare. Measured on `alpha.27.dev.7`: without the list, a removed
   hook left `203.0.113.10/24` standing while its default route was reaped.
2. One audit row per run in `/data/v5/logs/uplink.log`: time, hook, exit code,
   `ok|failed|rejected|absent`, the reason, the note, and whether a plan was
   written. The credential is never a fact here; the run's *result* is.
3. `uplink.state` (`absent|ok|failed|rejected`) goes to the bus through
   `v5state`, and `/run/v5/uplink.state` holds the last run for `v5uplink status`.

## 4a. Which uplink wins, and how V5 notices it stopped

The plan installs the wire; **who carries the box is a policy**
([ADR-0020](../../adr/0020-default-path-arbitration.md)). `S36wan` writes
`/run/v5/wan.policy` from `WAN_PREFER` (`bearer` by default, `wire` for the
uplink) and `v5netd` then owns the bearer's default route: its metric is 1000
while the plan carries an address and 0 when it does not, its gateway is taken
from the kernel dump, and any other default on that device is reaped so a
demotion replaces the incumbent instead of racing it. The policy is watched like
a plan file since [ADR-0021](../../adr/0021-uplink-probe.md), so a live edit lands
on the next reconcile instead of the next boot.

**The plan is not a forwarding test.** A port that is carriered, authenticated
and addressed can still stop forwarding - the switch disabled it, the upstream
dropped the session - and nothing in the plan says so. So the arbiter probes the
one thing it can see from here: `v5netd` sends an ICMP echo every 2000 ms to
the gateway of the plan's default route, on a socket bound to `eth1`
(`SO_BINDTODEVICE`, so an answer cannot come from the bearer), and folds the
answers through the model's thresholds (`arbiter.probe`: 3 losses demote, 3
answers promote). A DOWN verdict counts as the plan's absence: the bearer's
metric returns to 0, the wire keeps its route and its address, and the failback
moves the metric back without a re-login. `unknown` - before the first answer -
keeps the policy, because a boot must not demote a path it has not measured.

The two facts are published on every reconcile tick: `network.path`
(`wire|bearer`, which uplink won) and `network.wire_probe`
(`up|down|unknown`, the first hop's verdict). The registry judges the second as
`uplink.wire` (L3, SEV3).

**Measured on `alpha.28.dev.1` (2026-11-17)** - evidence in
(local workstation capture):

| what happened | measured |
|---|---|
| `prefer=wire` written, no plan write | bearer at metric 1000 in **≤2 s**, lookup on `eth1` (0.9-1.0 ms to the gateway) |
| the wire stops forwarding, carrier unchanged (every `eth1` packet dropped at the box's boundary) | demoted in **5 s**: bearer back at metric 0, lookup on `wwan0`, 60-72 ms |
| forwarding returns | failback in **5 s**, no re-login |
| `prefer=bearer` written | back to the shipped state in **6 s** |

N03 accepts 15 s. The window this replaces was one supervisor interval, 300 s.

## 5. The address before the login (`uplink.pre`)

A hook that has to talk before it authenticates - a web portal, a captive login
page - needs an address on the port, and until dev.10 it never had one:
`S36wan` flushed `eth1`, ran the hook, and installed the operator's address
only afterwards. The plugin's own log said it: `AUTH_IP is not set and eth1 has
no address` (measured 2026-11-17 on the uplink port).

So the order changed. When a hook is configured, the operator's own static or
dhcp path runs **first**, and `/run/v5/wan.pre` records what it installed. That
address is a fallback, not a precondition:

| what the hook did | what the port keeps |
|---|---|
| printed a network plan | the plan's address; `v5netd` owns `eth1` from then on |
| printed a session plan | the operator's address (`uplink.pre` put it there) |
| exited non-zero, or printed nothing | the operator's address, and the plan file is **removed** - not replaced by a withdrawal |
| printed a withdrawal with no `wan.pre` in place | the withdrawal stands, and `v5netd` reaps `eth1` exactly as before |

The rule behind those rows is one sentence: **a withdrawal reaps only what the
plan installed.** `v5uplink` reads the marker before it writes one; with the
marker present it removes the plan file and leaves the port to the boot path. A
hook-only network (no `wan.env`) has no address of the operator's to keep, so
nothing changes there.

The boot log line changed with it. It used to quote the interface before
`v5netd` applied the plan, so every network plan logged `addr=-`; it now quotes
the plan, and says which case it is in:

```
wan: done port=eth1 mode=plugin addr=203.0.113.10/24 gw=203.0.113.1 metric=100 plan=set pre=1
```

`plan=` is `set`, `kept`, `none` or `withdrawn`; `pre=` says whether the
operator's address path ran.

## 6. Fail closed

| what happened | what the uplink looks like |
|---|---|
| no `uplink.conf` | `absent`; the boot script's static or dhcp path runs, exactly as before this feature |
| `UPLINK_ENABLE=0` | `absent`, and any plan from an earlier round is removed |
| hook missing, not executable, a symlink, or owned by someone else | `absent`, with the reason in the audit line |
| hook exits non-zero | `failed`, and the plan becomes a **withdrawal** - or the plan file is removed when the boot path owns the port (section 5) |
| hook prints prose, two objects, or more than 4096 bytes | `rejected`, withdrawal |
| hook prints a plan V5 will not accept | `rejected`, the reason names the field, withdrawal |
| hook hangs | killed at the deadline, `failed` |

A **withdrawal** is the plan a configured hook leaves when it cannot say
anything: the same schema, `interfaces: ["eth1"]`, empty `addresses` and
`routes`. It is not the same thing as no plan at all - a box with no hook owns
nothing, so the boot script's static address is never touched; a box whose hook
went quiet still owns its interface, so the address that hook installed is
reaped in the same reconcile. Measured on `alpha.27.dev.8`: a hook that exits 1
leaves `eth1` unaddressed and `v5netd` converged, one reconcile after the run.
With `uplink.pre` the same failure leaves the port as the operator configured
it, and the audit row says `plan=kept`.

`S36wan` runs the hook once during boot, inside `timeout 20`, and only if
`/data/v5/etc/uplink.conf` exists. A plan owns the uplink - the static address
is not applied beside it; silence falls back to what section 5 left, so a plugin
that breaks costs the uplink its login, never the boot, the LAN or the management
channel.

## 7. Cadence

A protocol whose session expires has to be refreshed, so the image runs
`v5uplink supervise` as a supervised service
([`v5uplink.svc`](../../../rootfs/etc/v5/services/v5uplink.svc), `required = 0`,
after `v5netd` and `v5state`). Three rules keep it quiet and honest:

- **It continues the boot run instead of repeating it.** On start it reads the
  age of `/run/v5/uplink.state` and waits out the rest of the interval, so a
  service start one second after `S36wan` does not log in twice.
- **A session plan sets its own cadence.** `ttl_s` replaces the interval with
  half its lifetime (`uplink_next_wake()`, clamped 15..3600 s), so renewal
  happens before the session dies rather than after.
- **An unchanged plan is not rewritten.** The state row records what was
  published; a round that computes the same address, gateway and metric leaves
  the file alone (`plan=unchanged` in the audit), so a valid login costs no
  reload and no route churn.

`UPLINK_INTERVAL` (default **300 s**, clamped 15..3600) is the operator's
cadence for a network plan. With no operator file nothing runs: when
`uplink.conf` disappears the supervisor withdraws once and then stays quiet,
because a round that only fails every interval would fill the audit log with the
absence of a configuration.

A plan written by any of this is applied **without a signal**: `v5netd` watches
the two plan files' identity on its 15 s tick and reloads the model when one
changes. Before that only `kill -HUP` applied a plan written after boot, which a
timer cannot do (measured 2026-11-17: a hand-written plan sat unapplied until the
HUP).

## 8. What this does not do (yet)

- **The default path is a policy, not a probe.** `WAN_PREFER=wire` in
  `wan.env` lets the wire win while its plan is live
  ([ADR-0020](../../adr/0020-default-path-arbitration.md)); nothing measures which
  path is better, and a dead-but-carriered wire costs up to one supervisor
  interval. Probing both paths is row 28's remaining half.
- **There is no browser surface.** `plugins.js` is a GUI decision (matrix rows
  66-68) and this document is the firmware half only.

## 9. Drilling it

The proof this feature was real was a stub hook, not a real login. **This
recipe is historical**: the path it drives is gone, and `AUTHD_CMD` now
selects nothing. The same failure sequence against the package runner is the
on-box drill of [../../reference/uplink-plugin-design.md](../../reference/uplink-plugin-design.md), section
15.

```sh
mkdir -p /data/v5/plugins
printf '#!/bin/sh\nprintf "%s\\n" "{\"schema\":\"v5.uplink.plan.v1\",\"address\":\"203.0.113.10\",\"prefix\":24,\"gateway\":\"203.0.113.1\",\"metric\":100}"\n' > /data/v5/plugins/drill
chmod 755 /data/v5/plugins/drill
printf 'AUTHD_CMD=drill\n' > /data/v5/etc/uplink.conf
chmod 600 /data/v5/etc/uplink.conf
v5uplink run            # exit 0, /run/v5/uplink-plan.json written, one audit row
v5netd status           # the address and the default route appear as a plan
ip -4 addr show eth1; ip route
```

Then make it fail on purpose (exit 1), point `AUTHD_CMD` at a path, and hang it
with `sleep 60`: each one must end in `failed` or `absent` and leave no plan
behind. The host suite runs all of these against a temp directory:
`tests/unit/c/run_uplink_run_tests.sh` (46 checks), plus the plan contract
(`run_uplink_tests.sh`, 61), `test_image_wan.py` (28) and the planner (`p3net_selftest.c`, 275).

**And once with a real login (2026-11-17).** A plugin written by the operator
authenticated against a live 802.1X deployment on the uplink port - EAP-MD5,
four frames, EAP-Success - and printed the form-A plan from section 3; `v5netd`
installed the address and the default route at the plan's metric
(`converged:` true, `residual_ops: 0`), the first hop answered ICMP and the port
carried internet traffic. A soft reboot repeated the whole thing with nobody at
the board: `S36wan` logged "the hook owns the uplink" at 33 s of boot and
`v5netd` had the plan applied at 35 s. That reading is what proves the boundary
is a boundary and not a simulation; the stub drill above is still what proves
the *failure* paths, because a real authenticator does not fail on request.

## 10. Where the code lives

| file | what it is |
|---|---|
| `src/v5uplink/v5uplink.c` | the runner: config, plugin resolution, bounded `execve`, audit, state, `supervise` |
| `src/v5uplink/uplinkplan.c` | pure: parse, validate and render the plan, and the renewal rule (61 host checks) |
| `src/v5netd/netmodel.c` | `nm_merge_uplink_plan()` (one address plus its route) and `bearer_metric` (ADR-0020) |
| `src/v5netd/v5netd.c` | the plan-file watcher, and the default-path policy it applies |
| `rootfs/etc/rc.d/S36wan` | the boot-time call: the address first, then the hook, then the verdict |
| `rootfs/etc/v5/services/v5uplink.svc` | the supervisor's manifest |
| `/run/v5/wan.policy` | the policy `S36wan` writes and `v5netd` reads (`prefer=`, `bearer=`) |
