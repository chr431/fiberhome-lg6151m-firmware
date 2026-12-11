# ADR-0026: the gateway GUI is one in-tree daemon with a provisioned token
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0026-gui-plane.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-19**

## Context

Parity rows 66 (GUI: basic pages), 67 (GUI: API auth) and 68 (GUI: plugins) were
the last open management-plane rows, and `docs/architecture.md` section 11 left the
GUI plane itself undecided: a standalone `v5webd` or a V5-published ubus adapter.
The investigation that preceded this decision (2026-11-19) established:

- **No GUI source exists** - no `v5webd`, no `.js`, no `.html`, no `.css` - while
  the architecture already assigns `v5webd` "HTTP, auth, API, static UI; no domain
  state; never shells out".
- **No HTTP server is pinned** in `sources.lock`, no TLS server library is pinned
  anywhere, and no node/npm/bundler exists in `toolchain.lock`. BusyBox carries
  `httpd`, but it has no authentication and its CGI boundary is shelling out.
- **TCP 80 is already inside the X01 ceiling** on `br-lan` only, and nothing
  listens on it today; `devput.py` relies on that ("80 is free - the image has no
  httpd").
- **There is no password path**: both accounts in `/etc/shadow` are locked since
  2026-11-18 (row 63), and device secrets live out of band in `/data/v5/secrets`.
- **No daemon consumes `/data/v5/cfg/v5.json`**; only `v5ctl config` reads it, and
  `v5.schema.json` says of itself that it is informational.

## Decision

> **Amended 2026-11-19 by [ADR-0027](0027-gui-password.md):** decision 3 (a
> provisioned bearer token) is replaced by a PBKDF2 password record with a
> published image default and a forced first change, and decision 2's "an
> unprovisioned box leaves port 80 free for a bulk push" no longer holds - a
> fresh image provisions its record and binds on first boot. Decisions 1, 4, 5,
> 6 and 7 stand unchanged.
>
> **To be amended by [ADR-0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md)**
> (accepted 2026-12-04, not yet shipped), in decision 8 only: the page will
> render a plugin's declared settings and read its state. No script of a
> plugin reaches the browser, and there is still no upload.
>
> **Frontend shell & visual system ([ADR-0057](0057-gui-primer-design-system.md),
> accepted 2026-12-06, scheduled for `5.0.0-alpha.45`):** the static bundle
> adopts GitHub Primer as an in-tree pure-CSS design system with a 4-group
> sidebar and light/dark modes; backend, auth, CSP, and renderer invariants
> above stay unchanged.

1. **One in-tree daemon, `v5webd`, serves HTTP, the API and the bundle.** Static
   aarch64 musl, one process, one thread, `poll()`, no fork per request, no CGI,
   no second supervised process. The decision core (`src/v5webd/web_core.c`) is
   pure - no I/O, no clock - so the host suite judges every branch.
2. **It owns TCP 80 on `br-lan` and does not listen until it has a credential.**
   Without a valid `/data/v5/secrets/gui.token` it publishes
   `web.state=unprovisioned` and binds nothing: "unauthenticated denied" is
   satisfied by not being reachable at all, and an unprovisioned box leaves port 80
   free for a bulk push. The bind is dual-stack wildcard and the LAN/WAN boundary
   is the nftables input chain, exactly as it already is for SSH (port-surface F3).
3. **Authentication is a provisioned bearer token, never a password.** 32 random
   bytes, mode 0600, readable only by root, provisioned over SSH, exchanged for a
   memory-only session cookie (HttpOnly, SameSite=Strict) plus a per-session CSRF
   token. Rotation is "rewrite the file, SIGHUP" and drops every session.
4. **No TLS in this decision.** No TLS server library is pinned, and pinning one is
   a supply-chain decision of its own. Until then the session cookie crosses
   `br-lan` in cleartext; that is written down in
   [gui-plane.md](../../reference/gui-plane.md) and is the next security item for this
   plane. It is why the token is single-purpose and revocable.
5. **The GUI is a renderer, not a second judge and not a second writer.** It reads
   `state.json`/`health.json` and proxies the owning daemon's own documents; it
   never computes a domain fact, never execs `ip`/`nft`/`uci`, and writes only
   its session table, its lag rows, and - once parity row 25 exists - the operator
   portmap overlay. Actions are bounded: `restart` any unit, `stop` never for
   `v5super`/`v5state`/`v5health`/`v5logd`.
6. **The read side is extensible by construction; the write side is not.** A new
   producer fact appears with no GUI change (the Facts page renders the whole map),
   a new field in a proxied document appears with no GUI change (the raw Document
   view), a new page is one module plus one route entry - and a new write is
   always a deliberate server route with the owning validator borrowed, never a
   second implementation of a rule.
7. **The GUI never decides which setting wins.** The four-level ladder (image
   default < user document < domain overlay < runtime plan) is owned by the daemon
   that merges; the GUI shows declared vs measured with the source of each and
   refuses to write a key outside the declared schema. A key nobody consumes is
   read-only with that reason printed - a button that does nothing would be the
   same lie as a fake green.
8. **Row 68 is answered by absence plus visibility.** The uplink plugin appears as
   status (`v5.uplink.status.v1`), read-only; there is no browser path into the
   plugin, no upload, no run, and `plugins.js` stays out of the image.

## Consequences

- Port 80 gains a third owner on the wire, and `port-surface.md` must record it.
  The **port** surface itself does not grow: 80 was already admitted.
- `devput.py`'s bulk path needs port 80 free. The rule is now explicit: use an
  unprovisioned box, stop the unit for the transfer, or push over SSH
  (`tools/devkit/push.py`). The comment that said "the image has no httpd" is
  corrected in the same change.
- The fact table grows by six keys (`web.*`), and the capacity gate watches them.
- A hand-written HTTP parser is security-sensitive. The subset is deliberately
  narrow (no chunked, no upgrade, bounded head/body/connections, no TLS), and
  `web_core.c` is the one file in the tree that should always get a second reader.
- The GUI is not a boot dependency: `required = 0`, the box remains fully
  manageable over SSH and the serial console without it.

## Alternatives

- **Pinned uhttpd (or lighttpd) plus a CGI/FastCGI backend.** Rejected: a second
  supervised process, a new pinned source with its own CVE surface, and a CGI
  boundary that contradicts "never shells out".
- **BusyBox `httpd` plus CGI.** Rejected: no authentication, and CGI is shelling
  out by definition.
- **LuCI.** Excluded by ADR-0024 section 4 and superseded ADR-0002, and it would
  drag in uci/rpcd as a configuration authority this repository does not have.
- **A V5-published ubus adapter.** Rejected for now: it solves a netifd-shaped
  problem the box does not have - `v5netd` owns the network and already answers on
  its own socket.
- **Password authentication against `/etc/shadow`.** Rejected: row 63 removed the
  password path deliberately; reintroducing one for the GUI would undo it.
- **TLS now.** Deferred, not rejected: it needs a pinned TLS library and its own
  supply-chain review, and the box has no such pin today.
