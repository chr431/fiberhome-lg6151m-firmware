# The gateway GUI: API, limits, auth and what it refuses to do

> **What this page owns:** the HTTP contract of `v5webd` - endpoints, limits, the
> auth flow, the freshness rule, the page inventory and the `web.*` facts - plus
> the two rules the review asked for: how the GUI grows when the network layer
> grows, and who decides a setting. It does **not** own the decision (that is
> [ADR-0026](../archive/adr/0026-gui-plane.md)), the socket measurement
> ([port-surface.md](port-surface.md)) or the health rows
> ([health-plane.md](../archive/reference/health-plane.md)). The GitHub Primer
> frontend architecture (4-group sidebar, dark/light tokens, `ui.js` primitives)
> is specified in [ADR-0057](../archive/adr/0057-gui-primer-design-system.md) and
> [gui-design-system.md](../archive/reference/gui-design-system.md).

## 1. The shape

One process, `/usr/sbin/v5webd`, started by `v5super` from
`/etc/v5/services/v5webd.svc` with `required = 0`. Two listeners, and the
transport is a **mode**: exactly one of the first two rows is in force, and the
mode decides the port as well as what the answers promise.

| surface | who reaches it | what it says |
|---|---|---|
| TCP 80 on `br-lan` (dual-stack wildcard, **cleartext**) - the default | a browser on the LAN | the bundle, the API, `/healthz` ([ADR-0039](../archive/adr/0039-gui-cleartext-plane.md)) |
| TCP 443 on `br-lan` (**TLS 1.2+ only**) - `--tls on` | a browser on the LAN | the same surface; every answer carries HSTS and the cookie is `Secure` ([ADR-0028](../archive/adr/0028-gui-tls.md)) |
| TCP 80, in `--tls on` | a browser that typed the address | `308` to the TLS URL - or `405`/`421`/`400`; never a body ([ADR-0029](../archive/adr/0029-cleartext-redirect.md)) |
| `/run/v5/webd.sock` | the supervisor's probe, `v5ctl`, an operator on the box | `PING`, `STATUS` (`v5.webd.status.v1`, which reports `transport`, `tls` and the fingerprint), `QUIT` |

The nftables input chain admits 80 and 443 on `br-lan` only, so the guest bridge
and the WAN cannot reach either - the same boundary SSH already relies on. In
`--tls on` the redirect row is bound only while 443 is, and it serves no content
of any kind. The dev transfer channel that used to own 80 is SSH now
(`tools/devkit/push.py`), and while the GUI is up `devput.py` refuses the port
whichever mode is running, because `web.transport=http` (or `web.redirect=1`)
says the GUI owns it.

**Cleartext is the default, deliberately.**
[ADR-0039](../archive/adr/0039-gui-cleartext-plane.md) took that decision on the
operator's explicit acceptance: a self-signed certificate cannot be verified by
any client, so its first visit is a browser warning, and products that scan HTTPS
block the page outright rather than let an unverifiable chain through - a
gateway nobody can open is not a secure gateway. What self-signed TLS bought was
a defence against a *passive* sniffer; an active attacker on the broadcast
domain serves his own leaf and gets the same click-through.

Everything that is not transport stays in both modes: deny-by-default (no
credential record, no port), memory-only sessions, a per-session CSRF token, the
Host check that defeats rebinding, the per-source throttle, PBKDF2 at 100k. A
box told to speak TLS that cannot mint or load its certificate opens no port
either - the same rule as a missing credential.

**Deny by default:** without a credential record the daemon binds no TCP at all
and publishes `web.state=unprovisioned`. A fresh image provisions the record
from its published default password ([§3](#3-authentication)), so this is the
state of a box whose `/data` cannot be written, not of a new one. The unix
socket exists either way, so the supervisor's probe is honest about a process
that is up and deliberately not serving.

## 2. Limits

Every number is a constant in `src/v5webd/web_core.h`.

| limit | value | why |
|---|---|---|
| concurrent connections | 8 | a LAN management surface, not a web server |
| request head | 8 KiB, 48 headers, 512 B per value | bounded parse, 431 past it |
| request body | 64 KiB | only `/session`, `/password`, `/render`, `/config` |
| per connection | 128 requests, 5 s idle (one clock bounds a stalled request too) | keep-alive for the 1 s poll, bounded |
| static asset | <= 1 MiB, `ETag`/`If-None-Match`, whole-file read | the bundle is text and small |
| upstream wait | 500 ms per call, no cache | a page asks its producer at most once per poll; a slow daemon yields *unknown*, never a stale number |
| response | JSON <= 128 KiB | a larger document is refused and renders *unknown*; nothing is silently truncated |
| redirect request | 1 KiB head, 16 headers, one request per connection | it answers one status; no keep-alive, no body, 5 s deadline |

Protocol subset: HTTP/1.0 and 1.1, `GET`/`HEAD`/`POST`/`DELETE`. **No chunked
transfer-encoding** (refused, never guessed), no multipart, no upgrade. TLS is
the only way in: floor 1.2, AEAD suites only (`ECDHE+AESGCM` / `CHACHA20`), no
tickets, no renegotiation, TLS 1.3 when the client offers it. The handshake is
driven by the poll loop, so a silent peer costs a slot and its 5 s deadline, not
a stalled daemon. Every response carries `X-Content-Type-Options: nosniff`, `Referrer-Policy:
no-referrer` and a CSP of `default-src 'self'; script-src 'self'; style-src
'self'; img-src 'self' data:; connect-src 'self'; frame-ancestors 'none';
base-uri 'none'`.

## 3. Authentication

One account, `admin`, and one credential: a PBKDF2 record at
`/data/v5/secrets/gui.passwd` (0600).
[ADR-0027](../archive/adr/0027-gui-password.md) replaced the provisioned token that
ADR-0026 shipped; a token was a copy-paste chore at every sign-in and a password
is what an operator expects from a gateway.

**The record** (`v5.gui.credential.v1`) is a document, not a blob:

| field | rule |
|---|---|
| `schema` | `v5.gui.credential.v1`, else the whole file is refused |
| `user` | `admin` |
| `algo` | `pbkdf2-hmac-sha256` |
| `iterations` | 1000 .. 2000000; the writer uses 100000 |
| `salt` | 32 hex (16 bytes from `/dev/urandom`) |
| `hash` | 64 hex: PBKDF2 over one 32-byte block |
| `must_change` | 1 while the image default still signs in, 0 afterwards |
| `changed_ms` | wall clock of the write, for display only |

The file must be regular, must carry no group or other permission bits, and must
be owned by root when the daemon is root. Anything else is refused as a whole:
no credential, `web.state=unprovisioned`, no TCP listener.

**First run.** If the record is absent the daemon writes one from the **image
default password** with `must_change=1` before it binds (`v5webd --provision`
does the same by hand, refusing an existing record). The default is published on
purpose - it is a handover credential, not a secret - and it dies at the first
sign-in: a session minted while `must_change=1` may change the password and do
nothing else, so every device fact answers `403 password_change_required`.

**The flow.**

1. `POST /api/v1/session {"password":"..."}` runs PBKDF2 over the attempt and
   compares the derived key in constant time. Success mints a 32-byte session id
   held only in memory, sets `v5s=<sid>; Path=/; HttpOnly; SameSite=Strict`, and
   answers `{"user":"admin","must_change":bool,"csrf":"..."}`. Sessions: 8
   maximum, 30 min idle, 8 h absolute, all dropped on SIGHUP, on restart, and
   when the credential file changes on disk.
2. `GET /api/v1/session` returns the same document for the caller's own session.
   It is the one data endpoint a pending session may use, because the change form
   needs the CSRF value after a page reload.
3. `POST /api/v1/password {"current":"...","new":"..."}` re-checks the current
   password, applies the policy, builds a record with `must_change=0`,
   **persists it first**, adopts it only if the write succeeded, and drops every
   other session. A wrong current password counts as a sign-in failure, so the
   change form cannot be used to brute-force.
4. Every mutating request needs `X-V5-CSRF` equal to the session's token, and
   `Host` must be one of the box's own addresses or names (421 otherwise - DNS
   rebinding).
5. Throttle: 5 failures per 60 s per source address locks that source for 300 s;
   30 failures per 60 s globally locks every source for 60 s. A failure is one
   log line with no password material and increments `web.auth_failures`.

**Policy for a new password:** 10 to 128 bytes, no control characters, not one
repeated character, not the image default, and not on the short refusal list
(`password1`, `1234567890`, `qwertyuiop`, `admin12345`, `v5gateway1`,
`changeme12`). The server is the authority; the form's `minlength` is a hint.

**KDF cost.** 100000 iterations of PBKDF2-HMAC-SHA256 via OpenSSL 3.5.9
(ARMv8 SHA-2 instructions) cost **0.26 s** steady-state on this box (measured
2026-12-07 on `5.0.0-alpha.46.dev.1`: `0.68 s` on the first cold call after
boot, `0.26 s` across all subsequent attempts; down from `1.45–1.47 s` in the
prior scalar C implementation). The hash runs in the daemon's single thread, so
one sign-in stalls the poll loop by that much - a snapshot in the same session
answers in ~30 ms. The throttle bounds the rate: five attempts a minute per
source cost ~1.3 CPU-seconds a minute, and the 30-a-minute global cap costs
~7.8 - a fraction of one core (was 7.4 and 44 before OpenSSL). The 15 s
staleness window on `web.serving` stays nearly two orders of magnitude above a
single attempt. The iteration count lives in the record, so raising it is a
rewrite, not a migration; a 20k record written before 2026-11-21 still verifies
at its own count.

**Break-glass.** `v5webd --reset-password` (root, over SSH) rewrites the record
with the image default and `must_change=1`. A running daemon notices the change
on the next sign-in attempt, reloads the record and drops every session, so
forgetting the password costs one SSH command rather than a reflash.

**Known and accepted:** (a) in the default mode the plane is cleartext on
`br-lan`, so a host there can read the password crossing the wire and replay the
cookie until it expires ([ADR-0039](../archive/adr/0039-gui-cleartext-plane.md)) -
accepted against the alternative of a self-signed certificate that the LAN's
security software refuses; (b) started with `--tls on` the certificate is
self-signed, so the first visit is a browser warning and trust is established
once, by comparing the fingerprint the daemon logs with the one the browser
shows - trust-on-first-use on a LAN, stated plainly; (c) the image default is a
published string, so any host on the LAN can take over a box that has never been
signed in to. The mitigations are scope (the listener is `br-lan` only, and the
guest bridge and WAN are not admitted), the whole middleware above the transport
(§3), a pending session that can read nothing, a default that dies on the first
write, and - for (a) - a line on the sign-in form that says the transport is
cleartext. (b) is [ADR-0028](../archive/adr/0028-gui-tls.md); (c) is
[ADR-0027](../archive/adr/0027-gui-password.md).

## 4. Freshness, and why nothing is ever green by accident

`/api/v1/snapshot` carries `state.age_ms` and `health.age_ms` (from the file's own
`ts_ms` and mtime) and a three-valued `freshness`: `ok` at or under 3 s, `stale`
past it, `unknown` when the document cannot be read or parsed. The page renders
that word as a badge and prints the age next to it; a producer that is down makes
its panel *unknown*, never a stale number, and never red on behalf of a second
producer.

The client posts the generation it painted to `POST /api/v1/render`, which appends
`ts_ms, generation, t_client_ms, age_ms, source, result` to
`/data/v5/logs/lag_audit.tsv` - reliability R2.5's `t_render`. The file rotates at
4 MiB and keeps one older copy; the endpoint writes **at most one row a second
across the whole box** (a repaint-per-second page is the intended rate, and eight
sessions must not turn the ledger into a write amplifier).

## 5. The API (v1)

| method + path | purpose | auth |
|---|---|---|
| `GET /` and the bundle | the SPA | none |
| `GET /healthz` | `{"alive":true}`, nothing else | none |
| `POST /api/v1/session` | password -> session + CSRF | the password |
| `GET /api/v1/session` | the caller's own identity, state and CSRF | session |
| `POST /api/v1/password` | set a new password | session + CSRF (+ current password) |
| `DELETE /api/v1/session` | logout | session + CSRF |
| `GET /api/v1/snapshot` | state, health, services, freshness, CSRF | session |
| `GET /api/v1/facts` | every fact, age, secret-shaped keys excluded | session |
| `GET /api/v1/doc?src=&verb=` | one producer document, raw | session |
| `GET /api/v1/net` | v5netd `STATUS` + `DUMP` | session |
| `GET /api/v1/dhcp` | pools + leases | session |
| `GET /api/v1/traffic?range=&by=` | the statistics reader's query: hourly buckets for a week or a month, by egress or by device ([traffic-stats](../archive/reference/traffic-stats.md)) | session |
| `GET /api/v1/forwards` | the portmap overlay + whether it is editable | session |
| `POST /api/v1/forwards` | replace the overlay: v5nft judges it, then applies it (the `ports` domain of the control plane) | session + CSRF |
| `GET /api/v1/control`, `GET/POST/DELETE /api/v1/control/<domain>` | the control plane: list, view, apply, back-to-default - five domains, one protocol ([control-plane.md](control-plane.md), [ADR-0030](../archive/adr/0030-control-plane.md)) | session (+ CSRF to write) |
| `POST /api/v1/system/reboot` | 202, then the poll loop reboots | session + CSRF |
| `GET /api/v1/sms` | list stored SMS messages via `v5modemd sms list` (MIPC `0x0607`, PDU mode; the text-mode reader behind it; a deferred job, ADR-0034) | session |
| `POST /api/v1/sms/send` | send one SMS via `v5modemd sms send`: `AT+CMGS` in PDU mode with the PDU of one message (160 GSM 7-bit septets or 70 UCS2 characters; a longer text is refused before anything is sent), `AT+EMGS` only when the modem refuses it; the answer's `ok` is the contract, `via` says which went ([ADR-0047](../adr/0047-modem-ims-netagent.md) item 6) | session + CSRF |
| `POST /api/v1/sms/delete` | delete one or more SMS slots via `v5modemd sms delete` (MIPC `0x0609`, `AT+CMGD` behind it; a deferred job) | session + CSRF |
| `GET /api/v1/ssh` | the operator SSH keys at `/data/v5/etc/authorized_keys` | session |
| `POST /api/v1/config`, `POST /api/v1/config/reset` | write a schema-declared key (409 today: no consumer) | session + CSRF |
| `POST /api/v1/ssh` | replace the operator keys: validate every public-key line, write 0600 atomically, stage into `/etc/dropbear` and `/root/.ssh` (ADR-0058; the System group's Access page) | session + CSRF |
| `GET /api/v1/logs?file=&n=`, `GET /api/v1/incidents` | bounded tails | session |
| `POST /api/v1/services/{unit}/{start|stop|restart}` | supervisor action | session + CSRF |
| `POST /api/v1/render` | the lag beacon | session + CSRF |

Errors are `{"schema":"v5.web.error.v1","error":{"code","message","retry_after_s"}}`
over 400/401/403/404/405/409/413/421/429/431/500/502/504. A provider's own error
body is passed through unchanged, so a 403 from the action path names its reason.

The auth codes a client can key on: `auth_failed` (401), `rate_limited` (429,
with `retry_after_s`), `unprovisioned` (503), `password_change_required` (403,
the pending gate), `wrong_password` (403, the current password on a change),
`weak_password` (400, with the rule it broke), and `store_failed` (500, the
record could not be written - the old password still stands).

## 6. When the network layer grows

| what the new feature adds | GUI work |
|---|---|
| a published fact (`network.foo`) | **none** - the Facts page renders the whole map |
| a field in a proxied document | **none** - the Document view renders the tree under a schema banner |
| a model key | read: none; editable: a Settings row **only when a consumer exists** |
| a page | one ES module (`mount`/`update`) plus one `PAGES` entry in `app.js` |
| a write | one `web_core.c` route, the owning validator borrowed, tests |

Three guards keep that honest, all in the gates: a conformance test that an
unknown fact key and an unknown document field both render, and
`tools/check/webcheck.py`, which refuses an external URL, a DOM-injection sink, an
inline script, a dead page module, a bundle over 256 KiB, and (section 8.3) a
language whose catalog drifted from the others. The server excludes any
fact key shaped like a secret (`psk|key|pass|token|secret|imsi|iccid|msisdn|apn`),
so "render everything" cannot become "leak everything".

## 7. Defaults, settings, and who wins

The ladder, from weakest to strongest: **image default** (`/etc/v5/...`, read-only
squashfs) < **user document** (`/data/v5/cfg/v5.json`, `v5.cfg.v1`) < **domain
overlay** (`/data/v5/etc/*.env`, `portmap.json`) < **runtime plan**
(`/run/v5/*-plan.json`, written by a daemon and expiring).

The GUI **renders** that ladder; it does not decide it. Each key shows its image
default, its user value, its effective value taken from the owning daemon's own
document ("the device wins"), and the source. Rules:

- **The ladder has consumers now, but not this one.** A control writes the
  `v5.schema.json` document nowhere: the five domains of
  [control-plane.md](control-plane.md) own their own files, and
  `POST /api/v1/config` still answers 409 `not_consumed` because nothing reads
  the *user document*. A key whose domain owns it shows a control link on the
  Settings page instead of a second form; the retirement of that document is
  P3.7b, still open.
- Writes go through `v5cfg` (atomic rename, three-deep backup, 409 on a version
  conflict), never a last-writer-wins file write.
- SSH remains able to set everything: the GUI is never the only way in, which is
  what keeps a locked-out operator recoverable.

## 8. Pages and the view contract

### 8.1 The pages

Four groups in the persistent sidebar navigation ([ADR-0057](../archive/adr/0057-gui-primer-design-system.md),
[gui-design-system.md](../archive/reference/gui-design-system.md)):

| group | page | what it is for |
|---|---|---|
| Overview | Home | operational summary (stat tiles), active path, password state, quick navigation |
| Overview | Traffic | live uplink & host traffic time-series canvas and totals |
| Network | Uplink | the egress plan (five modes), the default path, the login plugin, links and routes |
| Network | Cellular | the modem's document: 5G/4G, SA/NSA, band lock, cell lock, and what it camps on |
| Network | SMS | SIM inbox (with UCS2 decode and multipart reassembly), send and delete via `v5modemd` |
| Network | WiFi | the AP's identity, the two bands' channel and width, MLO, and the guest BSS |
| Network | LAN | the box's addresses, the pool, the leases |
| Network | QoS | the shaping document: one limit on the path, or a rate per port |
| Network | Ports | the operator's forwards overlay and the DMZ |
| System | System | the supervised units and their verbs, reboot confirmation, downloads |
| System | Settings | declared vs measured configuration and admin password change |
| System | About | versions, the certificate fingerprint, the incident ledger |
| Diagnostics | Health | the 54 checks and counts, with verdict filter chips and search |
| Diagnostics | Logs | whitelisted file tails (`critical.log`, `important.log`, `messages.log`, `incidents.tsv`) |
| Diagnostics | Facts | every published fact, filterable |
| Diagnostics | Documents | one producer document, raw |

Each control page leads with a `page-header` and the operational form; supporting
read-only details sit under a closed `<details>`. `#/overview` is an alias of
`#/health`, so an older bookmark still lands on a page.

### 8.2 The view contract

A page module exports `mount(ctx) -> {root, update(ctx)}`. The shell mounts it
once per route, appends `root`, and then calls `update` on every poll. A page
never replaces `#app`, never starts a timer and never touches the browser's
storage - `webcheck` refuses all three, and it refuses a page without both
lifecycle functions.

A page draws its data in **regions** (`view.js`). A region has a signature
computed from the snapshot; when the signature is unchanged the region is not
touched at all, which is what keeps scroll, focus and a half-typed row alive
across a poll. A table region reconciles its rows by key, so a changed row is a
changed row and not a new page.

The operator's own state - the page, a shareable filter, scroll per page,
pickers, an unsaved Forwards draft - lives in `state.js`: the hash carries the
page and the filter, `sessionStorage` the rest of the tab. Nothing in it is a
device fact, and a poll never writes it.

`window.__v5web` is the drill's instrument - `paints`, `regionUpdates`,
`regionSkips`, `scrollY`, `route`, and the state store, read-only and with no
network. `?selftest=1` prints the same object once a second for a minute, so a
console capture is the evidence (the gate has no browser: see
[gui-access](../runbooks/gui-access.md) section 6).

### 8.3 Two languages, one file each

The bundle ships an English and a Simplified Chinese catalog and picks one
before the first paint. The shape is the point: **a language is one file**.

| piece | where | what it owns |
|---|---|---|
| the layer | `i18n/index.js` | the registry (`LANGS`), negotiation, `t()`, `word()`, `age()`/`ageAgo()`/`num()`/`date()`, `errText()` |
| a catalog | `i18n/en.js`, `i18n/zh-Hans.js` | a flat `key -> string` map and nothing else - no code, no plural rules the page cannot see |
| the markup | `index.html`, each page module | `data-i18n` attributes and `t("…")` calls; never a sentence |

Adding a language is two edits: copy `i18n/en.js`, translate the values, and add
one line to `LANGS`. `webcheck` then holds the two ends together - every key in
both directions, the same placeholders, every key the bundle asks for, no key
nobody asks for, the registered file present, every catalog file registered, and
no CJK outside a `zh-*` catalog. The translation itself is the only part a gate
cannot judge; a half-done one fails the run rather than reaching an operator.

Negotiation order: `?lang=` (a support lever and the drill's hook, never stored)
-> the stored choice (`localStorage`, the one thing that outlives a tab) ->
`navigator.languages` -> English. A bare `zh` tag takes the simplified catalog -
one rule, stated, rather than a per-tag guess. Switching repaints the nav, the
picker and the mounted route: a **user action** may repaint, a poll may not, which
is the same rule section 8.2 states for regions.

Four boundaries worth naming, because each is a decision rather than an omission:

- **The server stays English.** JSON `message` fields, log lines, fact keys and
  state keys are a machine contract. The SPA maps an error *code* to a sentence
  and falls back to the server's own words, so an unfamiliar refusal is still
  readable, and there is no `Accept-Language` handling in the daemon at all.
- **A device word is translated only if the catalog knows it.** `word("state", v)`
  renders 正常 for `ok` and the raw `v` for anything else; inventing a label for a
  status this layer has never seen would be a second opinion about a device fact.
- **A duration and a point in the past are two calls.** `age()` renders "12.3 s",
  `ageAgo()` renders "12.3 s ago" / "12.3 秒前"; the suffix is the language's, and
  concatenating it produced "now ago" in the first Chinese render.
- **A count that inflects declares `<key>_one`.** Chinese declares none, so it is
  never asked for one; `t("home.leases", {n: 1})` reads "1 lease" or "1 条租约".

Dates are UTC with an explicit `UTC` suffix and the locale's format, and numbers
go through `Intl.NumberFormat`: a device timestamp rendered in the browser's zone
would be a different fact from the one the box wrote.

## 9. Facts this plane publishes

`web.state` (`listening|unprovisioned|error|idle`), `web.serving` (1/0, republished
every 5 s so an idle healthy box is not stale), `web.sessions`,
`web.auth_failures`, `web.render_age_ms`, `web.version`, `web.transport`
(`http` | `https` | `none` while nothing is bound - the fact every reader of the
mode uses, [ADR-0039](../archive/adr/0039-gui-cleartext-plane.md)), `web.tls` (1/0),
`web.tls_fingerprint` (`SHA256:…`, the string a browser shows, for comparison),
`web.must_change`
(1 while the image default still signs in - a *fact*, never a health failure: a
fresh box is not broken), `web.redirect` (1 while 80 answers the TLS mode's
308) and `web.redirect_requests` (answers since start). Two health rows judge them: `service.v5webd` (process,
L2, verb `restart:v5webd`, 3/300) and `web.serving` (claim, L3, `eq:1`, staleness
15 s, no verb).

## 10. What it deliberately does not do

No LuCI, no uhttpd, no rpcd, no uci (**the one exception is `v5nft`**, run with
a fixed argv to judge and apply the operator's forwards overlay - the rule it
cannot break is that the GUI never grows a second validator or applier); no
plugin upload, edit or run; no second network writer; no domain fact of its own;
no free-form config editor. No client certificates, no per-user accounts, no OCSP or CRL, and no
HSTS preload: one admin, one password, one self-signed leaf.
