# The uplink plugin, second generation: package, runtime and API (design)

> **Status: design accepted 2026-12-04, implemented 2026-12-05.** The host,
> the runner, the broker and the control plane ship; the private 802.1X
> package runs on the real wire. The decision is
> [ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md) (accepted);
> this page owns the detail a plugin's author and the host's implementer
> need. The document, the controls and the page are
> [uplink-links-design.md](uplink-links-design.md). The plan's rules are the
> historical page's section 3, and they did not change. The old
> `AUTHD_CMD` runtime is [uplink-plugin.md](../archive/reference/uplink-plugin.md), kept as
> history.

**Conclusion:** a plugin is a directory of text - a manifest and Lua - that
runs in a host with one table of functions, `v5`, and nothing else: no file,
no socket, no program. What it asks of the world is done for it by
`v5uplink`, over the one link it was started for, inside budgets the runner
sets. What it says back is one plan, validated by the rules that already
exist.

## 1. What a plugin is

| file | what it is | limit |
|---|---|---|
| `plugin.json` | the manifest: identity, links, capabilities, settings | 8 KiB |
| `<name>.lua` | Lua 5.4 source; the manifest's `entry` runs first, the others come through `v5.include` | 128 KiB each |

A package is a directory under `/data/v5/plugins/<id>/`, at most 8 `.lua`
files and 256 KiB of text; a box holds at most 8 packages. Regular files,
owned by root, no symlink, no other file. The id is the directory's name,
`[a-z][a-z0-9-]{1,23}`.

A package is data. The runner validates it **on every run**, the way it
checked a hook's path before the replacement, and a package that stops
validating is `absent` with the reason in the audit row. There is nothing to
install but the directory: root over SSH in this round (`tar xzf` into
`/data/v5/plugins/`), then `v5uplink plugins` to read the verdict.

## 2. The manifest

The schema is `v5.uplink.plugin.v1`:

```json
{
  "schema": "v5.uplink.plugin.v1",
  "id": "portal-example",
  "name": "Example portal",
  "version": "1.0.0",
  "entry": "main.lua",
  "links": ["wan"],
  "capabilities": { "http": true, "eap": false },
  "tls_unsynced": false,
  "fields": [
    { "key": "username",       "type": "string",   "label": { "en": "User name",           "zh": "账号" },              "required": true },
    { "key": "password",       "type": "password", "label": { "en": "Password",            "zh": "密码" },              "required": true },
    { "key": "login_url",      "type": "string",   "label": { "en": "Login URL",           "zh": "登录地址" },          "required": true },
    { "key": "probe_url",      "type": "string",   "label": { "en": "Probe URL",           "zh": "探测地址" },          "required": true },
    { "key": "session_ttl_s",  "type": "integer",  "label": { "en": "Session lifetime (s)", "zh": "会话时长（秒）" },
      "min": 60, "max": 3600, "default": 600 }
  ]
}
```

| key | what it says |
|---|---|
| `schema`, `id` | the schema is `v5.uplink.plugin.v1`; the id is the directory's name |
| `name`, `version` | shown on the page; `version` is `[0-9A-Za-z.-]{1,16}` |
| `entry` | the `.lua` file that runs first |
| `links` | the links it runs on: `wan` today. `wifi` is refused until that link exists |
| `capabilities` | what it will call: `http`, `eap`. A call to a capability not declared is refused at run time; a capability the image does not have refuses the package |
| `tls_unsynced` | whether `https` may go ahead unverified before the clock is set (section 9) |
| `fields` | the settings, at most 16, in the order the page shows them |

| type | the value | the page shows |
|---|---|---|
| `string` | up to 256 bytes of UTF-8, with no NUL and no control character | a text box |
| `password` | 4 to 256 bytes, the same rule; a secret (section 10) | a box that is never filled in, and the word *set* |
| `integer` | a whole number inside `min` and `max`, both required | a number box |
| `boolean` | `true` or `false` | a switch |
| `enum` | one of two to eight `values` | a choice |

A key is `[a-z][a-z0-9_]{0,23}`. `label.en` is required; a Chinese page shows
`label.zh` when there is one. A field that is `required` and has no
`default` refuses a document that leaves it out.

A plugin's own field is not the link's cadence. `login.interval_s` in the
link's document ([link design](uplink-links-design.md), section 3) is the
runner's fallback - the cadence of a run that is not a renewal. A session
plan's `ttl_s` overrides it, with half the session's life. A manifest field
has another name (`session_ttl_s` above), so that the two are never
confused on one page.

A package is refused - `absent`, the reason in the audit row - for an unknown
key anywhere, an id that is not its directory's name, a type not in the
table, a missing `label.en`, more than 16 fields, two fields with one key,
an `integer` without both bounds, a missing `entry`, and a `links` list that
is empty or names a link the image does not have.

## 3. What a plugin can reach: the `v5` table

| name | what it is | the limit |
|---|---|---|
| `v5.config` | the settings by key, as the document and the secret files give them | read-only |
| `v5.link()` | the link's facts: `id`, `kind` (`wire`), `device`, and `address`, `prefix`, `gateway`, `dns` when it has them | - |
| `v5.event` | why the run started: `boot`, `timer`, `link-up`, `address-change`, `manual` | - |
| `v5.clock_synced` | whether `v5timed` has set the clock | - |
| `v5.now()` | seconds since the epoch; meaningful only when `v5.clock_synced` | - |
| `v5.http.get(url, headers?)` | one GET over the link | 32 requests a run |
| `v5.http.post(url, body, headers?)` | one POST over the link | |
| `v5.http.request{method, url, headers, body}` | the general form; `method` is `GET`, `HEAD`, `POST`, `PUT` or `DELETE` | |
| `v5.eap.send(body)`, `v5.eap.recv(timeout_ms)` | one EAPOL body each way, on the link's wire (section 9) | 64 frames each way |
| `v5.hash.md5(s)`, `v5.hash.sha1(s)`, `v5.hash.sha256(s)` | a hex digest | 1 MiB a call |
| `v5.hash.hmac_md5(key, s)`, `hmac_sha1`, `hmac_sha256` | a hex MAC | |
| `v5.code.base64(s)`, `unbase64`, `hex`, `unhex`, `url_encode`, `url_decode` | encodings | 256 KiB a call |
| `v5.code.json(value)`, `v5.code.unjson(text)` | JSON, by the tree's own parser | |
| `v5.random(n)` | `n` random bytes | `n` at most 64 |
| `v5.sleep(ms)` | wait, inside the run's deadline | 10 s a run |
| `v5.get_state()` | the table the last run left, or `{}` | 4 KiB |
| `v5.set_state(table)` | leave a table for the next run | 4 KiB |
| `v5.log(text)` | one line in the uplink audit log, redacted | 64 lines of 200 bytes |
| `v5.include(name)` | the value another `.lua` file of the package returns | the package's files |
| `v5.fail(text)` | end the run as `failed`, with a redacted reason | - |
| `v5.plan(table)` | end the run with a plan | one |

Every HTTP answer is `{ status, headers, body, truncated, url }`: `headers`
by lower-case name, `body` the first 64 KiB, and `truncated` true when there
was more. A refusal raises a Lua error whose message is the refusal's code
and its text, so `pcall` catches it. An error nobody catches ends the run as
`failed`, with the error's first line as the reason.

`v5.include` takes a file's basename, `[A-Za-z0-9_-]{1,32}\.lua`, and
nothing else: no slash, no `..`, no name outside the package. A file is
loaded once a run; including a file that is being loaded raises an error,
`include cycle`.

The standard libraries are `_G` (without `dofile`, `loadfile`, `require` and
`print`), `coroutine`, `string` (without `string.dump`), `table`, `math` and
`utf8`. There is no `io`, no `os`, no `package` and no `debug`. `load` stays
for text only: a chunk that begins with Lua's bytecode signature is refused.

## 4. The plan

The plan is `v5.uplink.plan.v1`, in the two shapes the historical page's
section 3 defines: a network plan (an address, a gateway, a metric) or a
session plan (`ttl_s`). Its rules are unchanged and keep their 61 host
checks. The runner stamps the link's device into `interfaces`, as it stamped
`eth1` before the replacement.

A session plan sets the next run at half its life, as before. A run that ends
without `v5.plan` leaves a **withdrawal** - or removes the plan file when the
address path owns the port - exactly as the historical page's sections 5 and
6 say: a plugin that breaks costs the uplink its login, never the boot, the
LAN or the management channel.

## 5. A run, in order

1. `S36wan` at boot, or `v5uplink supervise` after it, asks for a run on a
   link.
2. The runner reads the link's document, resolves the plugin's id and
   validates the package.
3. It gathers what the plugin will be told: the settings (the document's
   values and the secret files), the link's facts from the device, the
   event, the state, and `time.synced` from the bus.
4. It makes the channel and starts the host in its sandbox (section 7). The
   host gets one `start` record and sees nothing else.
5. The host builds `v5`, sets its budgets and runs the entry.
6. The pure calls (`hash`, `code`, `random`) stay in the host. Every other
   call is a record to the runner, which checks the budget, does the work
   and answers.
7. The run ends by `v5.plan`, by `v5.fail`, by an uncaught error, by the
   host's exit, by an exhausted budget, or by the deadline.
8. The runner validates a plan with the existing rules, writes the plan file
   (or the withdrawal), the state file and the audit row, and publishes the
   link's fact.
9. `v5netd` applies the plan file on its tick, as today.

## 6. Limits

| what | the limit | why this one |
|---|---|---|
| wall | 15 s, then the process is killed | the old hook's deadline: a login must not hold a boot |
| interpreter steps | 50 million | ends an endless loop whatever the load; fixed when the host is measured on the box |
| interpreter memory | 8 MiB | many times any portal script |
| files, processes | none: no write, no fork | there is nothing to write and nobody to start |
| address space, CPU | 32 MiB, 10 s | the kernel's limits behind the interpreter's; a first number, measured on the box in section 14 |
| HTTP | 32 requests a run; 8 s and 16 KiB each; 64 KiB back | a login is a handful of exchanges; a scan is not |
| EAP | 64 bodies each way, 1500 B each | an EAP method is a few frames |
| sleep | 10 s a run | inside the wall, and counted |
| log | 64 lines of 200 bytes | the audit log is for rows, not transcripts |
| state | 4 KiB | a token and a time stamp |
| plan | one, 4096 bytes | as today |

A plugin that reaches a limit ends as `failed` or `rejected` with the
limit's name - `budget_instructions`, `budget_memory`, `http_refused`,
`forbidden` - in the audit row, in the state file and on the page.

## 7. What a plugin cannot do

| a plugin that wants to | is stopped by | proved by |
|---|---|---|
| read or write a file | its root is a tmpfs holding only its own text, read-only; `io` and `os` do not exist; a file-size limit of 0 | the surface test: a name that is not there |
| open a connection | no `socket` call passes seccomp, and its network namespace has no interface | the syscall test; the broker tests |
| run a program | no `exec` once the host has started, and no fork | the syscall test |
| see or signal a process | a pid namespace holding one process; `kill` is not allowed | the syscall test |
| become root again | no new privileges on `exec`; an account with no capability | the identity test |
| spend the box's time or memory | the interpreter's two budgets, the kernel's limits, the deadline | the budget tests, with small limits passed to the host |
| reach the LAN, the guest bridge, the USB link, the bearer or the box through `http` | the broker's destination rule (section 9) | the broker tests |
| name a MAC in a frame | the runner builds the Ethernet header (section 9) | the frame test |
| load a file that is not its own, or include a cycle | `v5.include`'s rule (section 3) | the include tests |
| check a certificate from 1970 | the clock rule | the clock tests |
| put anything into the kernel but the plan | the plan's validator, unchanged | its 61 existing checks |
| learn a secret that is not its own | only its own settings are in its `start` record | the document tests |
| leak its secret into a log | redaction (section 10) | the redaction tests |

The runner builds the confinement in this order, before the plugin's first
byte is read:

1. It **opens the host binary first**, because its path will not exist after
   the root changes.
2. It forks once. That process creates the namespaces - mount, pid, network
   (empty), ipc, uts - and **forks again**: a pid namespace takes effect for
   the children of the process that created it, so the second is PID 1 of
   the new namespace, and it becomes the host.
3. The second process swaps the root for the tmpfs, drops to the account,
   sets the limits and the first seccomp filter, and starts the host through
   the open descriptor (`fexecve`): the one `exec` of a run.
4. The host adds a second, stricter seccomp filter before it reads a byte of
   the plugin.
5. The first process waits for the host and passes its exit status up. The
   deadline kills the host, and with it the namespace's only process.

The account is a new system user, `v5plug`, with no password record, no
shell and no home ([link design](uplink-links-design.md), section 10).

## 8. Events and state

| event | when | what a plugin usually does |
|---|---|---|
| `boot` | `S36wan`, after the link's address path | the whole login |
| `timer` | the cadence: the link's `interval_s`, or half a session's `ttl_s` | renew, or find it is still up and say so |
| `link-up` | the link's carrier came back; the runner looks once a second while it supervises | log in again |
| `address-change` | the link's address or gateway changed | log in again: a portal binds its session to the address |
| `manual` | `v5uplink run --link wan` by hand | the whole login |

Two rules keep a flapping link quiet: one run on a link in any 15 s, and
after a `failed` run the next try waits twice the last wait, never more than
the cadence.

`v5.set_state` is the plugin's memory. It lasts across runs and across
reboots. What it is kept as is section 10's.

## 9. The broker's rules

### 9.1 `http`

1. **Over the link, and only over it.** The socket is bound to the link's
   device, and to its address when it has one, so no request can leave by
   the bearer or by the LAN.
2. **`http` and `https` only.** Userinfo, another scheme or a fragment is
   `http_refused`.
3. **Any destination but these.** Every address of the box; every subnet of
   the network model ([net.json](../../configs/net/net.json)): the LAN, the
   guest bridge and the USB management link; the bearer's subnet; and
   `0.0.0.0/8`, broadcast, link-local, loopback and multicast. The rule is
   read from the model, not copied into the runner. The link's gateway and
   the venue's own addresses are where a portal lives, so they are allowed.
4. **No IPv6 in this version.** A bracketed literal is `http_refused`, and
   so is a name that has only AAAA answers. An IPv4 address in its
   IPv6-mapped form is that IPv4 address to rule 3.
5. **A name is resolved once, and the connection goes to the address that
   was checked.** The link's own resolvers - the ones its lease or its
   static document gave - answer, over the link. The answer is checked
   against rule 3, and the connection is made to that address, with the
   name as `Host` and as SNI. There is no second lookup for a name to
   answer differently. No resolver on the link is `http_refused`.
6. **A redirect is an answer, not an order.** A 3xx comes back with its
   `Location`, and the plugin decides.
7. **HTTP/1.1, no proxy, no `CONNECT`.** A chunked body is decoded; a
   malformed one is `http_refused`.
8. **TLS is verified** against the image's trust store.

### 9.2 The clock rule

Before `v5timed` has set the clock, no certificate can be verified
([time-service](time-service.md)). So `https` is refused with
`clock_unsynced`, and a plugin can say so and stop. A manifest with
`tls_unsynced: true` asks for the request to go ahead unverified; the audit
row of that run then carries `tls=unverified` and the certificate's SHA-256,
and the page shows the word.

### 9.3 `eap`

On a wire link only. The runner holds the packet socket on the link's device
and passes EAPOL frames (ethertype `0x888e`) and nothing else. The plugin
writes the **body** - the EAPOL type and the EAP packet - and the runner
builds the Ethernet header around it: the link's own source address, and the
PAE group address that 802.1X fixes for EAPOL, or the authenticator's own
address for a reply. `v5.eap.recv` returns the next body, or nothing after
the wait.
A plugin cannot name a MAC, in a plan or in a frame. The first helper set is
chosen when this capability is built (section 16).

## 10. Secrets and redaction

- A `password` field is never in the document. The control engine writes it
  to `/data/v5/secrets/uplink/<link>/<plugin>/<key>` (0600), as the WiFi
  domain writes a passphrase today, and reads back only that it exists, as
  `<key>_set`.
- The runner reads the secret files when a run starts and puts the values in
  the `start` record. They are on no command line, in no environment
  variable, and in no file the plugin's sandbox can see.
- **Every word the plugin says is redacted before it is written anywhere** -
  a log line, a failure's reason, an error message, a plan's note, anything
  it printed before it ended.
- **The whole text is redacted first and cut to its length afterwards.** A
  secret that straddles a limit is gone before the cut could split it.
- **The patterns are the secret and the forms a portal asks for**: itself;
  percent-encoded, as `curl` writes it; base64, in either alphabet, with or
  without padding; and hex. A script that builds a request body out of its
  password, and then logs the body, logs asterisks.
- A password of fewer than 4 bytes is refused when the document is checked:
  too short to redact without turning a line into asterisks.
- **The plugin's state is stored like a secret and nothing more.** It lives
  beside them, 0600, is on no fact and in no page, and only the plugin reads
  it. Its values are not redaction patterns: they are the plugin's own data.

## 11. The protocol under the script

For a second host - a shell host, say - this is all it has to speak: JSON,
one object to a record, over a `SOCK_SEQPACKET` socketpair, each record at
most 64 KiB.

| direction | the record |
|---|---|
| runner to host, once | `{"op":"start","proto":"v5.uplink.proto.v1","plugin","version","link","event","config","state","clock_synced","limits"}` |
| host to runner | `{"id":N,"op":"http"}` with `method`, `url`, `headers`, `body`; `eap_send` with `data` (the EAPOL body, base64); `eap_recv` with `timeout_ms`; `sleep` with `ms`; `log` with `text`; `state_set` with `value`; and once `plan` with `plan` or `fail` with `text` |
| runner to host | `{"id":N,"ok":true, ...}`, or `{"id":N,"ok":false,"code","text"}` |

The pure helpers need no record; a host implements them itself. A host that
exits without `plan` or `fail` is `failed`, `no_result`. The runner trusts
the channel's grammar and its budgets, and nothing the host says about
itself.

## 12. Writing a plugin

1. **The directory**: `plugin.json` from section 2 and `main.lua`.
2. **The script**, against the table in section 3:

```lua
-- A portal that wants one form POST, and answers a probe with 204.
local cfg = v5.config

local probe = v5.http.get(cfg.probe_url)
if probe.status == 204 then
  return v5.plan{ ttl_s = cfg.session_ttl_s }      -- the session is already up
end

local form = "user=" .. v5.code.url_encode(cfg.username) ..
             "&pass=" .. v5.code.url_encode(cfg.password)
local answer = v5.http.post(cfg.login_url, form,
    { ["Content-Type"] = "application/x-www-form-urlencoded" })
if answer.status ~= 200 or answer.body:find("denied", 1, true) then
  return v5.fail("the portal refused the login (HTTP " .. answer.status .. ")")
end

v5.set_state({ last_login = v5.now() })
return v5.plan{ ttl_s = cfg.session_ttl_s }
```

3. **The workstation**: a simulator runs the host built for the workstation
   against a broker that answers from a recorded file, with the same budgets.
   No box is needed until the protocol is right.
4. **The box**: copy the directory in, `v5uplink plugins` for the verdict,
   `v5uplink run --link wan` for one run, then the audit log. Every run is
   one row in `/data/v5/logs/uplink.log`: the time, the link, the plugin and
   its version, how it ended, the reason word, the plan's word, `tls`, the
   number of requests, the milliseconds. The GUI's Logs page tails it.

## 13. How this maps to OpenWrt

| OpenWrt | here |
|---|---|
| `/lib/netifd/proto/<x>.sh` | `/data/v5/plugins/<id>/`: `plugin.json` and `main.lua` |
| `proto_<x>_init_config` declaring options | the manifest's `fields`, rendered by the page |
| UCI: `option proto`, the options | one document, `uplink.json` ([link design](uplink-links-design.md)) |
| netifd's JSON in and out | the plan out; the `v5` table in |
| the handler runs as root | the host runs as `v5plug`, confined |
| `opkg` | a directory of text; SSH this round |
| an init script with a `START` order | nothing to learn: the runner owns when a plugin runs |
| `/etc/hotplug.d` | the events of section 8 |

## 14. Measured, and not measured

| the claim | its state | where |
|---|---|---|
| the kernel has namespaces, cgroups and seccomp | in the tree | [10-base.conf](../../configs/kernel/fragments/10-base.conf) |
| the image has one interpreter and no unprivileged account | in the tree | the BusyBox fragment, `passwd` |
| a Lua 5.4.9 probe - the interpreter and six libraries, no `v5` table - is 268,608 B, 111,688 B under xz | measured 2026-12-04 | (local workstation capture) |
| `v5webd`, with the same OpenSSL, is 6,623,040 B | measured, alpha.33 | its release notes |
| the web bundle is 235,514 B in 26 files, of a 262,144 B budget | in the tree | [webcheck](../../tools/check/webcheck.py) |
| what 50 million interpreter steps cost on the box | **not measured** | the host's own round |
| whether 32 MiB of address space is room enough for the host | **not measured** | the host's own round |
| `v5uplink`'s size with OpenSSL | **not measured** | the broker's round |
| that the confinement holds on this kernel | **not measured** | the sandbox's drill |

## 15. Host tests

Each is written red first, against the feature it exists for:

| area | the test | without the feature it fails because |
|---|---|---|
| manifest | the smallest valid manifest is accepted, and each refusal of section 2 has one case | there is no parser |
| charset | a `string` or a `password` with a NUL or a control character is refused by the checker | no rule refuses it |
| surface | after the sandbox is built, `_G`'s names are exactly the allowed ones; `io`, `os`, `package`, `debug`, `require`, `dofile`, `loadfile` and `string.dump` are nil | the interpreter is whole |
| budgets | an endless loop, a memory hog, a 4 KiB-plus state and a 33rd request each end with their limit's name, with small limits passed to the host - no wall clock is asserted | nothing stops them |
| broker | each `http` refusal; an address inside the guest bridge's or the USB link's subnet refused while the same address outside them is allowed; an IPv6 literal refused; an IPv6-mapped answer refused; a name resolved only through the link's resolvers, against a fake resolver; a name whose second answer would differ connected once, to the address that was checked, with the name in `Host` and in SNI; a truncated body that says so; a 3xx returned with its `Location` | there is no broker |
| clock | `https` before the sync is `clock_unsynced`; with the opt-in it goes, and the audit row says `unverified` | no rule |
| redaction | a secret and its percent-encoded, base64 and hex forms, placed in a log line, in a `fail` text, in an error and in a plan's note, reach neither the audit row, nor the state file, nor the fact, nor stderr; a secret straddling the cut of a 200-byte line is removed | it is written |
| frames | `v5.eap.send` puts the link's own source address and the PAE address into the Ethernet header, whatever the plugin sent | the plugin could name a MAC |
| include | a name with a slash or with `..` is refused; a cycle raises an error; a file is loaded once | there is no rule |
| per link | the plan of a `wan` run names `eth1`; an unknown link is refused; two links' files are independent, against a stub second link | one global state |
| protocol | a host that exits without a result is `failed`, `no_result`; a record over 64 KiB is refused | the runner would believe a silent host and an unbounded record |
| confinement | on Linux: the syscall refusals of section 7, skipped where the venue has no seccomp - by capability, not by platform name | no sandbox |

The on-box drill, once there is an image: the stub sequence of the historical
page's section 9, ported to a package - a good plan, `v5.fail`, an endless
loop, a prose plan, an oversize plan, a package that stops validating - each
ending in the state and the reason word this page names; one redaction in
`uplink.log`; and, last, the operator's private plugin logging in on the
real wire, which is the replacement proof the
[substitution protocol](../archive/reference/substitution-protocol.md) asks for: the new runner
against the baseline that was the old hook logging in.

## 16. Open items

1. The interpreter's step budget in milliseconds on the box: measured when
   the host is built, then fixed here.
2. Whether 32 MiB of address space is room enough for the host, measured on
   the box in the same round.
3. `v5uplink`'s size once it links OpenSSL.
4. The EAP helper set: MD5 and GTC need only hashes; MSCHAPv2 and the
   tunneled methods need more, and decide then.
5. Whether packages are signed, and whether the browser may upload one. The
   package's form makes an upload a bounded body with a digest; the update
   chain's key ceremony would own a signature.
6. A second host for shell scripts, on the protocol of section 11.

## 17. Where the code lives

| file | what it is |
|---|---|
| `src/v5plugin/` | the host: the Lua state, the `v5` table, the budgets, the protocol's client side |
| `src/v5uplink/v5uplink.c` | the runner: the package's validation, the confinement, one instance per link |
| `src/v5uplink/pluginmanifest.c` | pure: the manifest's parser and its refusals |
| `src/v5uplink/pluginbroker.c` | the broker: HTTP over the link, EAP frames, the clock rule, redaction |
| `src/v5uplink/uplinkplan.c` | unchanged: the plan's rules |
| `tools/build/lua_build.py` | the pinned source, built once, for the host |
| `sources.lock` | one row |
