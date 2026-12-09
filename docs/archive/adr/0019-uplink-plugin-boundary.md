# ADR-0019: the uplink client is a plugin that may only submit a plan

> **Accepted 2026-11-17 by the Lead**, including the boundary that makes it
> work: `AUTHD_CMD` is a program executed as root. The approval is explicit
> because that is a privilege decision, not a documentation one.
>
> **Superseded 2026-12-05 by**
> [ADR-0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md): the confined Lua
> package runner ships, and the root-executed program is deleted.
> `AUTHD_CMD` is no longer read or executed; an older `uplink.conf` is not
> read at all, and only the address in `wan.env` is adopted. This page stays
> as the record of the boundary that held from 2026-11-17 until that
> replacement was proved on the real wire.

## Context

Matrix row 33 is the last must in the network area that needs something from
outside this repository. The uplink (the top 2.5G jack) is a fixed address plus
a portal login; today `S36wan` puts the address on the port and installs a
standby default at metric 100 and stops there
([split record](../../investigations/wired-lan-wan-split.md)). "[What this does not
cover](../../investigations/wired-lan-wan-split.md)" names the missing piece: the
portal client, whose protocol and credentials are operator data and must stay
outside git.

[The uplink socket contract](../reference/uplink-socket.md) already froze the
names - `uplink.conf`, `AUTHD_CMD`, `uplink_*`, `plugins.js` - and said
the client is "a plugin boundary, not firmware code". It did not say **how** the
hook runs, and that is the whole security question: `AUTHD_CMD` executed by
root is arbitrary code execution as root, from a file an operator edits.

Three constraints decide the shape:

1. **ADR-0007**: kernel writes go through `v5netd` only. A plugin that ran
   `ip route` itself would be a second writer, and the ownership reaping would
   fight it.
2. **AGENTS rule 4**: no credentials, private terms or APNs in git. So the
   plugin's inputs cannot be reviewed in the repository - only its *interface*
   can.
3. The existing boot contract: `S36wan` never lets a WAN fault cost the LAN,
   the management channel or the boot. A hook that hangs must not hold a boot.

## Decision

**The hook may run a program, and that program may only produce a declarative
plan for `v5netd` to apply.** Concretely:

1. **Location and ownership.** The hook is the basename of a program under
   `/data/v5/plugins/` (root-owned, mode 0755, no symlinks, resolved path must
   stay inside that directory). `uplink.conf` names it; nothing from the image
   or the repository is executed.
2. **No shell.** V5 executes it with `execv` and a fixed argv - never
   `system(3)`, never `sh -c`. The plugin's stdout is the only channel back,
   and it must be a single JSON object: `{"schema":"v5.uplink.plan.v1", ...}`
   carrying the address, the gateway and the metric the operator's login
   produced.
3. **Fail closed, bounded, and never the boot's fault.** A missing, unreadable,
   non-executable or failing plugin leaves the uplink unaddressed exactly as
   today; a plugin that exceeds its timeout is killed and its plan ignored. The
   bound belongs to the boot script (a `timeout` around the call), not to the
   plugin.
4. **Validation is V5's, not the plugin's.** The plan goes through the same
   address sanity `S36wan` already applies - refuse overlap with the LAN
   (`192.168.9.0/24`) and with the bearer's subnet, validate prefix and metric
   ranges - and only then is it merged as a `wan` profile for `v5netd`.
5. **The metrics move together with the client, never before it.** While the
   bearer holds metric 0, a perfect uplink lease is still ignored (measured
   2026-11-16). The plugin's plan carries the metric it wants and the bearer's
   metric is adjusted in the same reconcile, so a failover is one transaction.
6. **Audit.** Every run writes one row - timestamp, plugin path, exit status,
   accepted/rejected, reason - to the uplink log, and publishes
   `uplink.state` (`absent|ok|failed|rejected`) on the bus. The last login's
   *result* is a fact; its credential never is.
7. **TTL/MAC rewriting stays where it is.** [The design](../../reference/ttl-mac-design.md)
   already makes it an nft model feature, and `v5nft` is the only nft writer;
   the plugin does not get to touch the firewall either.

## What this does not decide

- The portal protocol itself. It is the plugin's, and this ADR deliberately
  makes it unrepresentable in the repository.
- `plugins.js`. The browser surface is a GUI decision (matrix rows 66-68) and
  the hook above is the firmware half only.
- Whether the uploaded plugin is trusted. A root-executable program under
  `/data` is a privilege the operator grants by placing it; the mitigation is
  the audit row and the plan-only interface, not a sandbox.

## Consequences

- Row 33 can be implemented, drilled with a stub plugin, and left `partial`
  until a real uplink carries traffic - the firmware half no longer waits on the
  operator's protocol.
- A stub plugin is enough to prove the whole path: it prints a plan, `v5netd`
  installs the route, `ip route get` follows, and the metric swap is one
  reconcile.
- The interface is versioned: a change to `v5.uplink.plan.v1` or to these rules
  is a MAJOR change to the frozen contract
  ([uplink-socket](../reference/uplink-socket.md)).
