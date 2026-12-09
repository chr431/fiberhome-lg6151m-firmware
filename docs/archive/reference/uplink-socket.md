# Uplink Socket Contract (frozen, historical)

> **Superseded 2026-12-05.** These names were frozen until the second
> generation shipped; it has. `uplink.conf`, `AUTHD_CMD`, `uplink_*` and
> `plugins.js` are no longer the interface, and `AUTHD_CMD` no longer
> executes. The contract in force is section 3 of
> [../../reference/uplink-links-design.md](../../reference/uplink-links-design.md), under
> [ADR-0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md). This page
> stays as the record of the names the charter froze and the change that
> retired them.

**Conclusion (historical):** the private uplink client was a plugin boundary,
not firmware code. Only names and semantics were recorded here; credentials
and private network terms stayed outside git.

| name | semantics |
|---|---|
| `uplink.conf` | plugin-owned configuration file |
| `AUTHD_CMD` | plugin authentication command hook |
| `uplink_*` | reserved uplink API prefix |
| `plugins.js` | browser-side plugin surface |

V5 does not parse or store the plugin's secrets. A plugin may submit only a
versioned declarative network plan to the V5 service API; kernel writes stay
with `v5netd` per ADR-0007. Any change to these names or their
semantics is a MAJOR interface change and requires a new ADR.

How the hook runs, what it may ask for and what V5 does when it says nothing is
[the uplink plugin](uplink-plugin.md).
