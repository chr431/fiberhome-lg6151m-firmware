# V6 Uplink Authentication Contract (`lg6151m.uplink.contract.v3`)

> Status: **active (`ADR-0067`, `ADR-0068`)**. V6 replaces the V5 confined Lua
> runner (uplink-plugin-design.md) with native
> OpenWrt `netifd` protocol handlers packaged alongside a helper binary/script
> and a LuCI protocol page.

**Contract Identifier:** `lg6151m.uplink.contract.v3`  
**Package Metadata Key:** `LG6151M_UPLINK_CONTRACT:=v3`

---

## 1. Package Layout and Runner Contract

A V6 uplink authentication plugin is distributed as a standard OpenWrt package
(out-of-tree or feed) declaring `LG6151M_UPLINK_CONTRACT:=v3` in its package
`Makefile`. Each plugin owns a unique protocol name `<proto>` and installs:

1. `/lib/netifd/proto/<proto>.sh` — `netifd` protocol handler implementing:
   - `proto_<proto>_init_config` (declaring every UCI option the protocol uses)
   - `proto_<proto>_setup` (validating required options, staging `0600` runtime config, launching the helper via `proto_run_command`)
   - `proto_<proto>_renew` (triggering re-authentication or session refresh)
   - `proto_<proto>_teardown` (stopping the helper via `proto_kill_command` and removing runtime config/status files)
   - `add_protocol <proto>` registration
2. A helper executable or script invoked under `procd`/`netifd` supervision (plus an optional `netifd` event callback script, e.g. `/lib/netifd/<proto>.script`).
3. `/www/luci-static/resources/protocol/<proto>.js` — LuCI `network.registerProtocol('<proto>', ...)` form rendering only options declared by `proto_<proto>_init_config`.

Packages MUST NOT claim a different contract version in
`LG6151M_UPLINK_CONTRACT`. There is no browser plugin uploader, Lua sandbox host,
or `/data/v5/plugins` directory on V6 (`ADR-0067` decisions 5 and 6).

---

## 2. Supported Profiles and Allowed Side Effects

Per `ADR-0067` decision 2 and `ADR-0068` decision 3, two profiles are conforming:

1. **L2 authentication + static interface configuration profile** (e.g. `dot1x_md5`):
   - Authenticates at layer 2 (EAPOL / EAP-MD5 or another L2 method) and applies only the target interface's own operator-declared IPv4/IPv6 address, prefix, gateway, DNS servers, and route metric through `netifd` (`proto_init_update` / `proto_send_update`).
2. **Session-only / captive-portal profile (future WiFi bridging and web portals)** (`ADR-0068` decision 3):
   - Runs over an already-addressed `netifd` interface (DHCP or static) to complete web portal authentication and renew leases/sessions (`proto_<proto>_renew`), reporting session state without touching unrelated interfaces, firewall zones, sysctl knobs, or MAC addresses.

**Safety boundary across both profiles:**
- Only the owning interface (`$IFNAME` / `$INTERFACE`) may be updated through `netifd`.
- Plugins MUST NOT invent addresses or gateways not supplied by operator configuration or DHCP lease state.
- Plugins MUST NOT inject hardcoded public DNS resolver defaults (`223.5.5.5`, `119.29.29.29`, `8.8.8.8`, `8.8.4.4`, `1.1.1.1`, `9.9.9.9`) (`ADR-0064` decision 7). DNS servers are passed to `netifd` only when explicitly configured or obtained from upstream DHCP/ISP.

---

## 3. First Profile Options (`dot1x_md5`)

| Option | UCI / `init_config` type | LuCI control rule | Notes |
|---|---|---|---|
| `username` | `string` | required text | Auth identity |
| `password` | `string` | masked secret field (`o.password`), required | Never passed via `argv`, env, or logs |
| `ipaddr` | `string` (CIDR4) | optional CIDR4 | Operator-declared static IP/prefix |
| `gateway` | `ip4addr` | optional IPv4 | Operator-declared default gateway |
| `dns` | `string` | optional IPv4 list | Empty by default; no hardcoded public DNS |
| `metric` | `int` | optional uinteger | Interface route metric |
| `keepalive_timeout` | `int` | optional uinteger | Keepalive watchdog seconds |
| `tail_ip` | `ip4addr` | optional IPv4 | Protocol tail override |
| `server_mac` | `macaddr` | optional MAC | Authenticator MAC override |
| `start_interval` | `int` | optional min 1 | Initial probe interval (s) |
| `fail_retry` | `int` | optional min 1 | Retry backoff delay (s) |

---

## 4. Credential and Secret Handling

- Secrets (`password`, session tokens, cookies) MUST be passed to the helper via a regular mode-`0600` runtime file (created under `umask 077` with explicit `chmod 0600`), NEVER in command-line `argv` or inherited process environment variables.
- Helpers MUST inspect the runtime config file with `fstat()` and refuse group/world-accessible modes (`(st_mode & 0077) != 0`).
- Helper logs (stderr / `logd`), `.status` files, and `netifd` status notifications MUST redact or omit passwords and session secrets.
- `proto_<proto>_teardown` MUST remove runtime config and status files under `/var/run/`.

---

## 5. Cross-Repository Conformance Checklist

Private and third-party V6 uplink plugin repositories integrate only via this contract identifier:

1. Package `Makefile` declares `LG6151M_UPLINK_CONTRACT:=v3`.
2. Private package `README.md` documents `lg6151m.uplink.contract.v3` and its `netifd` protocol name.
3. Unit tests verify option parity between `<proto>.sh` (`init_config`) and `<proto>.js` (`taboption`), `o.password = true` on secret fields, refusal of non-`0600` config files, redaction of credentials in logs/cmdline/status, and zero hardcoded public DNS defaults.
4. Compatibility table transitions are governed by [COMPATIBILITY.md](../../COMPATIBILITY.md): a V6 row with Plugin API `v3` is added only once a V6 release exists.
