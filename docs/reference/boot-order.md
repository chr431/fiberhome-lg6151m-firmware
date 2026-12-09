# The boot order: rc.d, the supervisor, and what a manifest cannot say

`rcS` runs `/etc/rc.d/S*` in filename order to completion, and BusyBox init
starts the `inittab` respawn entry (`v5super`) only after `rcS` returns. That
one sentence is the ordering contract the whole boot depends on, and until
2026-11-22 no document owned it (audit A11). This page does.

## Why the order is a contract and not an accident

A service manifest (`/etc/v5/services/*.svc`) can express "depends on another
service", and nothing else. It cannot express:

- **before or after `rcS`** - every manifest service starts after `rcS`, so a
  capability needed *during* `rcS` (the LAN address before `S40ssh` binds it)
  cannot be a manifest service;
- **a one-shot step** - `v5netd apply`, the boot-success rewrite, the MAC
  identity: each runs once and exits;
- **a file written by an earlier script and read by a later one** - the
  sentinels below;
- **a handover** - the bootstrap log sink is started by `S05v5logd` and
  adopted by the supervisor, which owns one sink, not two.

## The scripts, in order

| script | what it does | why it cannot be a manifest |
|---|---|---|
| `S05v5logd` | creates `/run/v5` and `/data/v5/{logs,cfg,crash}`; starts the **bootstrap** `v5logd` only when no live one or socket exists, recording its pid - following the kernel ring from the boot's first second; mounts pstore, saves the boot ring, and archives every recovered record to `/data/v5/crash` once, then releases it from the zone; says how the last boot ended (a panic, a requested shutdown, the update's own reboot, the reset key's, or none of these) and every record it archived, into the record and the ledger's intake | the first log owner must exist before any service logs; `v5super` hands it over (`v5_takeover_sink`) after `rcS`. The S05 row is also the only place the kernel's own evidence enters `/data`, and the only boot that can say how the last one ended ([logging](logging.md)) |
| `S06v5pmic` | loads the SPMI controller (`spmi`, `spmi-devres`, `spmi-mtk-pmif`) and the POWER key's driver (`mt6361-pwrkey`) from `/lib/modules`, in dependency order; with no module packaged, or a failed `insmod`, it logs that the POWER key is not read and returns 0 | the driver reaches the PMIC through a controller this kernel builds as modules, and `v5keyd` - started by the supervisor from `inittab`, before any rc.d script - waits for the key's device only for its `--power-wait-ms`; a POWER key that cannot be read must not cost the boot ([ADR-0044](../adr/0044-power-key.md)) |
| `S08v5reset` | performs a staged reset (`v5reset boot`): removes the `remove` rows of `/etc/v5/reset/paths.tsv`, then the request marker `/data/v5/run/v5reset.requested`; with no marker it costs one shell | it must run before `S15netid` reads `macs.conf` and before any service opens an operator document; a manifest service starts after `rcS`, when every owner already has its document open ([ADR-0043](../adr/0043-reset-key.md)) |
| `S15netid` | sets eth0/eth1 MACs from the DT facts, exports `/run/v5/netid.env` | must run before the model reads identity |
| `S16netd` | `v5netd apply` one-shot: the br-lan bridge, its address, member port, sysctls | the LAN must exist before `S40ssh`; a manifest service starts too late |
| `S18usb` | builds the NCM/ECM gadget and gives `usb0` `169.254.9.1/16` early (before WiFi/modem) so out-of-band USB management survives a later subsystem stall | configfs has no manifest vocabulary |
| `S20wifi` | brings up the WiFi side (AP netdevs, MLO, guest) | platform bring-up with no manifest vocabulary |
| `S30modem` | `v5modem-up.sh`; writes `/run/v5/modem.keep` when the modem may be driven | `v5modemd` waits for the sentinel: a cross-plane dependency the manifest cannot name |
| `S35lan` | DHCP and the nftables ruleset; **boot-only** assert-and-repair of five bridge facts the model owns, one bounded eth0 carrier repair after a reset, and renders the dnsmasq config | the repair is emergency-only during the substitution experiment; the dnsmasq config is a file the later service consumes |
| `S36wan` | acquires eth1's address (static facts or DHCP), renders `/run/v5/wan.addr.json`, applies it through `v5netd apply` | an acquirer with a one-shot apply; the resident reconciler owns the address afterwards |
| `S40ssh` | prepares Dropbear host keys (linking `/run/v5/dropbear_*`) and hands off to supervised `dropbear.svc` (or starts Dropbear directly on custom port) once `br-lan` or `usb0` carries an address | host key generation and `/data` vs `/tmp` fallback must complete before `v5super` starts `dropbear.svc` |
| `S45v5irq` | runs `/usr/sbin/v5irq` once to pin `15100000.ethernet`, `DPMAIF_AP`, and `11230000.mmc` GICv3 IRQs across CPUs 1–3, leaving CPU 0 dedicated to `mt7996e` | one-shot boot IRQ affinity setup after network/modem/WiFi devices are registered, with no resident daemon |
| `S98v5boot` | rewrites bootctrl with `TRY_A = 0`, reads it back, then arms the kernel's panic-on-hang policy | the only boot-time writer that clears the counter ([ADR-0014](../adr/0014-boot-success-handshake.md)); arming here is what makes a completed boot the boundary of the box's own reset ([ADR-0042](../adr/0042-completed-boot-arms-reset.md)) |

Every script is idempotent and returns 0: a network or platform fault must
never cost the boot or the management channel.

## The two dual identities, and why they are not duplicates

- **`v5netd`** runs as `S16netd`'s one-shot and again as the resident
  reconciler in `v5netd.svc`. The one-shot is the boot path's guarantee; the
  reconciler converges from there. Both take `/run/v5/net.lock`.
- **`v5logd`** starts bootstrap in `S05v5logd` and is then replaced by the
  supervised instance (`v5_takeover_sink`: terminate the bootstrap, bounded
  wait, pidfile consumed). The deadline no longer unlinks `state.sock` (it
  never owned it) and leaves the stale `log.sock` to `v5_unix_listen`'s
  connect-then-unlink rule; lines written in the gap are spooled by the
  producer and ingested when the new sink starts. This is a handover with a
  recorded pid, not a second instance left running. The kernel ring is read
  across it without a gap or a repeat: a cursor beside the logs says how far
  this boot's ring was read, and the bootstrap sink flushes it on its way out
  ([logging](logging.md)).

There is **exactly one `v5super` start path**: the `inittab` respawn line. An
`rc.d` script that also starts it produces two supervisors, each judging the
other's copies as duplicate instances - measured 2026-11-13 as a restart storm
that exhausted every budget on every boot.

## The way down: one shutdown action

The table's `::shutdown` line runs `etc/init.d/v5shutdown` when init is asked
to stop (a console `reboot`). It leaves `/data/v5/run/reboot.requested`, whole
or not at all - a `/data` that cannot hold it must not stop the box going down
- and then unmounts, as the line once did itself. `S05v5logd` consumes the
marker on the next boot: a boot that finds none, and no other word, says it
followed a panic, a reset, a power cut or a forced reboot
([logging](logging.md), [test_shutdown_marker.py](../../tests/unit/test_shutdown_marker.py)).

The forced paths do not pass init and never run it: `v5update`, the Reset
key's daemon (`v5keyd`), `v5trial`, the panic budget and a GUI reboot call
`reboot()` or `reboot -f` themselves. Two of them leave their own word
(`v5update`'s pending job, the Reset key's staged request) and `S05v5logd`
reads those; the rest are read as what they look like - a boot with no
orderly shutdown.

## The rule for the next script

A new `S*` script lands with a row in the table above in the same pull
request, and the row says what it owns, what it reads from an earlier script
(sentinel, env file, pidfile), and why it cannot be a manifest service. The
filename is the order: renaming a script reorders the boot. The host test
`tests/unit/test_boot_order.py` pins the set and order of the scripts, and
that no `rc.d` script starts `v5super`.
