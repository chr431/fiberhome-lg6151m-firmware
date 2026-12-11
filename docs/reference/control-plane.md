# The control plane: what the GUI can change, and what proves it

The decision is [ADR-0030](../archive/adr/0030-control-plane.md); this page is the
contract an operator and a page both read. The API's auth, limits and error
shape are owned by [gui-plane.md](gui-plane.md) section 5; this page owns the
domain table.

## 1. The routes

| method + path | answer |
|---|---|
| `GET /api/v1/control` | `{"schema":"v5.web.control.v1","version":1,"domains":[{name,doc,present,editable,last}]}` |
| `GET /api/v1/control/<domain>` | `{"schema":"v5.control.view.v1","version":1,name,doc,present,editable,why,last,data,defaults,live}` |
| `POST /api/v1/control/<domain>` | body `{"schema":"v5.control.v1","version":1,"data":{...}}` -> 200 `{ok,applied,changed,verify,audit_ms}`; `{applied:false,unchanged:true}` for an identical document; 400 the checker's own JSON; 502 `{ok:false,reverted:true|false,reason}`; 504 past the deadline |
| `DELETE /api/v1/control/<domain>` | the user document is removed and the image default applied; same answer shape |
| `POST /api/v1/system/reboot` | 202, then the poll loop reboots (one audit row, one log line) |
| `GET /api/v1/facts?download=1`, `GET /api/v1/logs?file=&download=1` | the same body with `Content-Disposition: attachment` |

All of them need a session; every mutating one needs the CSRF header, like the
rest of the API.

## 2. The domains

| domain | `data` keys | document | what proves it |
|---|---|---|---|
| `ports` | the whole `v5.portmap.v1`: `forwards[]`, `dmz{enabled,to_host}` | `/data/v5/etc/portmap.json` 0600 | `v5nft status`: table present and `diff.converged` |
| `dhcp` | the whole `v5.dhcp.v1` model, `pools[]` and `static_leases[]` included | `/data/v5/etc/dhcp.json` 0600 | the rendered `/data/v5/dnsmasq.conf` carries the lan pool's `range_start` and `range_end` |
| `wifi` | `ssid`, `security` (`wpa2`/`wpa3`), `bands.{2g,5g}.{enabled,channel,width}`, `mlo.enabled`, `guest.{ssid,enabled}`, and write-only `passphrase` / `guest_passphrase` | `/data/v5/etc/wifi.json` 0600, rendered to `wifi.env`; secrets in `secrets/wifi_psk`, `secrets/wifi_guest_psk` 0600 | `v5wifid dev <if> ssid`: the SSID the kernel reports for `ap-mld0`, `ap-guest`, `wlan0`; a band or MLO change re-runs `S35lan` (the AP topology's owner) and the view reports which AP netdevs exist |
| `uplink` | the whole `v5.uplink.doc.v1`: `links.wan` with `enable`, `address` (`dhcp`/`static`/`none` and the static quad), and `login` (`none` or a plugin id, `interval_s`, its declared settings; a password is write-only) | `/data/v5/etc/uplink.json` 0600, and `/data/v5/secrets/uplink/<link>/<plugin>/` 0600 | the link's state file `/run/v5/uplink.d/wan.state` newer than the apply, and the address `v5netd` reports on the link's device ([uplink-links-design](uplink-links-design.md), section 7) |
| `qos` | the whole `v5.qos.v1`: `enabled`, `mode` (`aggregate`/`per-device`), `uplink`, `stage`, `upload_kbit`, `download_kbit`, `wan_devices[]`, `lan_devices[]` | `/data/v5/etc/qos.json` 0600 (the image's copy is `/etc/v5/net/qos.json`) | `v5qos apply`: one pass with `tc`, then the kernel's own answer per device (also written to `/run/v5/qos.json`) |
| `wan` | `mode` (one of the five), `weight` 5..95 | `/data/v5/etc/wan.policy` 0600, rendered to `/run/v5/wan.policy` | `v5wan-apply.sh` waits for the mode `v5netd status` reports, and the status `egress` object says what it installed ([wan-modes](../archive/reference/wan-modes.md)) |
| `modem` | the whole `v5.modem.v1`: `network_mode`, `nr_mode`, `band_lock`, `cell_lock` | `/data/v5/etc/modem.json` 0600 | `v5modemd doc apply` reads every value back over AT/MIPC and reports the modem's answer ([cellular-control](../archive/reference/cellular-control.md)) |
| `usb` | `lan_bridge` (`true`/`false`, default `true`) | `/data/v5/etc/usb.conf` 0600 | `v5usb-apply.sh` returns JSON reporting `present` and `bridged` (`usb0` enslaved to `br-lan` vs `169.254.9.1/16` OOB) |

A verify that disagrees reverts the document and re-applies the previous one
before the answer is sent. A plugin that fails to log in is **not** a failed
control: the state file says `failed` and the page shows that word, because
the venue wire is the venue's fact ([uplink-plugin-design](uplink-plugin-design.md),
section 4).

The `uplink` domain's document, its 45 s deadline and the 60 s confirm window
for an address change are [uplink-links-design.md](uplink-links-design.md),
sections 7 and 8, under [ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md)
and [ADR-0055](../adr/0055-address-controls-are-a-trial.md). The old
`uplink.conf`/`AUTHD_CMD` shape is historical: the command no longer runs.

## 3. What is not wired, and the reason

| not a control | why |
|---|---|
| the box's own address, its netmask, the WAN static quad | a wrong value strands the LAN the operator is reading the page through; it needs a session-survival design of its own |
| the WiFi channel's live read-back | a band's channel and width are rendered into hostapd's config and hostapd is restarted, but `v5wifid` has no channel getter yet, so the proof is the config the owner accepted plus the SSID read-back - not a spectrum measurement. Adding `dev <if> freq` is the next step |
| the DHCP `options{}` block | nothing in the GUI needs to move it yet; the model carries it and a page would be a free-form editor, which this plane does not grow |
| the shaping `stage` | the image holds `ifb0` up (`configs/net/net.json`); another ifb is not a form field, because a stage that is not up reads `stage-down` rather than shaping anything. The document still carries the key, and SSH can set it |
| firmware upload | [update.md](../runbooks/update.md) is the path; the browser path needs a streaming, digest-checked design |

## 4. The ledger

One row per attempt in `/data/v5/logs/control.tsv`:
`ts_ms \t domain \t changed-keys \t ok|reverted|error \t 0|1`, rotated at
4 MiB with one older copy. `GET /api/v1/control` returns each domain's newest row,
so a page can say what happened last without reading a log.
