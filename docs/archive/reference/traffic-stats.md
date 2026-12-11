# The traffic plane: what the box counted, and what it did not
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/traffic-stats.md`; see [what `docs/archive/` means](../README.md).

> **What this page owns:** the numbers behind the GUI's Traffic page - where each
> one comes from, how long it is kept, what the query answers, and the shapes it
> cannot see. The decision that made it a *reader* rather than a fact stream is
> [ADR-0035](../adr/0035-network-plane-target-architecture.md) rule 4; the
> storage budget is [ADR-0017](../../adr/0017-storage-budget.md) and its table.

## 1. The shape

Three parts, each owned by the thing that already had the job:

| part | owner | what it does |
|---|---|---|
| the counters | the kernel, through **v5nft** (ADR-0035 rule 1) | the ruleset carries two dynamic sets, `clients4_up` and `clients4_down`, each element carrying its own byte counter; the egress interfaces' `rx/tx_bytes` are the kernel's own too |
| the sample and the store | **v5statsd** | every 60 s it reads those counters, keeps the deltas, and appends hourly buckets to `/data/v5/stats` |
| the query | **v5statsd**'s socket, proxied by **v5webd** | one question, one answer; the GUI never reads the store |

Nothing here is a fact on the state bus: an hour of history per device does not
fit in a 192-byte value, and multiplying the two-writer sidecar pattern (A25) is
what ADR-0035 rule 4 forbids.

## 2. What each number is

- **by egress** - `up` is the interface's `tx_bytes`, `down` its `rx_bytes`,
  read from `/sys/class/net/<if>/statistics/`. The default set is
  `eth1,wwan0`: the wire and the bearer.
- **by device** - a client's `up` is the bytes it **sent** (matched on
  `ip saddr`), its `down` the bytes it **received** (matched on `ip daddr`),
  as the kernel counted them on the forward chain. The box's own traffic is not
  in either number, and neither is traffic the box dropped as invalid state -
  the drop runs before the counters.

Both directions are sums, not rates: a bucket is a number of bytes, and the
page divides by the bucket's width where it needs a rate.

## 3. Why not conntrack

The obvious source - `/proc/net/nf_conntrack` - does not exist on this board
(measured 2026-11-22: neither the file nor `/proc/net/stat/nf_conntrack` is
there). An nft set with `counter` is the kernel accounting instead, and it
brings its own lifetime: an element that stops being updated expires after the
set's `timeout` (one hour), so a laptop that goes home stops being counted
rather than reading stale for ever.

## 4. The counter's failure modes, named

- **A ruleset reload resets the kernel's counters.** The sampler keeps the last
  value per key and, when the new one is smaller, records a delta of zero and
  one *reset*. The gap is never invented as traffic; the count is in
  `STATUS` so an operator can see that a window lost its numbers.
- **A missed sample is a missed sample.** The delta is between two reads, so a
  daemon that was down for ten minutes has no numbers for that window; the next
  read starts from that moment. The store is append-only and a crash costs at
  most the last flush window (5 minutes).
- **IPv6 is not counted yet.** The sets are `ipv4_addr`. A device that talks
  only over IPv6 appears with no traffic, which is a limit of the counter, not
  a statement that it was idle.

## 5. The store

One TSV per UTC month, `/data/v5/stats/<YYYY-MM>.tsv`, first line
`# v5.stats.v1 hour_epoch<TAB>dim<TAB>key<TAB>up<TAB>down`. A row is

```
1763251200	device	10.0.0.5	1234567	9876543   # 2025-11-16T00:00:00Z - a bucket's own hour
```

The same `(hour, dim, key)` may appear in several rows - the daemon flushes
every five minutes and at hour rollover - and **a reader sums them**. That is
what keeps an interrupted daemon from losing an hour it had already written.

Retention is the storage budget's `stats` class: 32 MiB, newest 14 files kept,
evicted last (`configs/storage/classes.tsv`). At this box's device count an
hour costs a few hundred bytes, so the cap is a guard against a pathological
client list, not a rounding of the retention.

## 6. The query

`QUERY range=week|month by=egress|device` on `/run/v5/stats.sock`, answered in
the house framing (`OK <len>\n` then the JSON). The answer:

```json
{"schema":"v5.stats.query.v1","range":"week","by":"egress","bucket_s":3600,
 "buckets":[1763251200,1763254800],"series":[{"id":"eth1","label":"eth1",
 "up":[0,1234],"down":[0,5678]}],"totals":{"up":1234,"down":5678},
 "from":"2026-11-16T00:00:00Z","to":"2026-11-16T01:00:00Z","note":""}
```

- `week` is 168 hourly buckets ending at the current hour; `month` is 180
  four-hour buckets - 720 hours of store folded four at a time, because a chart
  cannot carry 720 points and twelve devices of hourly JSON is about 206 KiB,
  past the 128 KiB an upstream answer may be. A bucket with no rows is a zero,
  so every series has exactly `buckets.length` numbers and a chart never has
  to guess.
- `by=device` carries the address the counters keyed and, beside it, the name
  the box knows that address by. Three files answer that, and none alone:

  | file | what it holds | keyed by |
  |---|---|---|
  | `/data/v5/dnsmasq.leases` | the hostname a DHCP client gave itself | address |
  | `/data/v5/dnsmasq.conf` | `dhcp-host=<mac>,set:<pool>,<ip>,<name>` - a device the config named before it asked for a lease | MAC, address |
  | `/proc/net/arp` | which MAC answers for an address right now | address |

  The chain per address is lease hostname, then a `dhcp-host` row by address,
  then the neighbour table's MAC resolved back through a `dhcp-host` row. The
  middle file is why the third one is read at all: a *static* device is named by
  MAC, and the counters only ever saw its address. A device none of them names
  keeps the address as its label - an unnamed device still carried its bytes -
  and the page shows name and address together when they differ, so a label can
  always be checked against the box's own lease table. A lease time (`12h`) and
  dnsmasq's `ignore` are not names and are never read as one. The three files
  are re-read at query time, not at sample time: a rename shows up for the whole
  window, which is what a reader is for.
- At most 12 devices are returned (the busiest), with one `other` series for
  the remainder: twelve lines is what a chart can carry, and a name nobody can
  find in the legend is not a view.
- A multicast group is not a device: `224.0.0.0/4` and `255.255.255.255` are
  dropped from the device dimension, so a store row recorded before the ruleset
  stopped counting them cannot keep `239.255.255.250` on the page for a month.
  The bytes are dropped with the row, from the totals too.

## 7. The GUI

`GET /api/v1/traffic?range=week|month&by=egress|device` (a session, GET only).
Any other value of either parameter is a 400 with words; the reader is never
asked a question outside the closed set. The page is
[gui-plane](../../reference/gui-plane.md) section 5's next row and the SPA's `traffic` route:
two toggles (周/月, 上行出口/用网设备), one stacked chart whose axis picks its
own unit and tick step from the data, and a table underneath that says the same
thing without colour.

## 8. Proof

- The ruleset's syntax is checked with the box's own `nft -c -f -` (no commit):
  accepted whole, sets and rules included.
- `p3net_selftest` renders the model with the meter on and off
  (tests/c/p3net_selftest.c, `test_nft_meter`).
- The sampler's arithmetic - deltas, resets, hour folding, duplicate-row sums,
  top-N grouping, the query document, the label chain and the device
  dimension's multicast filter - is host-proved in
  `tests/unit/c/test_stats_core.c` (`test_hosts_and_arp`, `test_multicast`).
- The route's closed sets and its 502 are host-proved in
  `tests/unit/c/test_web_core.c` (`test_traffic_route`).
- On the box: the counters move, the store grows, and the page renders the
  release image's own traffic (the round's evidence directory).
- The label chain was proved on the box, not only in the test: with a
  `dhcp-host` line added for the live client's own MAC, the device view
  returned `id 192.168.9.156, label workstation`; removing the line returned
  the address again for the same history, because labels are resolved per
  query. The line was removed afterwards and the config compared byte for
  byte.
