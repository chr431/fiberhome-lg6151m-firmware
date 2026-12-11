# v5netd runs on the box: the writer, the MAC, and three defects it found

> **Conclusion.** The declarative model now matches the live kernel to **0 ops
> with 0 conflicts**, and `v5netd` can write a link address - which it could
> not before. Both were measured on the device on 2026-11-17 with the binary
> staged under `/data`; the boot-path wiring (an `rc.d` one-shot, a supervised
> reconciler and two health rows) is in this change but has **not** run from an
> image, because the rootfs is a read-only squashfs. Row 21 stays `partial`
> until a flash proves it. `S35lan` no longer writes those facts behind the
> writer: it asserts them against the kernel, repairs a deviation out loud and
> ends its verdict with `netd=yes|no`.

## Why the model had to adopt before it could write

`configs/net/net.json` described the box since 2026-11-13 but nothing had ever
applied it: matrix row 21 said "v5netd is still not started", and the device path
was three shell scripts. The first thing measured was therefore **agreement**, not
a write: `v5netd plan` against the live kernel produced no operations at all -

```json
{"schema":"v5.net.plan.v1","converged":true,"ops":[],"adds":0,"dels":0,"sets":0,
 "conflicts":0,"warnings":[]}
```

- exactly the property ADR-0007 needs before any script line moves. A model that
  wanted a change here would have been a model that disagreed with the box.

## What the MAC needed, and why it was missing

The bridge's identity is the whole point of `S15netid`: without an explicit
address the kernel takes `br-lan`'s MAC from its lowest member and the LAN
changes identity on every boot. `v5netd` could not write one at all -
`nl_link_set()` carried `IFF_UP`, `IFLA_MTU` and `IFLA_MASTER` only, and
`IFLA_ADDRESS` was parsed in the dump and never written. Three things were
added:

| addition | why |
|---|---|
| `"mac"` on an interface, literal or `netid:<KEY>` | the per-unit identity must not live in git (AGENTS rule 4); `S15netid` derives it and writes `/run/v5/netid.env`, and `v5netd --netid` resolves it at load |
| `nl_link_set_mac()` | `IFLA_ADDRESS` with six octets; refuses multicast, all-zero, and anything that is not six colon-hex octets |
| order 15 in the plan | between the link's creation (10) and its master (20): "setmac then addif" is the order measured on this board, and bringing a link down for the write (`EBUSY` while up, measured 2026-11-13) must happen before it is enslaved |

Measured on the box: a deliberate drift on `eth1` produced exactly one
`link.mac` op, the apply restored the derived address, the plan went back to
empty, and the LAN address, the LAN MAC and the bridge's members were unchanged.
On a throwaway bridge the plan read `link.add` -> `link.mac` -> `link.master`
-> `link.set`, and the address was **still the wanted one after the port
joined** - the property `S35lan:77-98` depends on.

An unresolved `netid:` reference is not a conflict: the reference stays
unresolved, the plan skips it and the interface keeps the kernel's address. A
MAC is an identity, never a prerequisite for the LAN, and a conflict here would
hold `converged` false on a box whose `/run/v5/netid.env` is missing.

## Three defects the device found

Running it is what found them; none was visible from a host test.

1. **The default config path was wrong.** The binary defaulted to
   `/etc/v5/net.json`, the image ships `/etc/v5/net/net.json`. Both the first
   `status` and the planned `S16netd` call would have failed on every boot.
2. **`status` parsed a model it never uses**, so a host without the model got a
   config error instead of the daemon's answer.
3. **A fact batch lost all but the first.** `publish_facts()` wrote five `SET`
   lines and closed the socket; `v5state` answers every line and drops the
   connection when a reply cannot be written, so only `network.converged`
   landed - measured twice, then fixed by `shutdown(SHUT_WR)` + draining. All
   five facts (`converged`, `generation`, `links`, `ops_last`,
   `updated_at`) now appear on the bus.

A fourth finding corrected the model rather than the code: the box already
carries `fd00:9::1/64` on `br-lan` (with its connected route), so the address
stays in the model. Dropping it would have made the first apply delete a live
address, and nothing advertises it yet - no RA, no DHCPv6 - which is why matrix
row 26 is still open.

## The boot path, and why it is a script plus a service

BusyBox init runs `rcS` (`sysinit`) to completion **before** it starts the
`respawn` entry, which is `v5super`. A manifest service therefore comes up
after `S40ssh` - too late to own the LAN address SSH binds. So the boot path is
one-shot and the resident half is a service:

| piece | what it owns | when |
|---|---|---|
| `rootfs/etc/rc.d/S16netd` | one `v5netd apply` of the model (links, addresses, sysctls); logs one line, never fails the boot | after `S15netid`, before `S20wifi`/`S35lan`/`S40ssh` |
| `rootfs/etc/v5/services/v5netd.svc` | the reconcile loop, the status socket, the facts | with `v5super`, `depends = v5state` |
| `configs/health/checks.tsv` | `service.v5netd` and `network.converged` | judged by `v5health` |

`S35lan` owns the AP, DHCP and the nftables transaction. Its bridge lines were
written for a boot that had no writer; the section below is what happened to
them in the same change - promoting a writer is a matrix experiment, one
domain at a time ([substitution protocol](../archive/reference/substitution-protocol.md)).

## S35lan becomes the check, not a second writer

`S35lan` used to write the same five facts behind `S16netd`: it re-derived the
bridge MAC, re-enslaved the port, flushed the member port and re-replaced the
address on **every** boot. Two writers with one fact is a defect even when both
are right - the second one hides the first one's failure, and a netd regression
could not appear in a boot log that logs the same values anyway.

It asserts instead, and repairs only what it finds wrong:

| fact | read from | repair |
|---|---|---|
| the bridge exists | `/sys/class/net/br-lan` | `brctl addbr` |
| the bridge MAC is the netid identity | `/sys/class/net/br-lan/address` vs `/run/v5/netid.env` | link down, then `ip link set address` |
| the member port is enslaved | `/sys/class/net/br-lan/brif/eth0` | `brctl addif` |
| the member port holds no address | `ip -4 addr show eth0` | `ip addr flush` |
| the LAN address is on the bridge | `ip -4 addr show br-lan` | `ip addr replace` |

Three properties make this an assertion rather than a rewritten writer:

- **The witness is the kernel, not netd's report.** A writer grading itself is
  not evidence; sysfs and `ip` are.
- **A repair is loud and it lands in one word.** Each deviation logs
  `lan: FAIL <what> (fallback)`, and the block ends with either
  `lan: verified br-lan=ok mac=ok member=ok portaddr=ok addr=ok netd=yes` or
  `lan: deviations ... netd=no`; the boot verdict repeats it as
  `lan: done ... netd=yes|no`. A boot log is read for that word.
- **No identity is invented.** If `/run/v5/netid.env` carries no `LAN_MAC`, the
  script says so and leaves the bridge MAC alone. The old fallback copied a
  member port's MAC - which is a *new* identity on the wire, the exact defect
  `S15netid` exists to prevent.

Measured on the box 2026-11-17 against a throwaway bridge (`w1br0` over a dummy
port), so the live LAN was never the target: a healthy bridge logged
`verified ... netd=yes` and wrote nothing; a deleted bridge plus a stray
address on the port produced four `(fallback)` lines, repaired every one, read
back correct and ended `deviations ... netd=no`; an empty `netid.env` produced
`mac=missing` with the bridge MAC untouched. The device's own `sh -n` accepted
the file, so the `ip`/`sed`/`[` forms are BusyBox's, not this workstation's
((local workstation capture)).

Writing the test is what found the fourth defect: `S16netd`'s own default was
still `/etc/v5/net.json`, the path that does not exist in the image, so on a
real boot the one-shot would have logged `FAIL ... not readable; the wired
links stay with S35lan` and the writer would never have run. The compiled
default, the script's default and the build's destination are now asserted to
agree in `tests/unit/test_image_netd.py`.

## The boot from an image, and what it found (2026-11-17)

The wiring above was built into `alpha.27.dev.2` and flashed to p26 behind the
plan's sha256 gate (device-side md5 over exactly 13,852,672 B equals the local
file). The first boot of that image is the proof row 21 was waiting for:

    00:00:05 netd: apply converged=true residual=0 ops=8/8 failed=0
    00:00:05 netd: done br-lan=192.168.9.1/24 ports=1
    00:00:21 lan: verified br-lan=ok mac=ok member=ok portaddr=ok addr=ok netd=yes
    00:00:33 lan: done eth0:carrier=1 br=br-lan wifi=ap-mld0 netd=yes

Eight operations, none failed, `residual=0`; the assertion found nothing to
repair in the same boot; the health plane judged 23 rows with `overall: ok`; and
`v5netd status` reported `config=/etc/v5/net/net.json` - the image path, which
is the defect slice A carried a fix for. No FAIL line appears anywhere in the
boot log.

It also found a defect in the health row this change added, and it cost two
restarts of the reconciler before anyone noticed:

- `service.v5netd` observes `proc:v5netd`, and the judge's process observation
  matches **argv[0] exactly**. The daemon's management CLI is the same binary,
  so a single `v5netd status` - the obvious thing to run when the wired side is
  suspected - read as a *second instance*: the row went `ok->down`, its
  `restart:v5netd` verb fired, and `v5super` killed and restarted the daemon.
  Twice, then the verb budget was spent and the row stayed down
  ((local workstation capture)).
- The row's verb is now `none`, and the comment in `configs/health/checks.tsv`
  says why: a false restart costs more than a missed one here, because `v5super`
  respawns an exited process and `network.converged` (staleness 60 s) catches a
  hung one.
- The class is wider than this row. `v5modemd --once` is a documented
  diagnostic, and it would do the same to `service.v5modemd` - a restart of the
  bearer's fact producer. The fix is a **manifest-exact** observation: `v5health`
  learns the `exec`+`args` of each `*.svc` and matches the running cmdline with
  `v5_proc_scan` instead of counting argv[0]. That is the next slice, and it
  must land before an operator is told to run any daemon's `--once` path.

`alpha.27.dev.3` carries the verb change and was flashed the same session; it
boots the same way (`ops=8/8 failed=0`, `verified ... netd=yes`, no FAIL) and
proves the fix: three `v5netd status` calls left the reconciler at **its old
pid**, the row dipped to `unknown` while the clients existed (`matches=2`) and
returned to `ok` on its own once they were gone - no restart, no action.

A third defect surfaced while proving that, and it is in the daemon, not the
plane: **a client of the status socket could block forever.** Three concurrent
`v5netd status` invocations against a daemon that was answering normally left
one client sleeping in `unix_stream_read_generic` for minutes. The cause was
one line of protocol: the daemon answered and *kept the connection open*, while
the CLI read until EOF, so a client that was served still waited for a byte that
never came. A leftover client then read as a second instance in any `proc:` row
until it was killed.

## The fix, and what it retired (2026-11-17, commit `net: serve or close`)

Both halves are now rules with a measurement behind them.

**The socket serves or closes.** One command per connection: the reply is the
whole answer and the daemon closes, so a client's `read()` ends in EOF instead
of waiting for a conversation nobody hosts. Every accepted connection carries a
5 s idle deadline (a client that sends nothing is closed instead of holding a
slot) and a 2 s send/receive timeout (a peer that stops reading cannot stall the
reconciler inside `write()`). The CLI keeps its own 5 s read deadline and exits
**4** with `no reply after 5000 ms` rather than blocking: an operator's probe
fails, it does not hang. Measured end to end by `scenario_netd_socket` in the P2
host suite (`tests/unit/p2_scenarios.py`): PING answers `OK` then EOF, STATUS is
a framed `OK <len>` body, an idle connection is closed at 5002 ms, three
concurrent clients are served in 0.3 ms, and the CLI against a listener that
never answers returns rc 4 at 5124 ms with the daemon still alive.

**The plane stops counting binaries.** `proc:<unit>` is now the unit's
manifest: `exec` + `args` read from `/etc/v5/services/<unit>.svc` and matched
exactly through `v5_proc_roster` (one `/proc` walk for every process row, the
observer attested back into the slot its own cmdline matches). A client of the
same binary is not the unit, so the row can no longer be moved by an operator
probe. `argv0:<token>` survives as an explicitly weaker form for the three CCCI
helpers whose launcher builds their cmdline; the gate refuses it for anything a
manifest already declares, and refuses `proc:` for a unit with no manifest -
which is what retires the `v5modemd --once` hazard recorded above. The cost is
that a process row now depends on the manifests being readable: missing manifest
means `unknown` with the reason in the detail, never a guess.

## Not proven here

- `S35lan`'s DHCP, AP and NFT sections becoming model renderers
  (`v5dhcp`, `v5nft`). The wired half is the model as of this change.

## Evidence

(local workstation capture) - pre-state, the model plan/apply, the
MAC write on `eth1`, the bridge-order experiment, the script's own log lines
and the daemon's facts; MACs are masked in every file, and `manifest.txt`
carries the staged artifacts' SHA-256.
