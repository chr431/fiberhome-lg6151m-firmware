# ADR-0030 - one control plane: a document its owner already reads, proved by the owner
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0030-control-plane.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-20**

> **To be amended by [ADR-0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md)
> and [ADR-0055](../../adr/0055-address-controls-are-a-trial.md)** (accepted 2026-12-04,
> not yet shipped): the `uplink` domain's document becomes `uplink.json`, with
> an address and a login per link, and a changed address holds only until the
> operator confirms it.

## Context

alpha.34 shipped a console that could read everything and write one thing (the
portmap overlay). The GUI's own plan
([gui-usability-roadmap](../reference/gui-usability-roadmap.md) section 8) named
the next step G5: wire the controls, one protocol, five domains. Two facts from
that plan decide this ADR:

- **"Read-only" was a missing consumer, not a missing form.** A control whose
  document no daemon reads is a form. So every control below writes the file its
  owner already parses, and that owner is still the only validator and the only
  applier.
- **A control that cannot prove it took is a lie with a spinner.** The pages may
  not say "saved" until the device says something changed. So every apply ends
  with a *verify*, and a verify that disagrees with the document reverts.

## Decision

**1. One route shape.** `GET /api/v1/control` lists the compiled-in domains and
each one's last audit row; `GET /api/v1/control/<domain>` returns the domain's
view (`data`, `defaults`, `live`); `POST` applies a document;
`DELETE` returns the domain to its image default. A POST body is
`{"schema":"v5.control.v1","version":1,"data":{...}}`; a successful answer is
`{"ok":true,"applied":true,"changed":[...],"verify":{...},"audit_ms":N}`, an
identical document answers `{"applied":false,"unchanged":true}` and restarts
nothing, a checker's refusal is its own JSON at 400, and a failed verification is
502 `{"ok":false,"reverted":true,"reason":...}`. The domain name is
`[a-z][a-z0-9_-]{0,15}` and is resolved against a table compiled into the
daemon, never against the disk.

**2. The engine, in one place.** stage (`<doc>.stage`, 0600, fsync) -> the
owner's checker on the staged file -> keep the old document as `.prev` -> rename
the stage into place -> the owner's applier -> the owner's verify, bounded by one
deadline. On any failure the previous document is restored *and applied again*
before the answer is sent, so an operator never learns about a revert at the next
boot. One row per attempt goes to `/data/v5/logs/control.tsv`
(`ts_ms domain changed result reverted`, rotated at 4 MiB).

**3. The four domains this round, each with its owner's own tools.**

| domain | document | checker | applier | verify |
|---|---|---|---|---|
| `ports` | `/data/v5/etc/portmap.json` (`v5.portmap.v1`, forwards **and the DMZ**) | `v5nft check --portmap` | `v5nft apply --portmap` | `v5nft status`: `table_present` and `diff.converged` |
| `dhcp` | `/data/v5/etc/dhcp.json` (the whole `v5.dhcp.v1` model) | `v5dhcp check` | `v5dhcp apply` (render, `dnsmasq --test`, SIGHUP) | the rendered range is in `/data/v5/dnsmasq.conf` |
| `wifi` | `/data/v5/etc/wifi.json` (`v5.wifi.v1`) + `secrets/wifi_psk`, `secrets/wifi_guest_psk` | the daemon (there is no owner-side validator to borrow) | `wifi-runtime-conf.sh --update` per band, then every live hostapd is restarted **with the argv it was started with** (`/proc/<pid>/cmdline`) | `v5wifid dev <if> ssid`: the SSID the kernel says is beaconing |
| `uplink` | `/data/v5/etc/uplink.conf` (key=value), of which this plane owns `UPLINK_ENABLE`, `UPLINK_INTERVAL`, `AUTHD_CMD` | the daemon | `RESTART v5uplink` on the supervisor socket | the plugin's own `/run/v5/uplink.state`, written after the restart |

**4. Write-only secrets.** A WiFi passphrase travels in the request, is written
to its 0600 file, and is never read back: `GET` reports `psk_set` and nothing
else. The uplink document is merged, not rewritten: every line this plane does not
own - including the venue's credentials - is preserved byte for byte and is never
parsed.

**5. Verbs are not documents.** `POST /api/v1/system/reboot` answers 202 and the
poll loop acts, because a request path that reboots the box never sends its
answer. `GET /api/v1/logs?file=...&download=1` and `GET /api/v1/facts?download=1`
are the same bodies with `Content-Disposition: attachment`. The password change
is the existing route, now also reachable when the image default is no longer in
use.

**6. What stays out, and why** (each named in
[control-plane](../../reference/control-plane.md)):

- **The box's own address and the WAN quad**: a wrong netmask or gateway strands
  the LAN the operator is reading the page through; it needs its own
  session-survival design (roadmap section 12).
- **WiFi bands**: a band is a link of the MLO's *one* hostapd process (or a
  second BSS in the fallback), so turning one off is a topology change that
  belongs to `S35lan`; the document refuses the key with that reason.
- **Guest on/off**: the guest BSS is [ADR-0022](../../adr/0022-guest-plane.md)'s plane and
  stays up; its SSID and passphrase are editable.
- **Firmware upload**: the 64 KiB body cap and the missing digest/streaming path
  make it a release of its own ([update](../../runbooks/update.md) is the path).

## Consequences

- `POST /api/v1/forwards` becomes the `ports` domain with the document as the
  body: one applier, one audit row, one answer shape. A failed `v5nft apply` now
  **reverts** to the previous overlay instead of leaving the new one on disk for
  `v5fw` to retry - the operator's answer says so, and the audit row does too.
- The boot chain grew two dependencies on the control plane's rendered
  artifacts: `S35lan` sources `/data/v5/etc/wifi.env` and prefers
  `/data/v5/etc/dhcp.json` when it exists. Both are the same "one overlay path"
  rule the portmap already followed, so a reboot keeps what a control set.
- `v5wifid` gained `dev <if> ssid` (GET_INTERFACE over nl80211). It is the only
  new device interface this ADR adds, and it is read-only.
- A domain's verify is a *device* claim, not a file claim: a WiFi control that
  hostapd accepted but the kernel did not beacon fails, and reverts.

## Evidence

- (local workstation capture) holds the on-box verification: one
  `control.tsv` per domain, the SSID readback across a rename, the DHCP range the
  box rendered, the DMZ line in `nft list`, one reboot, and two downloads.
- The host half: `tests/unit/c/test_web_core.c` (the routes and the name rule),
  `tests/unit/webd_http_test.py` (the engine against stub tools, including the
  revert), `tests/unit/test_v5wifi_conf.py` (`--update`, SSID overrides).
