# P3 network skeleton

Scope: the P3 data-plane skeleton (P3.1-P3.6 partial), built and verified on
the host, ready for device verification in the night window. It is not a
finished M3 data plane: IPv6 RA/DHCPv6 (P3.4), the GUI page (P3.7), the 24h
regression (P3.8) and the uplink socket freeze (P3.9) remain open.

## 1. Components

| binary | source | owns | writes | notes |
|---|---|---|---|---|
| `v5netd` | `src/v5netd` | interfaces, addresses, routes, rules | NETLINK_ROUTE, status socket | raw rtnetlink, no libmnl, no netifd |
| `v5nft` | `src/v5nft` | nftables tables/chains/rules | `nft -f` transaction | wraps `nft(8)`, see section 6 |
| `v5dhcp` | `src/v5dhcp` | DHCP/DNS configuration | `dnsmasq.conf` + SIGHUP | dnsmasq process is supervised elsewhere |
| `v5wan` | `src/v5wan` | uplink selection policy | active-uplink plan file | never writes netlink |

Shared code: `src/v5netd/netjson.c` (strict JSON DOM + writer) and
`src/common/v5util.c` (POSIX helpers). `nl.c` and `netmodel.c` are the
netlink and planner layers used by `v5netd`.

## 2. Single-writer boundary

The architecture rule is "one writer per domain". The boundary is enforced by
construction, not by convention:

1. `v5netd` is the only process that opens NETLINK_ROUTE for writing. No other
   V5 component calls `RTM_NEWLINK`, `RTM_NEWADDR`, `RTM_NEWROUTE` or
   `RTM_NEWRULE`.
2. `v5wan` publishes intent as an atomic plan file
   (`/data/v5/run/wan-plan.json`, tmp+fsync+rename) and `v5netd` consumes it
   through `--wan-plan`. `v5wan` never opens a netlink socket.
3. `v5nft` owns the nftables namespace, i.e. one table per model; it never
   touches addresses or routes. `v5netd` never writes nftables.
4. `v5modemd` will own `ccmni` links; it will publish link facts and ask
   `v5netd` for addresses/MTU/routes (P5.6).
5. `v5wifi` will own the WiFi netdev and hostapd; `v5netd` owns the bridge and
   guest VLAN membership.
6. There is no netifd, no `uci`, no `ip` or `iptables` shell-out anywhere in the
   four binaries. `tests/unit/test_p3net.py` asserts the absence of
   `system(`, `popen(`, `iptables` and `uci` in these sources.

### Ownership markers

Reconciliation must never delete something it does not own. Three markers
make ownership decidable:

| object | marker | reap rule |
|---|---|---|
| route | `rtm_protocol = 200` (`V5_RTPROT`) | only proto-200 unicast routes outside table 255 are removed |
| rule | priority inside `rule_range` (default 1000..1999) | only rules in that window are removed; kernel 0/32766/32767 are untouched |
| address | `IFA_F_PERMANENT`, declared interface scope | dynamic (DHCP), IPv6 link-local and `169.254/16` addresses are never removed |
| link | kind in {dummy, veth, bridge, vlan} | physical devices are never created or deleted; stale-link reaping is opt-in |
| sysctl | explicit key list under `sysctls` | only `net.*` keys declared in the model are written; nothing else is touched |

Protocol 200 renders as `proto 200` in `ip route` (it is absent from
iproute2's `rt_protos` table), so a kernel dump shows which routes belong to
V5 without consulting a database.

## 3. Declarative models

Four JSON documents under `configs/net` (see `configs/net/README.md` for the
field-by-field schema):

- `net.json` (`v5.net.v1`) - device interfaces, addresses, routes, rules.
- `lab-netns.json` - the host verification model (bridge, veth, VLAN, dummy).
- `nft.json` (`v5.nft.v1`) - zones, default-drop policy, NAT, port forwards.
- `dhcp.json` (`v5.dhcp.v1`) - pools, static leases, dual upstream.
- `wan.json` (`v5.wan.v1`) - uplink profiles, fwmark/tables, probe policy.

The C parsers are strict about types and cross-references (interface must be
declared, master must be a declared bridge, VLAN needs a parent and an id in
1..4094, address must belong to a declared interface, route needs a gateway or
a device, rule priorities must sit inside the owned window).

## 4. v5netd

### Apply model

`desired state` (model) is compared with `actual state` (a full dump of
links/addrs/routes/rules) to produce an ordered plan. Nothing is written unless
the plan is non-empty, and the plan is re-derived after applying so that
"converged" is a measured fact rather than a claim:

```
read state -> build plan -> (empty? done) -> apply ops -> re-read state -> rebuild plan -> residual
```

Plan order: rule delete, route delete, address delete, link delete, link add,
enslave, link set (up/MTU), address add, route upsert, rule add.

Every operation is idempotent: links are created with `NLM_F_EXCL` and an
existing name is reported as a conflict instead of being recreated; addresses
use exclusive add after an explicit miss check; routes use
`NLM_F_CREATE|NLM_F_REPLACE` so an existing entry is taken over in place;
rules are replaced by delete+add only when the priority slot is occupied by a
different table/mark.

### CLI and status

```text
v5netd run|apply|plan|dump|status|validate|version
        --config PATH --socket PATH --state-dir DIR --state-socket PATH --wan-plan PATH
```

`plan`, `dump` and `validate` do not need privileges; `apply` and `run` need
CAP_NET_ADMIN. The status socket (`/run/v5netd.sock`, line protocol) accepts
`PING`, `STATUS`, `DUMP`, `PLAN`, `APPLY`, `RELOAD`, `VERSION`, `QUIT`. JSON
replies are framed as `OK <bytes>\n<json>`, mirroring the v5state socket style.
`STATUS` reports generation, last apply time, residual op count, converged flag,
desired/actual counts, ownership switches and the last apply errors. With
`--state-socket` the daemon also publishes `network.converged`,
`network.generation`, `network.ops_last`, `network.links` and
`network.updated_at` facts to v5state.

> **Correction 2026-11-17 (first device run).** Publishing five facts in one
> batch silently delivered only the first: v5state answers every `SET` line and
> drops the connection when a reply cannot be written, so a client that wrote
> all five and closed lost four of them. `publish_facts()` now signals EOF and
> drains the replies, and all five facts are measured on the bus. The same run
> found the binary's default config path (`/etc/v5/net.json`) disagreeing with
> the image layout (`/etc/v5/net/net.json`) and `status` requiring a model it
> never uses; both are fixed. See
> [netd-device-adoption](netd-device-adoption.md).

`SIGHUP` reloads the model; a rejected reload keeps the previous model and
records the rejection in the status error string.

### Sysctls

Forwarding and a few netfilter knobs are sysctls, not netlink objects, so the
model may carry an explicit `sysctls` map (keys must start with `net.`; values
are single tokens). v5netd reads each key, writes only on a difference, reads
back to verify, and reports `total/drift/applied/failed` in status. A second
read-only pass after the write makes `drift` describe the state after apply, so
"converged" cannot be faked by the write itself. Host tests point
`--sysctl-root` at a temporary tree instead of `/proc/sys`.

### Netlink coverage

Link kinds: physical (never created), dummy, veth (peer created inside
`VETH_INFO_PEER`), bridge, VLAN (`IFLA_LINK` + `IFLA_INFO_DATA/IFLA_VLAN_ID`).
Link settings: up/down, MTU, master (bridge membership). Addresses: IPv4/IPv6
add and delete, `IFA_F_PERMANENT` and `IFA_F_NOPREFIXROUTE` per address
(`prefix_route: true` is the default so kernel connected routes appear exactly
as `ip` would create them). Routes: IPv4/IPv6, table (with `RTA_TABLE` above
255), metric, gateway, device. Rules: family, priority, table, fwmark/mask.

## 5. v5nft

Model to ruleset: `table inet v5` with `input` (policy drop), `forward`
(policy drop), `output` (policy accept) and, when NAT is used, `srcnat`
(postrouting) and `dstnat` (prerouting). Rendering order is deterministic:

1. input: `lo` accept, established/related accept, invalid drop, one rule per
   zone interface and allowed service (`dhcp`, `dns`, `ssh`, `http`, `https`,
   `icmp`, `ntp`, `mdns`, `all`, or `tcp/PORT`/`udp/PORT`).
2. forward: established/related accept, invalid drop, explicit isolation drops
   for every `isolate` pair, then one accept per `forward_to` pair. Default
   deny means an omitted pair is unreachable.
3. NAT: `masquerade` on zone interfaces, `dnat ip|ip6 to` for port forwards.
   The family keyword is required inside an `inet` table (nft 1.0.9 rejects
   the bare form).

```text
v5nft check|render|diff|apply|status|version
       --config PATH --nft PATH --ruleset PATH
```

`apply` writes the staged file, asks `nft` whether the table currently exists,
composes either `delete table ...` + `table ...` or just the table, and feeds
the file to `nft -f` as a single transaction (atomic, no window without rules).
It then re-lists the table and reports the diff.

`diff` compares the rendered ruleset with `nft list table inet v5` after both
sides pass the same normalizer (whitespace, trailing `;`), and reports missing
and extra chains, policy changes, missing and extra rules. This is a structural
text diff, not a semantic nft AST comparison; it is intentionally insensitive to
cosmetic ordering and formatting but cannot prove semantic equivalence of two
differently written expressions.

Why wrap the binary: V5 binaries are musl-static and do not vendor
libnftables/libnftnl/libmnl, and the nftables kernel ABI is not something to
hand-roll. The wrapper uses a fixed argv and never a shell. When `nft` is
absent the tool exits 3 with `"blocker":"nft-binary-missing"` and the render is
still available for review.

## 6. v5dhcp

Generates `dnsmasq.conf` from the model: `no-resolv`, `domain-needed`,
`bogus-priv`, `bind-dynamic`, `local=/<domain>/`, one `interface=`, one
`server=` per upstream plus `all-servers` for dual upstream, one tagged
`dhcp-range` per pool, tagged `dhcp-option` 3/6/15, and `dhcp-host` entries for
static leases. Validation happens twice: the model parser rejects addresses
outside the subnet, ranges that include the network/broadcast address, static
leases inside the dynamic range, duplicate MAC/IP, bad lease times, and pools
that share a subnet; then `dnsmasq --test --conf-file=...` validates the
rendered file. `apply` creates the conf-dir, writes atomically
(tmp+fsync+rename) and optionally sends SIGHUP to a pid file. Process
supervision belongs to v5super.


## 6b. The v6 half, and what the syntax check found (2026-11-17)

`v5dhcp` gained a second pool family instead of a second generator: a pool with
`"family": "ipv6"` is the LAN's ULA and renders one of two forms -

```
dhcp-range=set:lan6,::,constructor:br-lan,slaac    # RA + SLAAC + RDNSS (default)
dhcp-range=set:st,fd00:9::100,fd00:9::200,64,12h   # stateful, M-flag (mode: stateful)
```

with `enable-ra` once, `ra-param=<iface>,high,60,<ra_lifetime>` for the slaac
form, and `dhcp-option=tag:<name>,option6:dns-server,[<addr>]` for DNS. The
model validates what dnsmasq cannot: prefix 48..64, a slaac pool takes no range
at all (dnsmasq derives it from the interface), a stateful range must sit inside
its prefix, and the dns list must be v6.

SLAAC is the default on purpose. It is the only address configuration Android
performs, it needs no DHCPv6 lease state, and RDNSS carries the DNS server in
the RA itself. A stateful range stays available for clients that want one.

**Two defects came out of running the shipped model through `dnsmasq --test`**,
which is what `v5dhcp apply` does on the device:

- the renderer wrote hardware addresses the way the model spells them
  (`02-00-00-00-00-01`), and dnsmasq reads that as a *hostname*: every
  `dhcp-host` line with a static lease made the whole file invalid
  (`DHCP host has multiple names`). The renderer now writes the colon form
  whatever the model says. Nothing had caught it because BusyBox `udhcpd` was
  the server and the generated file was never parsed by its consumer.
- `user=root` is now explicit: the image has no privilege-drop target, and
  dnsmasq's default lookup of a `dnsmasq` user would fail at startup rather
  than at test time.

## 6c. The resolver hole in the input chain (2026-11-17)

The pools hand the box itself out as the resolver - `dhcp-option 6` for v4,
`option6:dns-server` for v6, and RDNSS in the RA - while the input chain is
default-drop with an allowlist per zone, and the `lan` zone listed `dhcp`,
`ssh`, `http` and `icmp`. So the box advertised an address, answered on it for
its own processes, and dropped every query a client sent. Measured on
`alpha.27.dev.4`: `nslookup www.example.com 192.168.9.1` from the PC timed
out, while `nslookup www.example.com 127.0.0.1` on the box resolved through the
same dnsmasq. The binary, the upstream forwarding and the rendered model were
all correct; the only difference was which interface the query arrived on.

The `lan` zone now declares `dns` (udp and tcp 53) and `dhcpv6` (udp 547).
TCP as well as UDP because a truncated answer is retried over TCP; `dhcpv6`
because a SLAAC pool still answers a stateless DHCPv6 Information-request with
the DNS option it was configured with, and advertising that option while
dropping the port is the same defect one family over.
[test_p3net.py](../../tests/unit/test_p3net.py) now ties the two models
together - every resolver a pool advertises must be an address the box owns,
and the zone carrying that interface must accept the service the advertisement
implies - which is a rule neither model could state alone.

Two `v5dhcp` defects came out of the same pass:

- `status` reported `"conformant":false` with an empty `test` field on a
  healthy box, because only `test` and `apply` ran the syntax check and
  `status` passed "not tested" into a boolean named *conformant*. It now runs
  `dnsmasq --test` against the file the daemon actually loads - writing
  nothing, so a query cannot change the box - and names a missing config in
  `test` instead of leaving it blank.
- the model's default `--config` path was `/etc/v5/dhcp.json` while the image
  installs `/etc/v5/net/dhcp.json`, so a bare `v5dhcp status` on the box exited
  with "No such file or directory". `S35lan` always passed the path explicitly,
  which is why no boot ever showed it.

## 7. v5wan

Per profile: device, gateway, table, fwmark, metric, priority and a probe
(`dns` = DNS query to port 53, `tcp` = non-blocking connect, `icmp` = raw echo
when CAP_NET_RAW exists). The state machine applies rise/fail thresholds per
profile, selects the lowest priority value among healthy profiles, and keeps a
healthy incumbent for `stickiness_ms` before allowing a better profile to take
over. The decision is published as:

```json
{"schema":"v5.wan.plan.v1","active":"wan1","generated_at":"...","stickiness_ms":30000,
 "profiles":[{"name":"wan1","state":"up","priority":1}],
 "routes":[{"family":"ipv4","dst":"default","gateway":"192.168.1.1","device":"eth0","table":100,"metric":10},
           {"family":"ipv4","dst":"default","gateway":"192.168.1.1","device":"eth0","table":254,"metric":10}],
 "rules":[{"family":"ipv4","priority":1100,"table":100,"fwmark":256,"fwmask":4294967295}]}
```

`v5netd --wan-plan` merges these routes/rules into the model, so a failover
becomes a normal reconcile transaction: the new default route and the fwmark
rule appear together, and the old ones are reaped by the ownership rules.
Traffic marking itself is an nftables concern (`meta mark set`) and belongs to
the next firewall iteration; the policy tables and rules are in place.

## 8. Host verification

All commands run in WSL Ubuntu 24.04 in a disposable network namespace, so the
host network is never touched. Evidence is under (local workstation capture).

| check | command | result |
|---|---|---|
| C logic self-test | `tests/c/p3net_selftest.c` | 219 checks, 0 failures |
| v5netd validate | `v5netd validate --config configs/net/lab-netns.json` | model accepted |
| v5netd apply | fresh netns, lab model | 18 ops, 0 failed, converged |
| v5netd idempotent | second apply | 0 ops, residual 0 |
| v5netd kernel state | `ip link/addr/route/rule` in netns | bridge+veth+VLAN+dummy, 4 addrs, 2 routes, 2 rules |
| v5netd ownership | add a foreign static addr and a proto-200 route, apply | both reaped (OWNERSHIP_ADDR/ROUTE_REAP_OK) |
| v5netd sysctl | temp sysctl tree, `net.ipv4.ip_forward` 0 -> 1 | written, read back, verified; second apply no drift |
| v5nft apply | netns, `configs/net/nft.json` | applied, diff converged |
| v5nft drift | add a rogue rule, `v5nft diff` | not converged, rule reported |
| v5nft repair | `v5nft apply` | converged again |
| v5dhcp render + test | `v5dhcp test --config configs/net/dhcp.json` | dnsmasq 2.91 "syntax check OK" |
| v5wan plan | `v5wan plan --active wan1` | valid plan JSON, table 100 + 254 + rule 1100 |
| v5netd daemon | `v5netd run` in netns + socket client | PING/STATUS/PLAN/APPLY/RELOAD/VERSION/QUIT OK, converged after apply |
| WAN plan merge | `v5netd plan --config net.json --wan-plan wan-plan.json` | table 100 default route and rule 1100 present in the merged plan |
| python model tests | `python3 -m unittest tests.unit.test_p3net` | 13 tests OK |
| Windows CI parity | `python -m unittest discover -s tests/unit` on Windows | 78 tests OK; the C suite runs through WSL and skips with a clear reason when WSL/cc is missing |
| parser fuzz | ASAN/UBSAN, 20000 random/mutated JSON documents | no findings; four use-after-free sites in error paths (schema, family, zone name, port-forward destination, unknown pool) found and fixed |
| sanitizers | ASAN/UBSAN build of all modules + netns apply | clean, converged, no leaks reported |

All four binaries cross-compile with `aarch64-linux-musl-gcc -Os -static
-Wall -Wextra -Werror` into static PIE aarch64 ELF (`tools/build/build_net.sh`).

## 9. Device facts (read-only, 2026-11-08/09)

Collected through the serial broker with read-only batches; raw output is in
(local workstation capture).

- Kernel `6.18.44-v5`, `/proc/modules` empty, no `/lib/modules`.
- `/proc/config.gz` confirms the data plane: `CONFIG_NF_TABLES=y`,
  `CONFIG_NF_TABLES_INET=y`, `CONFIG_NFT_CT/NAT/MASQ=y`, `CONFIG_NF_NAT=y`,
  `CONFIG_NF_CONNTRACK=y`, `CONFIG_BRIDGE=y`, `CONFIG_BRIDGE_VLAN_FILTERING=y`,
  `CONFIG_VLAN_8021Q=y`, `CONFIG_DUMMY=y`, `CONFIG_MACVLAN=y`, `CONFIG_TUN=y`,
  `CONFIG_VETH=y`.
- `/proc/kallsyms` contains `nft_do_chain`, `nft_nat_init`, `nft_masq_init`,
  `nf_nat_masquerade_ipv4`, `dummy_setup`, `veth_newlink`, `br_add_bridge`,
  `register_vlan_dev`, and 648 `nft_` symbols: the feature set is genuinely
  built in, not a module directory artefact.
- Interfaces: `lo`, `eth0`, `eth1`, `dummy0`, `ccmni0..ccmni20`. `eth1` is the
  wired LAN (`192.168.9.1/24`) and has RX=0 because the V5 DTB lacks the AN8855
  DSA node (P1.2 blocker).
- Userspace: BusyBox 1.36.1 with `ip`, `iprule`, `brctl`, `udhcpc`, `dnsd`,
  `udhcpd`; no `nft` and no `dnsmasq` binary in the rootfs; no `iproute2`.
- `/data` is `/dev/mmcblk0p46` (ext4, rw) and already contains unrelated
  legacy files; `/data/v5` has `logs`, `rollback`, `update` only.
- `ip rule show` works (BusyBox) and currently lists only the three default
  rules, so the policy-routing machinery is unused and available.
- The last planned read-only probe (namespace support for a device-side
  `unshare -n` apply, the `unshare` applet, the `ip_forward` value) was
  aborted when COM6 was reserved for the night rootfs flash. Those three facts
  are the first read-only checks to redo after the console is free again.

### 9.1 Device verification on image v2 (2026-11-09)

The four frozen binaries are installed at `/usr/sbin` in image v2 and were
exercised over the serial broker in the read-only window (no p25/p26/p1 writes,
no reboot), on kernel `6.18.44-v5` at uptime 235 s:

| check | result |
|---|---|
| sha256 of the installed binaries | match the frozen aarch64 build exactly |
| `v5netd validate` | model accepted (`v5.net.model.v1`, name device-smoke) |
| `v5netd plan` (smoke) | 15 ops: 9 add, 6 set, 0 del, conflicts 0 |
| `v5netd dump` | kernel link/addr/route/rule state produced (eth1 present) |
| `v5netd apply` | 15 ops, 15 ok, 0 failed, converged, residual 0 |
| created objects | bridge `p3smoke0`, dummy `p3smoke1`, veth pair `p3smoke2/3` (`p3smoke2` enslaved), VLAN 10 `p3smoke10`; 198.18.0.1/24, 198.18.1.1/30, 198.18.10.1/24; route 198.19.0.0/16 table 1999; rule priority 1900 fwmark 0x100 |
| idempotency | second plan converged, 0 ops |
| `v5netd apply` (cleanup) | 4 ops, 4 ok, 0 failed, converged; no `p3smoke*` devices, no 1900 rule, final plan converged |
| non-interference | eth0/eth1/dummy0 untouched; independent post-check sees only lo, ccmni0..20, dummy0, eth0, eth1, table 1999 empty, eth1 still 192.168.9.1/24 |
| `v5nft` | model zones=3, nat=true; render has `table inet v5`, drop policies, masquerade and dnat; status reports `nft-binary-missing` (expected) |
| `v5dhcp` | pools=1; render has the LAN dhcp-range, gateway/DNS options, dual upstream with `all-servers`; status reports `dnsmasq-binary-missing` (expected) |
| `v5wan` | profiles=2; plan is `v5.wan.plan.v1` active wan1 with table 100/254 defaults and rule 1100 |
| bridge enslave | kernel logged `p3smoke0: port 1(p3smoke2) entered blocking/disabled state` |

The rootfs has no `unshare` applet, so the smoke ran in the root namespace with
uniquely named disposable devices instead of a private netns. The smoke model
declares `dummy0` so the reaping pass cannot remove it, and never declares
eth0/eth1 so v5netd cannot touch them.

Final score against the 62-marker matrix: **62/62 PASS**. One capture detail is
worth recording: a `head -c 600` cut the JSON mid-line and killed the producer
with SIGPIPE, so the unterminated partial line was dropped by the transcript
capture even though the bytes reached the serial port (the raw log still holds
the start of the dump). Re-running the same read-only commands with terminated
output (`; echo` and `grep -o`) recovered both markers: dump schema, dump
contains `eth1`, and the real-model plan showing the intended br-lan/br-guest
topology (plan only, never applied on the device).

Evidence: (local workstation capture),
`device-batch1b.txt`, `device-batch2.txt`; scorer
`_local/work/p3-net/analyze_device.py`.

## 10. Blockers and open items

1. **Device apply is verified for v5netd only.** The v2 run proved link/address/
   route/rule create and reap, the plan/apply/verify loop and idempotency on real
   hardware. `v5nft apply` and `v5dhcp apply/test` still cannot run on the
   device because nft and dnsmasq are absent; their model/render/validate paths
   are device-verified and their apply paths are host-verified.
2. **eth1 RX=0.** The DSA node is missing from the V5 DTB (P1.2), so no real
   DHCP/NAT/DNS traffic test from the PC is possible even after staging. The
   fallback is a host netns test plus, later, a veth/bridge smoke test on the
   device once writes are open.
3. **nft and dnsmasq are not in the rootfs.** Staging plan: the V4 analysis
   rootfs has `usr/sbin/nft` (musl dynamic, needs `libnftables.so.1`,
   `libnftnl.so.11`, `libmnl.so.0`, `libjansson.so.4`, `libgcc_s.so.1`) and
   `usr/sbin/dnsmasq` (musl dynamic, needs `libubox`, `libubus`). Because the V5
   rootfs is musl, a staged bundle can work, but it is a P2 package-baseline
   item to build both from source; v5netd itself needs no library at all.
   A qemu-aarch64 check of the V4 binaries against our generated files shows
   dnsmasq 2.89 accepts the DHCP/DNS config but was built `no-DHCPv6` (it
   rejects every RA `dhcp-range` form that dnsmasq 2.91 accepts), so IPv6 RA
   needs a source build; `nft` cannot be smoke-tested under qemu-user because
   its NETLINK_NETFILTER socket is unsupported there, while host nft 1.0.9
   applied the same ruleset successfully.
4. **IPv6 RA/DHCPv6 (P3.4) is not implemented.** The model can carry IPv6
   addresses and routes (verified), but router advertisements, DHCPv6 and ULA
   prefix management are missing.
5. **Sysctl coverage is deliberately small.** v5netd owns an explicit
   `sysctls` map (`net.ipv4.ip_forward` in the device model). `rp_filter`,
   IPv6 `accept_ra`/forwarding policy and netfilter conntrack tuning are not
   modeled yet; they stay image defaults until a later P3 iteration.
6. **Stacked-device deletion cascades.** Deleting a veth end or a VLAN parent
   also removes its peer/child, so a single reconcile can plan two deletes where
   the kernel only needs one and report a spurious ENODEV for the second. The
   device rehearsal hits this on the disposable `p3smoke*` pair; the workaround
   is to delete the cascade child first and let the next reconcile handle the
   rest (the final plan is still converged). Next build fix: treat ENODEV on a
   link delete as "already absent" and succeed.
7. **nft diff is textual.** A semantically identical ruleset written
   differently (sets, intervals, equivalent matches) would report drift. The
   repair path is deterministic (delete+recreate the table), so drift is
   self-healing, but the report can be noisy.
8. **No conntrack/ct-zone tuning, no NAT66, no DMZ chain, no per-client
   accounting** yet; P3.2/P3.6 continue after M3 basics.
9. **v5dhcp does not supervise dnsmasq.** Reload uses SIGHUP to a pid file;
   the process lifecycle belongs to v5super (P2.2 integration).

## 11. Robustness

All four parsers are strict and bounded (fixed-size model arrays, explicit length
checks, no recursion beyond 32 JSON levels). The error paths copy any string
they need out of the parsed document before freeing it, which a fuzz run under
ASAN/UBSAN now exercises: 20000 random and mutation-corrupted documents across
`jparse`, `nm_parse`, `nft_parse`, `dhcp_parse` and `wan_parse` produce no
sanitizer findings. The one bug this found (a schema-mismatch message reading a
freed document string) is fixed in all four parsers.

## 12. Integration with v5super

P2 owns process lifecycle, so the network services are described as `*.svc`
manifests under `rootfs/etc/v5/services` (p2-core's write scope; this section is
the proposed wiring, not a file this task writes). Runtime paths follow the P2
convention: sockets and plans in `/run/v5`, mutable state in `/data/v5`.

```text
# v5netd.svc - the only netlink writer
name = v5netd
exec = /usr/sbin/v5netd
args = run --config /etc/v5/net.json --socket /run/v5/netd.sock --state-dir /data/v5/state --state-socket /run/v5/state.sock --wan-plan /run/v5/wan-plan.json
respawn = always
probe = socket:/run/v5/netd.sock
depends = v5state
required = 1

# v5wan.svc - policy only, publishes the active-uplink plan
name = v5wan
exec = /usr/sbin/v5wan
args = run --config /etc/v5/wan.json --plan /run/v5/wan-plan.json
respawn = always
depends = v5netd
required = 1

# v5nft-apply.svc - one-shot ruleset install; red when nft is missing (exit 3)
name = v5nft-apply
exec = /usr/sbin/v5nft
args = apply --config /etc/v5/nft.json --nft /usr/sbin/nft --ruleset /run/v5/nft.nft
respawn = never
depends = v5netd
required = 0

# v5dhcp-apply.svc - renders and validates dnsmasq.conf before dnsmasq starts
name = v5dhcp-apply
exec = /usr/sbin/v5dhcp
args = apply --config /etc/v5/dhcp.json --out /run/v5/dnsmasq.conf
respawn = never
depends = v5netd
required = 0

# dnsmasq.svc - the long-running DHCP/DNS process (P2 package baseline)
name = dnsmasq
exec = /usr/sbin/dnsmasq
args = --conf-file=/run/v5/dnsmasq.conf --pid-file=/run/v5/dnsmasq.pid
respawn = always
depends = v5dhcp-apply
required = 0
```

Ordering rationale: `v5netd` first because everything else publishes intent to
it, `v5wan` next because its plan feeds the next reconcile, then the one-shot
nft/dhcp appliers, then the long-running dnsmasq. `required = 0` on the nft,
dhcp and dnsmasq units keeps the device bootable while those packages are still
missing; the failure is visible in v5health instead of silently green.

## 13. Reproduction

```text
# host logic tests (no root, no network); the C part builds via
# tests/unit/c/run_p3net_tests.sh, inside WSL on Windows
python3 -m unittest tests.unit.test_p3net -v

# build for the device
PATH=/root/aarch64-linux-musl-cross/bin:$PATH sh tools/build/build_net.sh

# host data-plane verification in a disposable network namespace
sh _local/build/p3/netns_check.sh _local/build/p3/v5netd configs/net/lab-netns.json
```

The netns helper is an experimental host script kept under `_local`; only the
build script and the unit tests are tracked.
