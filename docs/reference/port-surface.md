# The listening surface: X01 audited on the box (2026-11-18)

> **What this page owns:** the measurement - what listens on the box, socket by
> socket, with the bind address, the owning pid and the rule that admits it -
> and the verdict against gate X01. It does **not** own the requirement: the X01
> cell in [the roadmap](../roadmap.md) is the norm this page tests. It does not
> own the rules either: [configs/net/nft.json](../../configs/net/nft.json) is the
> firewall model and [configs/net/dhcp.json](../../configs/net/dhcp.json) is the
> DHCP/DNS model, rendered by V5 source ([v5nft](../../src/v5nft/nftmodel.c),
> [v5dhcp](../../src/v5dhcp)) and installed at boot by
> [S35lan](../../rootfs/etc/rc.d/S35lan). It does not own the channels -
> [access.md](../access.md) is the access contract and links here for the
> surface. Raw captures (one file per command):
> (local workstation capture).

The box was measured read-only, 4 h 14 min into one boot, on
`5.0.0-alpha.29` (kernel `6.18.44-v5 #29`): no writes, no restarts, no
device lock, and the audit's own SSH session is excluded from every count
(below).

## 1. The requirement, as the four rows it really is

X01 is one row of the gate table in [the roadmap](../roadmap.md). The cell read
as follows when the audit was taken:

> `| X01 | 安全 | 端口扫描 | TCP 入站 80/22；UDP 53/67/68；NTP 123 仅出站；其余拒绝 |`

Read as an inbound allowlist it is four rows, not one:

| row | what it admits | the X01 words it comes from |
|---|---|---|
| 1 | TCP inbound 22 - the management shell | `TCP 入站 80/22` |
| 2 | TCP inbound 80 - the listener of a file push | `TCP 入站 80/22` |
| 3 | UDP inbound 53, 67, 68 - DNS, the DHCP server, the DHCP client | `UDP 53/67/68` |
| 4 | nothing inbound on 123; NTP is only a client | `NTP 123 仅出站` |

**Amendment, 2026-11-18 (the outcome of this audit).** Seven of the fifteen
on-the-wire sockets below sat on a port that sentence did not name - `tcp/53`
six times (F1) and `udp 547` once (F2), both deliberate. The device wins and
the sentence was the stale side, so the cell now reads
`TCP 入站 22/53/80；UDP 入站 53/67/68/547；NTP 123 仅出站；其余拒绝` plus a pointer
to this page. Everything below is the measurement **as it was taken**, judged
against the cell as it read then; "not named" therefore means "not named until
this audit". No socket was blessed retroactively and no rule was relaxed.

Two properties of that sentence decide how the box is judged:

- **It is a ceiling, not a floor.** A box that refuses *more* than X01 allows -
  SSH on the LAN but not on the guest bridge - is compliant. A box that admits
  a port the sentence does not name is a finding.
- **It names ports; the box renders ports per interface zone.** A wildcard bind
  (`0.0.0.0:22`) is reachable on every interface at the socket layer, so on
  this box the refusal half of X01 is carried entirely by the nftables input
  chain, never by the bind address. Both halves are measured below.

## 2. What refuses the rest: the running input chain

Verbatim from the device (`nft list ruleset`, evidence
`nft-list-ruleset.txt`; nft's tab indentation is shown as spaces; the staged
copy `/data/v5/run/nft-ruleset.nft` carries the same rules,
`cat-data-v5-run-nft-ruleset-nft.txt`):

```
table inet v5 {
    chain input {
        type filter hook input priority filter; policy drop;
        iifname "lo" accept
        ct state established,related accept
        ct state invalid drop
        iifname "wwan0" udp dport 68 accept
        iifname "eth1" udp dport 68 accept
        iifname "br-lan" udp dport 67 accept
        iifname "br-lan" udp dport 547 accept
        iifname "br-lan" udp dport 53 accept
        iifname "br-lan" tcp dport 53 accept
        iifname "br-lan" tcp dport 22 accept
        iifname "br-lan" tcp dport 80 accept
        iifname "br-lan" tcp dport 443 accept
        iifname "br-lan" icmp type echo-request accept
        iifname "br-lan" icmpv6 type echo-request accept
        iifname "br-lan" icmpv6 type nd-router-solicit accept
        iifname "br-lan" icmpv6 type nd-neighbor-solicit accept
        iifname "br-lan" icmpv6 type nd-neighbor-advert accept
        iifname "br-guest" udp dport 67 accept
        iifname "br-guest" udp dport 547 accept
        iifname "br-guest" udp dport 53 accept
        iifname "br-guest" tcp dport 53 accept
        iifname "br-guest" icmp type echo-request accept
        iifname "br-guest" icmpv6 type echo-request accept
        iifname "br-guest" icmpv6 type nd-router-solicit accept
        iifname "br-guest" icmpv6 type nd-neighbor-solicit accept
        iifname "br-guest" icmpv6 type nd-neighbor-advert accept
        iifname "usb0" icmp type echo-request accept
        iifname "usb0" icmpv6 type echo-request accept
        iifname "usb0" icmpv6 type nd-router-solicit accept
        iifname "usb0" icmpv6 type nd-neighbor-solicit accept
        iifname "usb0" icmpv6 type nd-neighbor-advert accept
        iifname "usb0" tcp dport 22 accept
    }
}
```

**Amendment 2026-11-19 (ADR-0028):** the GUI moved to TLS on 443, so the LAN
zone's service list gained `https` (`configs/net/nft.json`) and the chain gained
`iifname "br-lan" tcp dport 443 accept` - the line above, re-read from the box
after the change (`nft list chain inet v5 input`, evidence in
(local workstation capture)).
Port 80 kept its rule while carrying nothing - the transfer channel's `nc`
listener was the only thing that ever bound it.

**Amendment 2026-11-19 (ADR-0029): port 80 gains a permanent owner.** The GUI's
`v5webd` binds 80 beside 443 and answers one thing: a `308` to the TLS URL, no
body and no content ([ADR-0029](../archive/adr/0029-cleartext-redirect.md)). It binds
only while 443 does. The `nc` transfer listener that used to take the port on
demand is retired for a box that runs the GUI; the bulk path is SSH
(`tools/devkit/push.py`), which also removes an unauthenticated write listener
from the build sessions. The rule itself is unchanged - `tcp dport 80 accept` on
`br-lan` - so no firewall change accompanies this.

**Amendment 2026-11-22 (ADR-0039): port 80 becomes the plane.** The default
transport moved to cleartext HTTP on 80
([ADR-0039](../archive/adr/0039-gui-cleartext-plane.md)), so the port that carried one
status line now carries the whole management surface - bundle, API, `/healthz` -
for every host `br-lan` admits. Nothing in the chain moves: the `lan` zone's
service list already held `http`, and the rule is the same
`tcp dport 80 accept`. The 443 rule stays, and 443 is where `--tls on` puts the
service; the paragraph above describes that mode exactly, and the redirect is
bound only there.

Three facts about it, each separately evidenced:

- **The table is the tracked model.** `/etc/v5/net/nft.json` on the box and
  [configs/net/nft.json](../../configs/net/nft.json) in the tree hash the same
  (`31d05aa1...`, `sha256-device-models.txt`), and `v5nft status` reports
  `converged:true` with 0 rules missing, 0 extra and 0 policy changes
  (`v5nft-status.txt`) - so the rules above are what the tree says, not drift.
- **Ports are admitted per zone, and a zone is a set of interfaces**: `wan`
  (`wwan0`, `eth1`), `lan` (`br-lan`), `guest` (`br-guest`), `usb`
  (`usb0`). `br-lan` carries `eth0` and `ap-mld0`, `br-guest` carries
  `ap-guest` (`brctl-show.txt`), so "on `br-lan`" means wired LAN and the
  main SSID, and "on `br-guest`" means the guest SSID.
- **The chain is installed once per boot, by `S35lan`, and only if both
  `/usr/sbin/v5nft` and `/usr/sbin/nft` exist.** Since 2026-11-18 it is also
  re-asserted on a schedule: `v5fw` runs the same `v5nft status --config ...
  --nft ...` an operator runs, every 10 s, publishes `fw.ruleset_ok`, and
  re-applies a drifted set behind a budget. The health row `fw.ruleset` is
  the judge - finding F4 is closed, and section 7 records what was built and
  what was not.

## 3. Every listening socket, measured

The set is complete, not sampled: one network namespace for all 172 processes
(`netns-set.txt`), the four `/proc/net` tables read in full
(`proc-net-tcp.txt`, `proc-net-tcp6.txt`, `proc-net-udp.txt`,
`proc-net-udp6.txt`), each socket tied to a pid by its
`/proc/*/fd` symlink (`socket-owners.txt`) and to a socket fd
(`fd-owners.txt`), and `ss -lntup` as the second source (`ss-lntup.txt`).
The two sources agree on all 19 rows; nothing was found in one and not the
other. `ss` adds what `/proc` does not carry - the pid, the fd, and the
interface scope of a link-local - and `/proc` carries the inode, which is what
the fd scan matches. If they had disagreed, `/proc` plus the fd table would
have been the answer and the disagreement recorded here.

`/proc` prints each 32-bit word little-endian: an IPv4 address is the 8-hex
field reversed byte by byte (`0109A8C0` = `192.168.9.1`), an IPv6 address is
four such words (`090000FD...` = `fd00:9::1`). `st` `0A` is LISTEN, `07`
is an unconnected UDP socket.

| # | proto | bind address | port | service | owner (pid, fd) | admitted on | X01 | evidence |
|---|---|---|---|---|---|---|---|---|
| 1 | tcp | `0.0.0.0` (wildcard) | 22 | ssh | dropbear 1794, fd 3 | `br-lan`, `usb0` | yes (row 1) | `proc-net-tcp.txt` |
| 2 | tcp | `192.168.9.1` | 53 | dns | dnsmasq 1837, fd 11 | `br-lan` | **no** (F1) | `proc-net-tcp.txt` |
| 3 | tcp | `192.168.10.1` | 53 | dns | dnsmasq 1837, fd 9 | `br-guest` | **no** (F1) | `proc-net-tcp.txt` |
| 4 | tcp | `fd00:9::1` | 53 | dns | dnsmasq 1837, fd 21 | `br-lan` | **no** (F1) | `proc-net-tcp6.txt` |
| 5 | tcp | `fd00:10::1` | 53 | dns | dnsmasq 1837, fd 17 | `br-guest` | **no** (F1) | `proc-net-tcp6.txt` |
| 6 | tcp | `fe80::…` on `br-lan` | 53 | dns | dnsmasq 1837, fd 19 | `br-lan` | **no** (F1) | `proc-net-tcp6.txt` |
| 7 | tcp | `fe80::…` on `br-guest` | 53 | dns | dnsmasq 1837, fd 15 | `br-guest` | **no** (F1) | `proc-net-tcp6.txt` |
| 8 | tcp | `127.0.0.1` | 53 | dns | dnsmasq 1837, fd 13 | `lo` (any port) | not on the wire | `proc-net-tcp.txt` |
| 9 | tcp | `::1` | 53 | dns | dnsmasq 1837, fd 23 | `lo` (any port) | not on the wire | `proc-net-tcp6.txt` |
| 10 | udp | `0.0.0.0` (wildcard) | 67 | dhcp | dnsmasq 1837, fd 4 | `br-lan`, `br-guest` | yes (row 3) | `proc-net-udp.txt` |
| 11 | udp | `192.168.9.1` | 53 | dns | dnsmasq 1837, fd 10 | `br-lan` | yes (row 3) | `proc-net-udp.txt` |
| 12 | udp | `192.168.10.1` | 53 | dns | dnsmasq 1837, fd 8 | `br-guest` | yes (row 3) | `proc-net-udp.txt` |
| 13 | udp | `fd00:9::1` | 53 | dns | dnsmasq 1837, fd 20 | `br-lan` | yes (row 3) | `proc-net-udp6.txt` |
| 14 | udp | `fd00:10::1` | 53 | dns | dnsmasq 1837, fd 16 | `br-guest` | yes (row 3) | `proc-net-udp6.txt` |
| 15 | udp | `fe80::…` on `br-lan` | 53 | dns | dnsmasq 1837, fd 18 | `br-lan` | yes (row 3) | `proc-net-udp6.txt` |
| 16 | udp | `fe80::…` on `br-guest` | 53 | dns | dnsmasq 1837, fd 14 | `br-guest` | yes (row 3) | `proc-net-udp6.txt` |
| 17 | udp | `127.0.0.1` | 53 | dns | dnsmasq 1837, fd 12 | `lo` (any port) | not on the wire | `proc-net-udp.txt` |
| 18 | udp | `::1` | 53 | dns | dnsmasq 1837, fd 22 | `lo` (any port) | not on the wire | `proc-net-udp6.txt` |
| 19 | udp | `::` (wildcard, v6) | 547 | dhcpv6 | dnsmasq 1837, fd 6 | `br-lan`, `br-guest` | **no** (F2) | `proc-net-udp6.txt` |
| 20 | tcp | `0.0.0.0` (wildcard, v4) | 80 | v5webd (GUI, ADR-0026) | v5webd, run from `/data/v5/dev` | `br-lan` | yes (row 2) | dev-loop session 2026-11-19, `ss -ltn` |

**Amendment, 2026-11-19 - port 80 gains an owner (ADR-0026).** The GUI binds
`0.0.0.0:80` when a token exists, so the port that was admitted and unused
since the audit now carries the management surface. Two properties keep the
row honest: the daemon **binds nothing without a credential**
(`/data/v5/secrets/gui.passwd`, 0600; ADR-0027 replaced the token that this
paragraph was written with) and publishes `web.state=unprovisioned` instead, so
a box whose `/data` refuses the record has no listener on 80 - a fresh image
writes the record itself, so that is a fault state rather than the first-run
state; and the bind is
wildcard while `br-lan` admits tcp 80 and no other zone does, which is the same
LAN/WAN boundary F3 already records for SSH. Row 20 was measured during a
**dev-loop session** - the binary ran from `/data/v5/dev` and the image that
carries `.svc` and the two health rows has not been drilled yet - so the row
is "the surface with the GUI provisioned", not "the surface of the current
image". The next audit should re-take it from an image and retire this note.

Every row is also in `ss-lntup.txt` (which names the pid and fd) and
`fd-owners.txt` (which maps that fd to the inode `/proc` printed).

**Excluded on purpose.** One row of `/proc/net/tcp` is not a listener:
`192.168.9.1:22 <-> 192.168.9.156:3243`, state `01` (ESTABLISHED) - the audit's
own SSH session. It is excluded by state, not by ignoring a socket; the same
session is the dropbear child in `ps-args.txt` and its own `ps` is in that list
([AGENTS.md](../../AGENTS.md) section 7, rule 3: the observer is inside the
observation).

**The set is accounted for, not just the listeners.** dnsmasq holds 20 sockets,
not 18: the two that are not in the four tables are an `AF_NETLINK` route
socket (inode 3552) and an `ICMPv6` raw socket (inode 3550) -
`proc-net-other-sockets.txt`; dropbear holds exactly one. `v5netd` holds an
`ICMP` raw socket for its first-hop probe (inode 2909) and the daemons' own
channels are `AF_UNIX` (`/run/v5/super.sock`, `/run/v5/state.sock`,
`/run/v5/log.sock`, `/run/v5netd.sock`, `/run/v5/ubus.sock`,
`proc-net-unix.txt`), which is why `ubusd` adds no TCP/UDP listener.

**What is not bound.** Nothing listens on a WAN address: `eth1` holds the
venue's uplink address and `wwan0` a carrier address plus a global IPv6
address, and no socket carries any of them (`ip-addr.txt`). The 20 `ccmni*`
interfaces carry no address and no listener. The `0.0.0.0:22`, `0.0.0.0:67`
and `[::]:547` wildcards *are* reachable on those interfaces at the socket
layer, and are refused there by the `wan` zone, which admits only `udp 68`.

## 4. Verdict

**Verdict, judged against the cell as it read then: X01 holds where it speaks,
and 7 of the 15 on-the-wire sockets were on a port it did not name - the gap was
in the sentence, not in the box, and the amendment in section 1 closed it.**
Detail:

- 19 listening sockets, two owner processes (`dnsmasq` pid 1837,
  `dropbear` pid 1794), nothing unaccounted for, nothing on a WAN interface.
- 4 of the 19 are loopback only (`127.0.0.1:53`, `::1:53`), which is not the
  wire; the other 15 are on `br-lan`, `br-guest` or the wildcard.
- Of the 15 on the wire, **8 are on a port X01 names** - tcp 22 once, udp 53
  on six addresses, udp 67 once - and **7 are on a port it does not**: tcp 53
  on the same six addresses (F1) and udp 547 on the wildcard (F2). Both are
  deliberate and documented elsewhere (the LAN resolver allowlist of
  `alpha.27.dev.5`, and stateless DHCPv6 for the RA), and both are *narrower*
  than a wildcard: neither is admitted on `usb0` or on either WAN interface.
  **This page widened nothing**: it measured, and its findings are what moved
  the cell's wording (see the amendment in section 1). The box and the allowlist
  name the same ports now, and the next audit judges the new sentence.
- **The refusal half is measured, not argued.** The input chain is
  `policy drop` with per-zone accepts, and a probe from the workstation on the
  LAN answers on 22 and gets no answer at all on 443 and 8080 (dropped, not
  refused - the chain has no reject rule) - `host-probe-tcp-22-443-8080.txt`.
  **As of 2026-11-19, 443 answers**: it is admitted for the GUI's TLS listener,
  and a probe on it completes a handshake (ADR-0028). 8080 is still dropped, and
  the measurement file records the day it was taken, not today's chain.
- **NTP 123 complies with the "outbound only" half**: no socket listens on
  123 anywhere, and the client is `v5timed` (its policy is
  [the time-service page](time-service.md)'s).
- **TCP 80 is allowed and unused.** Nothing listens on it; the only thing that
  ever does is `devput`'s device-side `nc -l -p 80`, started by hand for a
  push. An allowed-and-empty port is not a finding - X01 is a ceiling.

## 5. Findings

**F1 - TCP 53 is served and admitted, and X01 names only UDP 53.** Eight
sockets: `192.168.9.1`, `192.168.10.1`, their two ULAs, their two link-locals
and the two loopbacks. The model admits `tcp dport 53` on `br-lan` and
`br-guest` because DNS over TCP is not optional (a truncated answer is retried
over it), and `dnsmasq` binds it wherever it binds UDP. **Owner of the
decision:** the X01 cell in [the roadmap](../roadmap.md) (gate row X01, the
security gate) and the model's service vocabulary in
[nftmodel.c](../../src/v5nft/nftmodel.c) - not this page. The fix that keeps
truth in one place is to add `tcp/53` to the X01 sentence, not to remove the
rule; until the cell says so, this document records the divergence rather than
hiding it.

**F2 - UDP 547 (DHCPv6) is served and admitted, and X01 does not name the
port.** One wildcard socket (`[::]:547`), admitted on `br-lan` and
`br-guest` only. It answers the stateless DHCPv6 query that carries the DNS
option for a SLAAC client; without it a client that went through the firewall
to `fd00:9::1` had its query dropped (the `alpha.27.dev.5` defect, recorded in
the checklist's row 24 note). **Owner of the decision:** the same X01 cell.
Same fix: the sentence needs `547`.

**F3 - Three listeners are wildcard-bound, so the LAN/WAN boundary is the
input chain alone.** `0.0.0.0:22`, `0.0.0.0:67` and `[::]:547` are reachable
on every interface at the socket layer; on `eth1` and `wwan0` only the
`wan` zone's single `udp dport 68` stands between them and the carrier. This
is compliant today and fragile by construction: any interface that joins no
zone is admitted by nothing (good), but any interface that joins `lan` or
`guest` inherits SSH, DNS and DHCP without the bind changing. That is how
`usb0` and `br-guest` were added ([ADR-0016](../adr/0016-usb-device-mode.md),
[ADR-0022](../adr/0022-guest-plane.md)), and it is why the model, not the
bind, is the place to review a new interface. Not a defect; recorded because a
reader of the socket table alone would mis-read the surface.

**F4 - Nothing schedules the check, and the chain is one boot-time step.**
`S35lan` applies the ruleset once, only when both binaries exist, and logs a
`FAIL` line otherwise; there is no health row for the ruleset, no re-apply,
and no drift alarm - `v5nft diff` exists and nobody runs it. A box whose
`v5nft` failed to apply is a box whose wildcard-bound SSH and DHCP are open on
the WAN *and* whose health plane says `ok`, because no row looks.
[AGENTS.md](../../AGENTS.md) section 7's rule applies to a control, not only to
a threshold: **a gate needs a schedule**. Section 7 of this page recommends the
shape; nothing was built this round.

**Closed 2026-11-18.** The control now has a schedule and a row:
`src/v5fw/v5fw.c` runs `v5nft status --config /etc/v5/net/nft.json --nft
/usr/sbin/nft` every 10 s, judges the answer in `src/v5fw/fw_core.c` (a pure
core the host test drives through every answer `v5nft` can give -
`diff.converged` true or false, table missing, no `nft` binary, an `error` body,
a body with no `diff` at all, and an unparseable one), publishes
`fact:fw.ruleset_ok`. The `fw.ruleset` row in
[checks.tsv](../../configs/health/checks.tsv) judges it `eq:1` at L2/SEV2 with
a 30 s staleness, so a daemon that dies reads *unknown* rather than *down* - a
missing check is not the same failure as a drifted firewall, and the
`service.v5fw` row owns the daemon. Drift and a missing table are re-applied
through the same `v5nft apply` that installed them, at most once per 120 s and
3 times an hour: a model that cannot converge must not become a
firewall-reload loop, and the ceiling is what makes the difference between
*self-healing* and *thrashing*. What the row does **not** do is look at the
listener set; that half of the audit is still human (section 7).

**F5 - `access.md` named `udhcpd`, the box runs `dnsmasq`.** The access
contract said the device runs `udhcpd` on `br-lan`; the process list has no
`udhcpd` at all and `dnsmasq` has been the DHCP server for both families since
`alpha.27.dev.5` (`ps-args.txt`, checklist row 24). Fixed in
[access.md](../access.md) in the same change that wrote this page - device
wins.

## 6. How to re-run the audit

Everything except step 7 runs on the box, read-only, over the lab key; nothing
here writes, restarts or takes the device lock. The two-line decode rule is in
section 3. One file per command under
(local workstation capture). The repeated prefix is spelled
out in steps 1-4 and abbreviated `ssh ...` afterwards.

    # 1. identity, version, uptime, and the interface set that the bind
    #    addresses are about (the box's `ip` is the BusyBox applet: no -brief)
    ssh -o BatchMode=yes -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'uname -a; cat /etc/v5-release; uptime; ip -4 addr show; ip -6 addr show; brctl show'

    # 2. the sockets themselves - ground truth
    ssh -o BatchMode=yes -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'cat /proc/net/tcp; cat /proc/net/tcp6; cat /proc/net/udp; cat /proc/net/udp6'

    # 3. second source: pid, fd, and the interface scope of a link-local
    ssh -o BatchMode=yes -i _local/keys/v5-agent-ed25519 root@192.168.9.1 'ss -lntup'

    # 4. owner pids from the fd table (ss is a convenience, not the identity)
    ssh -o BatchMode=yes -i _local/keys/v5-agent-ed25519 root@192.168.9.1 \
        'for d in /proc/[0-9]*; do pid=${d#/proc/}; cmd=$(tr "\000" " " < $d/cmdline); for l in $d/fd/*; do t=$(readlink $l) || continue; case "$t" in socket:*) echo "$pid|$t|$cmd";; esac; done; done'

    # 5. fd -> inode, which is what ties an ss fd to a /proc inode
    ssh ... 'ls -l /proc/1837/fd /proc/1794/fd | grep -E "socket|fd:"'

    # 6. the rules, and the model they came from (read-only: no apply)
    ssh ... 'nft list ruleset; cat /data/v5/run/nft-ruleset.nft'
    ssh ... '/usr/sbin/v5nft status --config /etc/v5/net/nft.json --nft /usr/sbin/nft'
    ssh ... 'sha256sum /etc/v5/net/nft.json /etc/v5/net/dhcp.json'

    # 7. the schedule that now watches all of the above (F4): the fact the
    #    daemon publishes, and the row the health plane judges it with
    ssh ... 'grep -o "fw.ruleset_ok[^,]*" /run/v5/state.json; ps -o pid,args | grep [v]5fw'
    ssh ... 'v5health status | grep fw.ruleset'

    # 8. the negative half, from the workstation - nothing runs on the box
    #    (False from Wait() = dropped, an exception = actively refused)
    $c = New-Object Net.Sockets.TcpClient
    $c.ConnectAsync('192.168.9.1', 8080).Wait(3000)

Also worth capturing, because it makes the set complete rather than merely the
listeners: `cat /proc/net/netlink`, `cat /proc/net/raw`,
`cat /proc/net/raw6`, `cat /proc/net/unix`, and the process list
(`ps -o pid,ppid,user,args`) - a socket that is in none of the four tables has
to be named, not dropped.

## 7. The repeatable check: what was built, and what is still a human step

The audit found no exposure, and it did find that nothing looked at this
control after boot (F4). Two shapes were proposed; the round that closed F4
built the durable half of the second one on the box, and left the first
unbuilt because the daemon subsumes it:

**Built (2026-11-18) and measured on the box (2026-11-19): `v5fw` +
`fw.ruleset`.** A supervisor-owned daemon
([v5fw.c](../../src/v5fw/v5fw.c), [fw_core.c](../../src/v5fw/fw_core.c)) runs
`v5nft status` on a 10 s cadence, publishes one fact, re-applies a drifted
ruleset behind a 120 s / 3-per-hour budget, and is judged by a health row.
Why a daemon rather than the sample columns: the schedule belongs where the
control already lives, and the health plane already owns "who looks, how
often, and what *unknown* means" - a second sampler in soak_poll would be a
second judge of the same fact.

The first on-box drift injection (`alpha.31.dev.3`, 2026-11-19) caught the
round's own daemon blind: `v5nft status` exits 1 to *say* not converged, and
the spawn wrapper read any non-zero child exit as "cannot run" - so v5fw
never judged, never published and never repaired exactly when drift existed,
while every host fixture exited 0 and stayed green. The fix (exit code is a
footnote, the body is the verdict) was proven twice on hardware: via the
[dev loop](../runbooks/dev-loop.md) with the rebuilt binary beside the
manifest instance (`drift -> re-applying the model` on its first tick), and
then in the image (`alpha.31.dev.4`): inject
`nft add rule inet v5 input tcp dport 9999 accept` and one tick judges
drift, re-applies, and the rule is gone with `fw.ruleset_ok` back to `1`
inside 31 s. A second injection inside the 120 s window is judged and
published honestly (`fw.ruleset_ok=0` while the rule sits) but the apply
waits out the budget, and the repair lands past the window - a model that
cannot converge cannot become a reload loop (evidence:
(local workstation capture) and
(local workstation capture)).

**Not built: the listener-set audit.** A `port_audit` that parses the four
`/proc` tables plus the fd scan, renders the running input chain, diffs both
against the X01 rows above and against
[configs/net/nft.json](../../configs/net/nft.json), and exits non-zero on an
unexpected listener. That is still the only shape that can gate a *release*
on the listener set as well as on the chain, it is a new tool, and it needs a
[TOOLS.tsv](../../tools/TOOLS.tsv) row, a host-only test and a fixture
capture. Section 6 remains the recipe until someone builds it.

A runbook step alone is still the shape **not** recommended: a step in a
document has no failure signal, and this control's whole weakness is that
nobody looks. That is why the round that closed F4 put the schedule on the
box and its verdict in the health plane instead of in a checklist.

## 8. Deliberately out of scope

- **Outbound connections.** The `output` chain is `policy accept`, NAT is
  `masquerade` on `wwan0`/`eth1`, and X01 says nothing about egress beyond
  the NTP row. `established,related` is accepted inbound, so an outbound flow's
  return traffic is not a listener and is not counted.
- **The forwarding path.** One `forward` chain, `policy drop`, guest -> lan and
  guest -> usb drops; guest isolation is row 29
  ([ADR-0022](../adr/0022-guest-plane.md)) and its
  [drill](../runbooks/guest-isolation-drill.md).
- **Port forwards and DMZ.** Row 25, [its own page](../archive/reference/port-forwards.md); the
  model ships `port_forwards: []` and the `dstnat` chain is empty.
- **`AF_UNIX` and `AF_NETLINK` channels.** Named above for completeness only:
  they are not reachable from the wire, and a policy for them belongs to the
  service API, not to X01.
- **The serial console, LK and the USB gadget's own functions.** Different
  channels ([access.md](../access.md) section 1); the serial console is not a
  socket at all.
- **SSH authentication** (key-only, host key pinning) - X02 / row 63, and
  **ADB** - X03/X03b, both absent from the process list but judged elsewhere.
- **The guest bridge's own input policy as measured.** The ruleset says the
  `guest` zone admits no `tcp 22`, so SSH is refused there although the bind is
  wildcard; this round did not probe from a guest-bridge address (the
  workstation has no `192.168.10.0/24` address and adding one is an elevated
  host change). The [guest-isolation drill](../runbooks/guest-isolation-drill.md)
  owns that venue.
- **A listener that appears later.** The audit is one snapshot 4 h 14 min into a
  boot; a listener created on demand (`devput`'s `nc -l -p 80`) or after a
  dial is not in it. That is precisely what the schedule in section 7 is for.
- **The boundary's shape, which this page measures but does not widen (audit
  A14, 2026-11-21).** Two statements are explicit rather than implied. First,
  the LAN/WAN boundary is **one software wall**: the wildcard binds on
  22/80/443 are a documented decision, and the `nft` input chain is what
  refuses, not the bind address - so a ruleset drift window is a real exposure
  until `v5fw`'s next repair (cadence 10 s, gap 120 s, 3/hour;
  [convergence-loops](../archive/reference/convergence-loops.md)). The alternative - per-interface
  binds *plus* a second filter - is two mechanisms to keep in step, which is
  the failure class this page's own findings are about. Second, **physical
  presence is full ownership by design**: `ttyS0` is an unauthenticated root
  shell and the LK raw shell is the recovery path, so the serial console is
  not a weakness to close but the guarantee that a bricked management plane is
  recoverable. Both are consistent with
  [ADR-0037](../adr/0037-key-custody.md)'s custody model (the baked root key
  and the serial path are one attended boundary), and neither is a finding
  against X01.
