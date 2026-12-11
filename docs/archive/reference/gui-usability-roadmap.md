# The gateway GUI's next two releases: reachability, live views, controls, two languages
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/gui-usability-roadmap.md`; see [what `docs/archive/` means](../README.md).

> **What this page owns:** the plan for the GUI's next two releases - ten pull
> requests, two release checkpoints, and the decisions each one needs. It also
> owns the *order*, the *scope cut* (what stays out) and the *evidence* each PR
> has to leave behind.
>
> **What it does not own:** the API contract ([gui-plane.md](../../reference/gui-plane.md)),
> the decisions ([ADR-0026](../adr/0026-gui-plane.md),
> [ADR-0027](../adr/0027-gui-password.md),
> [ADR-0028](../adr/0028-gui-tls.md)), the forwards rules
> ([port-forwards.md](port-forwards.md)) or the drill
> ([../runbooks/drill.md](../../runbooks/drill.md)). It is a plan, not an
> authorisation: every PR lands on a short branch behind the normal gate
> ([AGENTS.md](../../../AGENTS.md) section 5), and a PR that touches the device
> follows section 6.
>
> **Status:** `active` since 2026-11-19 (the lead approved the plan and the six
> defaults). Section 9 is the tracker: G1-G3 landed together in `b291e80`, G4
> followed on 2026-11-20, and all four shipped as **`5.0.0-alpha.34`** on
> 2026-11-20 (note (pre-beta archive)); G5's five domains landed
> through `alpha.35.dev.*`, and a sixth, `qos` (traffic shaping), followed on
> 2026-11-20. When `5.0.0-alpha.35` ships, the plan is history and the release
> note takes over.

## 1. The five asks

| # | the ask | what it means in the tree | phase | release |
|---|---|---|---|---|
| 1 | typing the address should work | TCP 80 answers with a redirect instead of refusing | G1 | alpha.34 |
| 2 | refresh must not flash, lose scroll, or reset a choice | mounted views, per-region redraw, a state store | G2 | alpha.34 |
| 3 | controls first; the read-only bulk below or behind a tab | two nav groups, Home = what you can change, form above details | G3 | alpha.34 |
| 4 | English and Simplified Chinese, following the system or browser | a locale layer, negotiation, and a gate that keeps the two in step | G4 | alpha.34 |
| 5 | most controls are read-only; wire them | one control protocol, then five domains | G5 | alpha.35 |

Ten PRs, two checkpoints: **alpha.34 is a console an operator can use**,
**alpha.35 is the same console doing something**. Section 9 has the sizes:
14-20 person-days of implementation before drills and flashes.

## 2. Where the plane stands (measured 2026-11-19, re-measured after G4)

| fact | value | where it is true |
|---|---|---|
| pages | 11, two groups: Home, Uplink, LAN, Ports, System (Control) and Health, Facts, Documents, Logs, Settings, About (Data) | `rootfs/usr/share/v5web/app.js` |
| bundle | 112,826 B in 21 files of a 262,144 B budget, of which two locale catalogs are 21,807 B | `webcheck` |
| writes today | Forwards (`POST`), the unit verbs, and `POST /api/v1/config` answering 409 `not_consumed` | [gui-plane.md](../../reference/gui-plane.md) sections 5 and 7 |
| the config ladder's consumer | none: no daemon reads `/data/v5/cfg/v5.json`, and `v5.schema.json` says of itself that it is informational | `rootfs/etc/v5/cfg/v5.schema.json` |
| port 80 | **answered since G1**: one `308` to the TLS URL, `Content-Length: 0`, no content on any path, `421` for a foreign `Host` | [ADR-0029](../adr/0029-cleartext-redirect.md); measured on the `alpha.34` boot |
| HSTS on an IP literal | does not exist: the UA MUST NOT note an IP-literal host as an HSTS host, so a bare IP is never upgraded | RFC 6797 section 8.1.1; [ADR-0028](../adr/0028-gui-tls.md) |
| the repaint | none: the shell mounts a route once and a poll hands the new snapshot to regions, which redraw only when their signature moved (G2, `b291e80`) | `app.js` `mountRoute()`, `view.js` |
| page state | one module owns it - the hash, `sessionStorage` and the language in `localStorage` - so scroll, filters, pickers and an unsaved draft survive a poll, a switch and a reload (G2, G4) | `rootfs/usr/share/v5web/state.js` |
| the language | chosen from `?lang=`, then the stored choice, then `navigator.languages`, then English; one file per catalog (G4) | `rootfs/usr/share/v5web/i18n/index.js` |

Three consequences, and the plan follows from them:

- **The flash is structural, not cosmetic.** A poll that sees a new generation
  replaces the whole subtree, so scroll, focus, a typed filter and an unsaved
  edit all go with it. Fixing it means the page is *mounted once* and the poll
  updates regions - a different contract for every page module (section 5).
- **"Read-only" is a missing consumer, not a missing form.** The Settings page
  can already show default, user value, effective value and source; what it
  cannot do is write, because nothing would read the write. Wiring controls is
  therefore mostly *daemon* work, and the GUI part is the small half
  (section 8).
- **Item 1 cannot be solved in the browser.** No header upgrades an IP literal,
  so the only mechanism is a listener on 80 that answers (section 4). The
  previous runbook text claimed HSTS would make the bare address work after one
  visit; that was wrong and is fixed in the same PR that lands this plan.

## 3. Three rules the plan holds

1. **A control is a document its owner already reads.** The browser writes a
   schema-versioned JSON document (0600, atomic rename) and calls the owning
   tool's *checker*; the owner applies it. The GUI never writes kernel state,
   never runs a shell, never invents a key - the precedent is the forwards
   overlay and `v5nft` ([port-forwards.md](port-forwards.md)). A control whose
   document no daemon reads is not a control; it is a form.
2. **Every applied control reverts within one attempt.** Stage, check, rename,
   apply, verify (bounded), and on failure restore the previous document and
   apply again - with one audit row and one log line either way. A control that
   can cut the path the operator is using has no such story yet, so it stays
   out (section 12).
3. **Cleartext carries one redirect and no content.** Port 80 exists to say
   "use TLS" and nothing else: no bundle, no API, no health, no error page with
   a body. TLS remains the only way to see a device fact.
   *Retired on 2026-11-22:* [ADR-0039](../adr/0039-gui-cleartext-plane.md) made
   the cleartext port the plane itself, because a self-signed certificate that
   no client can verify is one the LAN's security software blocks - the rule was
   right about the cost and wrong about which way in an operator can actually
   use. The redirect survives as what `--tls on` answers on 80.

## 4. G1 - the box answers when its address is typed (PR 1, alpha.34)

> **Shipped, then amended.** The redirect below shipped in `alpha.34`; on
> 2026-11-22 [ADR-0039](../adr/0039-gui-cleartext-plane.md) made port 80 the
> plane and kept this redirect for the `--tls on` mode only, so the "Done when"
> lines record what that round measured, not what the box does now.

**Goal.** `http://192.168.9.1/` reaches the sign-in page instead of failing,
without giving up the "no cleartext content" rule.

**The decision it needs (ADR-0029, amending ADR-0028 decision 2).** `v5webd`
opens a second listener on 80 that serves **one thing**: a `308` to
`https://<host><path>`. It binds only after the TLS listener is up and closes
with it; an unprovisioned box still binds nothing at all.

| on port 80 | answer |
|---|---|
| `GET`/`HEAD` with a `Host` the box owns | `308`, `Location: https://<host><path>`, `Content-Length: 0`, `Connection: close`, `Cache-Control: no-store` |
| any other method | `405` with `Allow: GET, HEAD` |
| a `Host` the box does not own | `421` (the same anti-rebinding rule the API uses) |
| an absolute-form request target (`GET http://…`) | `400` - a proxy shape, not a browser |
| any path, including `/healthz`, the bundle and `/api/` | the same `308`; **no content is ever served**, and the method rule above still precedes the path |

Limits: 1 KiB request head, 16 headers, the existing 5 s connection deadline,
one log line per 60 s (with a count, not one line per request), the redirect
target capped at 256 B. Facts: `web.redirect` (1/0) and
`web.redirect_requests` (per boot). Option `--http-port 80|off` (default 80).
If the port is taken, the daemon logs once and keeps serving 443 - a
convenience must never cost the plane.

**The collision this has to resolve first.** Port 80 is the dev transfer
channel today: `devput.py` starts `nc -l -p 80` on the box over the serial
console and streams a file into it at ~68 MiB/s - an **unauthenticated write
listener** for as long as it is up. Taking the port back is therefore also a
small security win, but it breaks `devput` and the drill's staging step, so
this PR carries the replacement:

- `push.py` (key-only SSH, digest on both ends) becomes the bulk path; the PR
  measures it on the box (32 MiB and 18 MiB, three runs) and records the number
  in [access.md](../../access.md). If paramiko is the bottleneck, the same PR adds
  a system-`ssh` transport behind the same interface - measure first, then
  choose.
- `devput.py` stops believing its own kick check: it proves the listener is
  `nc`'s (today it greps `ss` for `:80`, which the redirect would satisfy),
  refuses when the port answers HTTP, and says which tool to use. `drill.py`
  stages over the new path.
- [port-surface.md](../../reference/port-surface.md) re-measures its listening table instead of
  patching a count: 80 stops being the dev loop's transient listener and becomes
  the redirect, and the "80 is admitted and unbound" fence becomes "80 is
  admitted and answers one redirect".

**Tests.** The decision core (`web_core.c`) grows the target builder: plain
path, query string, IPv6 literal host, uppercase host, missing `Host` (HTTP/1.0
-> 421), foreign host, absolute-form, over-long path, CR/LF already refused by
the parser. The socket suite (`tests/unit/webd_http_test.py`) drives a real
redirect port and asserts 308/405/421, that no body is sent, and that
`/healthz` on 80 does not answer `{"alive":true}`. `test_drill.py` covers the
staging path change.

**Docs.** ADR-0029; [gui-plane.md](../../reference/gui-plane.md) section 1 (two listeners, one
of them contentless); [gui-access.md](../../runbooks/gui-access.md) section 1 (the
address now works; the fingerprint check is still the trust decision);
[access.md](../../access.md) and [port-surface.md](../../reference/port-surface.md) as above.

**Done when.** `curl -i http://192.168.9.1/` prints `308` and the https URL;
`curl -sk https://192.168.9.1/` prints 200; the X01 row count matches the
measured listener set; the drill still flashes over the new path; a box with no
credential answers nothing on either port.

**Size 1.5-2 days. Risk:** medium - it is the one PR that widens the listening
surface, which is why the ADR and the port-surface update are part of it and not
a follow-up.

## 5. G2 - a page that updates instead of reloading (PR 2, alpha.34)

**Goal.** A poll that changes nothing touches nothing; a poll that changes one
value redraws that value; a reload lands where the operator was, with the same
filter and the same scroll.

**The contract, per page module** (sketch; the PR pins the names):

```js
export default {
  mount(ctx) -> Node,      // once per route entry; owns its DOM and its listeners
  update(ctx) -> void,     // every poll; touches only regions whose data moved
};
```

The shell (`app.js`) keeps one mounted view per route, owns the 1 s clock, and
passes the new snapshot in; it never replaces `#app` again. A page redraws a
region by comparing a *data signature* it computes from the snapshot (the
generation, a document's `ts_ms`, a list length plus a digest), not by
comparing strings it rendered. A generation jump (the box rebooted, or the
producer restarted) forces every region - that is the escape hatch, and it is
deliberate.

**State that must survive a poll, a page switch and a reload.** A `state.js`
store, three layers with different lifetimes:

| layer | what lives there | lifetime |
|---|---|---|
| `location.hash` | page, sub-tab, and a page's *shareable* filter (`#/facts?q=dhcp`) | a link; survives reload |
| `sessionStorage` (`v5web.ui.v1`) | scroll per page, log file and line count, the Document picker, an unsaved Forwards draft, open `<details>` | the tab |
| `localStorage` | the language choice only | the browser |

Filter typing updates the hash with `replaceState` (no history spam); a page
change uses the normal hash navigation. A draft is cleared when its base
document changes underneath it, so a save never applies a stale base.

**What this fixes, concretely.** No `loading…` placeholder after the first
paint; a failed poll shows a badge and leaves the page alone; the age badges
update their own text nodes (a text change does not flash); the nav repaints
only the active class.

**Instrument for the drill.** A read-only `window.__v5web` diagnostic object:
`{paints, regionUpdates, regionSkips, lastUpdateAt, route, scrollY, focusId,
state, lang}`. It never talks to the network; the drill reads it once at T+0
and once at T+60 s.

**Gate, added to `webcheck`.** Every page module exports `mount` and `update`;
`app.js` may not `replaceChildren` on `#app` outside the mount path; a page
module may not call `setInterval`/`setTimeout` to poll (the shell owns the
clock); a page may not write to `sessionStorage` directly (only `state.js`
does), which is how the "state is one place" rule stays mechanical.

**Tests.** The static gate above; the socket suite is unaffected (the poll rate
on `/api/v1/render` stays one row a second, which is itself a check); the
on-box drill measures the counters.

**Docs.** [gui-plane.md](../../reference/gui-plane.md) section 8 (pages and their state) and a
new subsection on the view contract; the drill protocol joins
[gui-access.md](../../runbooks/gui-access.md) as section 6.

**Done when.** On the box, on an unchanged page: `paints` is 1 after 60 polls,
`regionUpdates` is 0, `scrollY` and the filter text are unchanged, and two
screenshots 60 s apart differ only in age text. With the device's state file
touched deliberately, exactly one region redraws. Reload restores page, filter,
scroll and the Forwards draft.

**Size 2.5-3.5 days. Risk:** medium-high - it rewrites all nine pages, and a
region that forgets to redraw hides a device fact. Mitigations: the generation
jump, a per-page screenshot in the drill, and the rule that a region's signature
is derived from a document, never from a rendered string.

## 6. G3 - controls first, data behind them (PR 3, alpha.34)

**Goal.** The first screen answers "what can I change here", not "what does the
box report".

**Navigation becomes two groups** (one list, two headings; the hash routes do
not change):

| group | pages |
|---|---|
| **Control** | Home, Uplink, WiFi, Guest, LAN, Ports, System |
| **Data** | Health, Facts, Documents, Logs, Settings, About |

- **Home** is new: a small table of the controls that exist, each row showing
  the current value, where the value comes from, and a jump to its page, plus
  the overall verdict and the two freshness badges. Nothing else - no health
  table, no fact list.
- **Every Control page opens with its form.** Read-only material (the 33-row
  health table, the address/route dump, the lease list, the incident ledger,
  versions) sits below it inside closed `<details>`, so the page still carries
  the evidence but does not lead with it.
- **Old routes keep working**: `#/overview` redirects to `#/health`, and the
  System page splits into `#/system` (actions: units, reboot) and
  `#/about` (incident ledger, versions, build facts).
- Labels, headings and form copy are untouched here; G4 moves them into a
  catalog. This PR only decides where things live.

**Tests.** `webcheck` gains: every page declares a group; every page is
reachable from the nav; no page is in two groups. The socket suite is untouched.

**Docs.** [gui-plane.md](../../reference/gui-plane.md) section 8 (the page inventory and the
Control/Data split); [gui-access.md](../../runbooks/gui-access.md) gets the new
route table (one table, not prose per page).

**Done when.** A screenshot of `#/home` on a 1280x800 window shows a control
and no read-only table; `#/facts` is one click away and unchanged in content;
every old bookmark still lands on a page.

**Size 0.5-1 day. Risk:** low - but the page inventory is a fact, so the split
lands in `gui-plane.md` in the same PR.

## 7. G4 - two languages, following the browser (PR 4, alpha.34)

**Goal.** An operator whose browser speaks Chinese gets Chinese without doing
anything; an operator whose browser speaks English gets English; either can
switch and the choice sticks.

**Design.**

- `i18n/en.js` and `i18n/zh-Hans.js`, each a flat key -> string map, loaded
  with a dynamic `import()` so the initial bundle carries one locale.
  `i18n/index.js` owns negotiation and formatting: `t(key, params)`,
  `setLang(code)`, `fmtNum`, `fmtDate`.
- Negotiation order: `?lang=` (a test hook and a support hook) -> the stored
  choice -> `navigator.languages` (a `zh*` tag maps to `zh-Hans`) -> `en`.
  Switching updates `<html lang>`, `<title>`, and remounts the current page -
  a user action may repaint; a poll may not.
- **The server stays English.** JSON `message` fields, log lines, facts and
  state keys are a machine contract ([gui-plane.md](../../reference/gui-plane.md) section 5);
  the SPA maps an error `code` to a locale string and falls back to the
  server's message. That boundary is the reason there is no `Accept-Language`
  work in the daemon at all.
- Dates are rendered in UTC with an explicit `UTC` suffix and the locale's
  format; numbers use `Intl.NumberFormat`. Device units (bytes, ms) are
  formatted, never converted.
- About 200 strings to start. The catalog is text, so the bundle budget
  (256 KiB) has room; the PR prints the new total.

**Gate, added to `webcheck`.** Key parity both ways; every `t("…")` key used
in the bundle exists in both catalogs; no CJK outside `i18n/zh-Hans.js`; a
dynamic `import()` target must exist and stay inside the bundle; the per-file
budget still holds.

**Tests.** The gate above; a host test that reads both catalogs and asserts
parity and no duplicate keys (`tests/unit/test_webcheck.py` grows it, since
that file already owns the bundle rules). No browser in CI, so the visual proof
is the drill: two screenshots of the same page, one per language, plus a third
after a reload to show the choice stuck.

**Docs.** [gui-plane.md](../../reference/gui-plane.md) section 8 (one paragraph: the bundle is
bilingual, the API is not); [gui-access.md](../../runbooks/gui-access.md) gets the
one-line "how to force a language" (`?lang=zh-Hans`).

**Done when.** On the box, a browser advertising `zh-CN` lands in Chinese with
no click; `?lang=en` overrides; the switch survives a reload; the gate fails
if a key is added to one catalog only.

**Size 1.5-2 days. Risk:** medium - a missing key shows as a raw identifier.
Mitigation: the gate runs in the same command as the rest of the bundle checks,
and `t()` falls back to English, then to the key.

## 8. G5 - the wiring (PRs 5-10, alpha.35)

### 8.1 G5.0 - the protocol (PR 5, ADR-0030)

**Goal.** One way to change something, used by every control, with a revert and
an audit trail that do not have to be re-invented per page.

**Shape.**

| piece | decision |
|---|---|
| document | `{schema, version, updated_at, data}`, the envelope `v5.cfg.v1` already uses; 0600; atomic rename; `.prev` kept |
| endpoint | `GET /api/v1/control` (the domain table + each domain's last result), `POST /api/v1/control/<domain>` (the whole document), `DELETE /api/v1/control/<domain>` (back to the image default) |
| answer | `{ok, applied, changed:[keys], verify:{…}, audit_ms}`; a refusal is the checker's own JSON at 400; a failed verification is 502 with `{reverted:true, reason}` |
| apply | stage -> checker -> rename -> applier -> verify predicate, all bounded by one 10 s deadline |
| revert | restore `.prev`, apply, verify again; if that fails too, the fact reports `error` and the page says so |
| idempotence | an identical document answers `{applied:false, unchanged:true}` and restarts nothing |
| audit | one row in `/data/v5/logs/control.tsv` (rotated, 4 MiB), columns `ts_ms, domain, changed, result, reverted` |
| authority | the domain table is compiled in: `{name, path, check_argv, apply_argv, verify}`; no shell, no user-supplied path, no new writer |

**The table.**

| domain | document (0600) | checker | applier | verify |
|---|---|---|---|---|
| uplink | `/data/v5/etc/wan.json` (new; renders `wan.env`) | `v5wan check` | write + the policy half of `S36wan` | `uplink.prefer` fact + the route metric |
| wifi | `/data/v5/etc/wifi.json` + `secrets/wifi_psk` | `v5wifi check` | `wifi-runtime-conf.sh` + hostapd restart | hostapd `STATUS`: `state=ENABLED`, new SSID |
| dhcp | `/data/v5/etc/dhcp.json` | `v5dhcp test` (exists) | render + `dnsmasq --test` + restart | `v5dhcp status` reads the new pool |
| dmz | `/data/v5/etc/portmap.json`, `dmz` field | `v5nft check` (exists) | `v5nft apply` | the catch-all line in `nft list` |
| system | none (verbs) | - | `v5super` / `reboot(2)` | unit state / a new boot id |

**One write path, so the user document shrinks rather than multiplies.** A
key whose domain document now exists leaves `v5.json` and `v5.schema.json` in
the same PR that gives it an owner (G5.1 removes `wan.mode`, G5.3 the
`lan.dhcp.*` keys), so no key has two homes and `POST /api/v1/config` keeps
answering 409 `not_consumed` - the controls plane is the only way a setting is
written, and the Settings page gains a per-key *control* link where a domain owns
it instead of a second form.

**Tests.** The domain machinery against stub checkers/appliers (the
`V5NFT_STUB` pattern in `webd_http_test.py`): refusal passthrough, revert on a
failed verify, revert-on-revert failure, idempotence, the audit row, the 10 s
deadline, a checker that hangs, a document over the body cap, a missing CSRF,
a foreign `Host`. Plus the pure core in `tests/unit/c/test_web_core.c`.

**Docs.** ADR-0030; [gui-plane.md](../../reference/gui-plane.md) section 5 (three routes) and
section 7 (the ladder now has a consumer). The dated investigation
[p2-service-plane](../../investigations/p2-service-plane.md) stays history and
gains nothing.

**Done when.** A stub domain applies, reverts on a failed verify, and writes
its row; the real table has five rows and no domain can be reached without
CSRF.

**Size 2-3 days. Risk:** high - it is the piece every control depends on. It
lands alone, before any real domain, and its PR body names the two failure modes
it was built against (a verify that lies, a revert that fails).

### 8.2 G5.1 - uplink (PR 6)

**Goal.** Choose which path carries the default route (`bearer` or `wire`), and
choose the uplink's login - `none`, or one installed package - with its
fallback interval.

**Document.** `/data/v5/etc/uplink.json` (`v5.uplink.doc.v1`), one link `wan`:
`enable`, `address` (`dhcp`, `static` with address/prefix/gateway/DNS/MTU, or
`none`), and `login` (`none` or a plugin id, `interval_s`, its declared
settings). Passwords never enter the document: they go to
`secrets/uplink/<link>/<plugin>/` 0600. `wan.env` and `uplink.env` are
*rendered* artifacts that `S36wan` still sources, so the shell keeps one input
and there is still one truth. An address change is a trial with a 60-second
confirm window ([ADR-0055](../../adr/0055-address-controls-are-a-trial.md)); the
path preference stays in `wan.policy` ([wan-modes](wan-modes.md)).

**Checker.** `v5uplink check`: the document's rules
([uplink-links-design](../../reference/uplink-links-design.md), section 3) and the settings
against the plugin's manifest; a `wifi` key is *no such link*, and a static
address that overlaps the LAN or the bearer, or a gateway outside its subnet,
is refused with the rule's name.

**Apply/verify.** Render, run the boot script's address path, and `RESTART
v5uplink` when the login half moved; verify: the link's state file is newer
than the apply for a login change, the address `v5netd` reports for a static
one, and an unconfirmed address change reverts.

**Docs.** [uplink-links-design.md](../../reference/uplink-links-design.md) (the document and
the page), [uplink-plugin-design.md](../../reference/uplink-plugin-design.md) (the package),
[../adr/0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md),
[../adr/0055](../../adr/0055-address-controls-are-a-trial.md), and
[../adr/0020](../../adr/0020-default-path-arbitration.md) for the path.

**Size 1-1.5 days. Risk:** low - this path is already proved by CLI drills.
**Shipped 2026-12-05** with the link design's step 6.

### 8.3 G5.2 - WiFi and guest (PR 7)

**Goal.** Change the SSIDs, set the passphrases, turn a band or the guest BSS
on or off - the control an operator expects from a gateway, and the one with
the worst failure mode.

**Document.** `/data/v5/etc/wifi.json` (`v5.wifi.v1`): `ssid`,
`security` (`wpa2`|`wpa3`), `bands` (`2g`, `5g`), `guest` (`enabled`,
`ssid`). One document, two pages: **WiFi** owns the main identity and the bands,
**Guest** owns the guest BSS - the thing an operator looks for when a visitor
arrives. The passphrases are **not** in the document: the request carries them
once, the daemon writes `secrets/wifi_psk` and `secrets/wifi_guest_psk` (0600)
and never reads them back. The generator gains a `wifi.json` input (S35lan
passes the path); the template stays the shape, the document overrides the
identity.

**Checker.** `v5wifi check`: SSID 1..32 bytes, no control characters, guest
SSID different from the main one; passphrase 8..63 printable ASCII or 64 hex;
WPA3 uses the same range; at least one band on; a band change that would leave
the box with no AP warns but is allowed (the LAN port is the way back).

**Apply/verify.** Render every enabled BSS, restart hostapd, then ask the
control socket: each BSS `state=ENABLED` and `ssid[0]` equals the document,
within 10 s. A failure reverts both the document and the secret, restarts, and
answers 502 with the daemon's own line.

**Docs.** [../investigations/wifi-dual-band-mlo.md](../../investigations/wifi-dual-band-mlo.md)
stays the measurement; a new subsection in
[gui-plane.md](../../reference/gui-plane.md) names the wifi domain and the secret rule; the
passphrase file's forms are already owned by
[configs/wifi/README.md](../../../configs/wifi/README.md) - link it rather than
repeat it.

**Size 2-3 days. Risk:** high - a wrong passphrase costs the wireless operator
the session. Mitigations: the checker refuses what hostapd would refuse, the
revert runs before the answer is sent, the form warns that the wired port and
SSH stay, and the drill includes one deliberate revert.

### 8.4 G5.3 - LAN DHCP (PR 8)

**Goal.** Turn the pool on or off, move its range, set the lease time, and pin
a host to an address.

**Document.** `/data/v5/etc/dhcp.json` (`v5.dhcp.v1`): the pool
(`enabled`, `start`, `end`, `lease_s`) and `reservations`
(`[{mac, ip, host}]`). The image's `configs/net/dhcp.json` stays the default.

**Checker.** `v5dhcp test` already renders and validates; the reservation
rules are new: inside the LAN subnet, outside the dynamic range (so a pinned
host cannot collide with the pool), unique MAC and IP, never the gateway's own
address, a host name of 1..63 bytes with no control characters.

**Apply/verify.** Render, `dnsmasq --test`, restart `dnsmasq`, read the model
back through `v5dhcp status`, and only then answer. Revert on any step.

**Docs.** [gui-plane.md](../../reference/gui-plane.md) (the dhcp domain), and the DHCP section
of [../investigations/gateway-and-ap-bringup.md](../../investigations/gateway-and-ap-bringup.md)
is the history, not the contract.

**Size 1.5-2 days. Risk:** medium - a bad pool breaks clients, not the box, and
the revert closes it.

### 8.5 G5.4 - DMZ (PR 9)

**Goal.** One host receives what the forwards table does not catch, and the
operator can see and clear it - the last read-only panel on the Ports page.

**Document.** The `dmz` field of `portmap.json`. The model already carries it
(`nft_model.dmz`, `dmz_to`) and the validator already refuses a DMZ host that
is the gateway, outside the LAN, or in conflict with a forward
([port-forwards.md](port-forwards.md)).

**Apply/verify.** The `v5nft` path, unchanged: check, rename, apply, and read
the catch-all line back out of `nft list`.

**Docs.** [port-forwards.md](port-forwards.md) (the field, and the sentence
that the GUI edits it now); the page's warning copy names what a DMZ is.

**Size 0.5-1 day. Risk:** low technically, **but the same caveat as row 25**:
this venue has no inbound-reachable uplink, so reachability from outside cannot
be proved here. The DoD is the ruleset plus a lab flow, and the page says so
rather than pretending.

### 8.6 G5.5 - system (PR 10)

**Goal.** The actions an operator actually reaches for from a phone: restart a
unit (exists), reboot the box, download a log, download the facts, and change
the password any time.

- **Reboot**: `POST /api/v1/system/reboot` (CSRF, `Host`-checked) answered
  `202` first, with `sync(); reboot(RB_AUTOBOOT)` running on the poll loop's
  next iteration, one `control.tsv` row and one log line. The page asks twice
  and says the session ends.
- **Password**: a page that uses the existing `POST /api/v1/password` any time
  (today the form only appears while the image default is in use), re-signs the
  session in afterwards, and states that every other session is dropped.
- **Downloads**: `GET /api/v1/logs?file=…&download=1` and the same on
  `/api/v1/facts`, answered with `Content-Disposition: attachment` - no new
  data, just a way to keep it.

**Size 1-1.5 days. Risk:** medium - a reboot route is a denial-of-service verb
if it is ever reachable without a session; the PR's tests include an
unauthenticated call (401) and a pending-session call (403).

## 9. Sequence, sizes, releases

| # | PR | branch | depends on | size (days) |
|---|---|---|---|---|
| 1 | G1 redirect + dev-transfer move | `feat/http-redirect` | - | 1.5-2 |
| 2 | G2 mounted views + state | `feat/web-live-view` | - (parallel to G1) | 2.5-3.5 |
| 3 | G3 Control/Data split | `feat/web-ia` | G2 | 0.5-1 |
| 4 | G4 two languages | `feat/web-i18n` | G2, G3 | 1.5-2 |
| 5 | G5.0 control protocol | `feat/control-protocol` | G2, G4 | 2-3 |
| 6 | G5.1 uplink | `feat/control-uplink` | G5.0 | 1-1.5 |
| 7 | G5.2 WiFi + guest | `feat/control-wifi` | G5.0 | 2-3 |
| 8 | G5.3 DHCP | `feat/control-dhcp` | G5.0 | 1.5-2 |
| 9 | G5.4 DMZ | `feat/control-dmz` | G5.0 | 0.5-1 |
| 10 | G5.5 system | `feat/control-system` | G5.0 | 1-1.5 |

**14-20 person-days**, before drills, flashes and the two acceptance runs.
Intermediates are `alpha.34.dev.N` / `alpha.35.dev.N` per
[AGENTS.md](../../../AGENTS.md) section 5; the version bumps only when a human
confirms a stable image.

**Checkpoints.**

- **`5.0.0-alpha.34` - "the console an operator can use."** PRs 1-4, **shipped
  2026-11-20**. The acceptance run printed the redirect (`308`, 0 B body) and the
  drilled image's identity; the 60-poll counters came from `alpha.34.dev.3`, and
  the Control/Data and two-language screenshots from the host venue rather than
  the box, because the box's certificate needs a human "continue" - the release
  note says which number came from where.
- **`5.0.0-alpha.35` - "controls that work."** PRs 5-10. The acceptance run
  flips `prefer` and reads the metric, renames the SSID and rejoins, moves the
  pool, sets and clears a DMZ, and reboots - each with its audit row.

G5.1-G5.5 are independent after G5.0 and may merge in any order; each carries
its own page, so a slip in one does not hold the release. If two slip, they
slip to `alpha.36` rather than shortening a proof.

**Landed so far (2026-11-19).** G1, G2 and G3 were built as one round and landed
in `b291e80` on `feat/gui-g1g2g3` (the branch is merged as one change; the three
parts are named in the commit and the CHANGELOG). G2 and G3 share the view
contract, so splitting them after the fact would have been paper, not review.

**G4 landed 2026-11-20** on `feat/web-i18n`, with one change of shape against
section 7 and one against section 10. The shape: the plan said "about 200
strings in two files"; it is 264 keys in two files, and the registry, the parity
gate and the placeholder check are what make a third language a copy-and-translate
job. The proof: the drill's two-language screenshots would need a credentialed
browser and a certificate warning clicked by a human, so the round built a **host
venue** ([tests/unit/web_fixture.py](../../../tests/unit/web_fixture.py)) - the real
bundle served on loopback against a stubbed API and the daemon's own CSP - and
drove *that* with a browser: all eleven routes in each language, `__v5web.missing`
empty in both, the picker switching, and a reload that keeps the choice. The box
still proves what only the box can (the catalog is in the image and served from
it); a rendering claim about the bundle is now provable on any workstation, which
is what section 10 said the gates could not see. G5.0-G5.5 landed through
`alpha.35.dev.*`; a sixth control domain, `qos` (traffic shaping), followed on
2026-11-20 - the same protocol, the same page contract, one more owner tool
([control-plane.md](../../reference/control-plane.md)).

## 10. Verification: what the gates can and cannot see

**Per PR, the gate is the same list** (`make check` is a wrapper; on a Windows
workstation run the scripts):

```text
python tools/check/docindex.py --check
python tools/check/doccheck.py
python tools/check/linkcheck.py
python tools/check/webcheck.py
python tools/check/toollint.py
python tools/check/v5check.py
python tools/check/storagecheck.py
python tools/check/healthcheck.py
python tools/check/cvecheck.py
python tools/check/leak_check.py
python tools/checklist/checklist.py check
python tools/build/p1check.py
python tools/check/unit_run.py
```

plus, for a PR that touches C: the module's C self-test (the socket suite and
`test_v5webd.py` run through WSL here and are the first Linux execution).

**What the gates cannot see, stated plainly.** The gate has no browser: CI
runs Python and C, the toolchain pins no DOM library, and no test types into a
form, scrolls a page or counts a repaint. G2, G3, G4 and every control page are therefore judged by
three things: the static rules above (which encode the patterns that caused
this round's complaints), the socket suite (the server half), and a **recorded
on-box drill** with screenshots and the `__v5web` counters. A CI DOM lane is a
decision of its own; it is not a prerequisite here, and pretending a static
rule proves "no flash" would be worse than saying it does not.

**The GUI drill** (a new section 6 in [gui-access.md](../../runbooks/gui-access.md),
applied to every image from this round on): sign in, visit each page once, then
on `#/health` record `__v5web` at T+0 and T+60 with a poll running; scroll to a
card, type a Facts filter, open Documents and pick a source, go to Forwards and
type half a row, then reload and confirm all four came back. Screenshots per
page per language, stored under `_local/evidence/<date>-gui-<topic>/` with a
README that names the run, the image and the counters.

## 11. Risks

| id | risk | mitigation |
|---|---|---|
| R1 | :80 widens the surface | one redirect, no content, Host-checked, no listener without TLS and a credential, the ADR and the port-surface update in the same PR, a socket test that asserts no bundle and no `/healthz` on 80 |
| R2 | the dev transfer path regresses | `push.py` measured on the box first, the drill runs it in the PR that changes the port, and `devput` refuses loudly instead of hanging |
| R3 | a mounted view hides a fact | region signatures derived from documents, generation jump forces a redraw, per-page screenshots in the drill, and a failed poll never blanks a page |
| R4 | i18n drift | parity gate both ways, no CJK outside the zh catalog, `t()` falls back to English then to the key |
| R5 | a control locks the operator out | the address and the static WAN quad stay out; every other control reverts within one attempt; the wifi form names the wired way back |
| R6 | two truths for one setting | one document per domain, the shell input rendered from it, migration in one PR with a guard test that the image ships no hand-edited env |
| R7 | the bundle budget | one locale loaded at a time, the catalog is text, `webcheck` prints the total every run |
| R8 | the venue cannot prove some claims | stated in the row (DMZ/reachability), proved by the ruleset plus a lab flow, never by a screenshot of a page |

## 12. What this round does not do

- **The box's own address and the static WAN quad stay SSH-only.** Moving the
  address the operator is using needs a design of its own - the session cookie is
  scoped to the host, so the change signs the operator out, and a wrong netmask
  strands the LAN - and it is the first candidate for the round after this one.
  The design is accepted in [ADR-0055](../../adr/0055-address-controls-are-a-trial.md)
  (2026-12-04, not yet built), first for the wired uplink's address.
- **No firewall zone editing, no DNS upstream, no per-user accounts, no client
  certificates.** The model is the tracked one; the GUI keeps reading it.
- **No firmware upload from the browser.** The daemon's 64 KiB body cap, the
  no-chunked rule and the missing digest/streaming path make it a release of
  its own ([update runbook](../../runbooks/update.md) is the path today).
- **No Traditional Chinese** (the layer is per-locale, so `zh-Hant` is a file
  and a mapping when someone asks).
- **No JS framework, no build step, no bundler**: the SPA stays plain ES
  modules served by the box.
- **No LuCI, uhttpd, rpcd or uci**, and no second network writer - `v5nft` and
  the domain tools stay the only appliers.
- **No translated server messages or logs.** The API stays English; the UI
  translates codes.

## 13. Decisions asked of the lead

Each has a default, so the plan is not blocked; say no and the phase changes.

1. **Take port 80 for the redirect and move bulk transfers to SSH?** (default:
   yes - it is the only way an IP literal can work, and it removes an
   unauthenticated write listener).
2. **Keep the box's address out of the GUI this round?** (default: yes, pool
   only).
3. **Reboot from the browser, with a two-step confirm?** (default: yes).
4. **Simplified Chinese only, English as the fallback?** (default: yes).
5. **May the browser set the AP passphrases (write-only field, never read
   back)?** (default: yes; the wired port and SSH remain).
6. **Is this scope right - uplink, WiFi, DHCP, DMZ, system - or should the
   round also attempt the firmware upload?** (default: no; it is the next
   round's first item).
