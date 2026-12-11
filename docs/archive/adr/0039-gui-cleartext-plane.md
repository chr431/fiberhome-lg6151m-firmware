# ADR-0039: the GUI plane is cleartext on br-lan, and TLS is the opt-in mode
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0039-gui-cleartext-plane.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-22**

> **Amends [ADR-0028](0028-gui-tls.md) decision 2** ("one port: 443, TLS only, no
> cleartext fallback") **and [ADR-0029](0029-cleartext-redirect.md) decision 1**
> (port 80 answers one redirect). Neither the TLS plane nor the redirect is
> removed: both are still built, tested and reachable - as what `--tls on`
> selects.

## Context

The operator's report: **the gateway's management page is being blocked by the
desktop's anti-malware.** The box serves a certificate nothing can verify - it
mints its own leaf (ADR-0028 decision 3), because a gateway reached by address on
a LAN has no name for a public CA to sign - and a product that scans HTTPS has
exactly two choices when the upstream chain does not validate: intercept and
flag, or block. Most block. The page is then unreachable for a reason no setting
on the box can fix.

That is the same fact seen from the other side. **What self-signed TLS buys is a
defence against a passive sniffer**, and nothing more: an active attacker on the
broadcast domain (ARP spoofing, a hostile AP) serves his own self-signed leaf and
the browser shows the operator the identical "not secure" warning he has been
taught to click through. The protection against the adversary who matters is
therefore close to zero, while the interoperability cost - every new client
blocked or taught to trust once, and a page that security software intercepts -
is paid on every visit.

Three facts bounded the decision, all verified in this round:

1. **The plane is already LAN-only.** `configs/net/nft.json` has
   `input_policy: drop`; the `lan` zone admits `dhcp, dhcpv6, dns, ssh, http,
   https, icmp`, the `guest` zone admits no HTTP at all, and `wan` admits only
   `udp/68`. The risk being accepted is `br-lan`, not the internet.
2. **Nothing in the bundle needs a secure context.** The SPA uses no
   `navigator.clipboard`, `crypto.subtle`, `serviceWorker`, `getUserMedia` or
   `Notification`; `Secure` on the cookie is already conditional on the
   connection (`web_core.c`), and HSTS was already conditional on the same flag.
   Cleartext costs the plane no capability.
3. **The middleware is not transport.** Deny-by-default (no credential record, no
   listening port), memory-only sessions, a per-session CSRF token, the Host
   check that defeats rebinding, the per-source throttle that answers `429` after
   eight attempts, PBKDF2 at 100k iterations and a `must_change` record on a
   fresh box all sit above the transport and all stay.

## Decision

1. **Cleartext on 80 over `br-lan` is the default plane**, serving the whole
   surface - bundle, API, `/healthz` - exactly as the TLS plane did. The
   operator accepted the risk in this round, in these words: *"我明确接受风险,
   接下来把HTTP作为默认"*.
2. **TLS is the opt-in mode: `--tls on`.** It is ADR-0028 unchanged - 443 with
   the box's own certificate, HSTS on every answer, `Secure` cookie - plus the
   ADR-0029 redirect on 80 while 443 is bound. The plane that serves the
   application is chosen by the mode; the two never both serve it.
3. **The mode decides the port, not the argument order.** `--listen` still says
   where the serving listener binds and keeps its default per mode (80, or 443
   with `--tls on`). `--http-port` without `--tls on` is **refused at start**
   (`exit 2`), not ignored: an operator who believes 80 redirects while 80 is
   the plane would be reading a fiction.
4. **What a cleartext answer promises, and what it does not.** It carries CSP,
   `nosniff`, `Referrer-Policy: no-referrer` and `no-store` as before, and it
   carries **no HSTS** - a user agent ignores it there, and promising it would
   pin a browser to a plane that stopped speaking TLS. The session cookie is
   `HttpOnly; SameSite=Strict` and **not** `Secure`, which would strand it.
5. **One new fact, `web.transport`** (`http` | `https` | `none` while nothing
   is bound), and `web.redirect` keeps its ADR-0029 meaning: it reads 1 only in
   the TLS mode, when 80 answers the 308. `STATUS` over the control socket
   reports the transport beside `tls` and the fingerprint.
6. **No certificate is minted, loaded or watched in cleartext mode**: no
   `gui.crt`, no `gui.key`, no SIGHUP reload, nothing to keep current. The TLS
   machinery stays compiled in, because a managed deployment that can install a
   CA - or that terminates TLS elsewhere - selects it with one argument.
7. **The port guard reads the fact, not the port.** `devput.py` used to refuse
   `:80` when `web.redirect=1`; it now refuses when **either** `web.transport=http`
   or `web.redirect=1` says the GUI owns the port. Otherwise the cleartext
   default would silently restore the unauthenticated `nc` write listener that
   ADR-0029 retired.
8. **The sign-in page says so.** When the browser's own `location.protocol` is
   `http:`, the form carries one line: the password crosses the LAN unencrypted,
   that is the default plane, and `--tls on` serves HTTPS instead. It is
   translation-catalogued like every other string, and it is stated on the page
   that collects the credential rather than in a document the operator has to
   find.

## Consequences

- **What an attacker on `br-lan` gains:** the password in flight and a session
  cookie it can replay for eight hours. Accepted, and named here rather than
  buried: this is the price of a management page that works on a client the
  operator does not administer.
- **What the LAN loses:** nothing functional. The first visit is a page instead
  of an interstitial, no client imports a trust anchor, and no security product
  has an opinion about the box's chain.
- **A bare address reaches the sign-in page directly**, which is what ADR-0029
  was reaching for with a redirect. That decision's port-80 surface is now *the*
  surface rather than one status line, so
  [port-surface](../../reference/port-surface.md) recounts it by amendment.
- **HSTS is now conditional on something real.** On an address literal it never
  applied (RFC 6797 section 8.1.1); on a name it now follows the mode, so the
  pin cannot outlive the plane.
- **The opt-in path is the same code, proved by the same suite.** The socket
  suite runs a daemon in each mode (124 checks): the TLS half still pins the
  certificate, forces TLS 1.2, refuses cleartext bytes on 443 and answers the
  308 on 80; the cleartext half mints no certificate, sends no HSTS, drops
  `Secure` from the cookie and publishes `web.transport=http`.
- **Nothing in the image grows.** The OpenSSL link stays for the opt-in mode;
  no byte of it runs in the default one.
- **Still absent, deliberately:** a certificate for a public name (the box is
  reached by address), client certificates, per-user accounts, and any mixed
  mode that serves the application on both ports.

## Alternatives

- **Keep TLS and ship a trust anchor.** Rejected: a LAN has no CA, so every
  client imports one by hand, and the products that block the chain are exactly
  the ones that will not.
- **Both ports serve the application.** Rejected: two answers to "what is being
  served", and a browser that used 80 would never see the TLS one - so the
  administrator would have no way to tell which plane a given page came from.
- **Cleartext only, deleting the TLS plane.** Rejected: it throws away working,
  tested code and the per-device key, and it removes the one escape hatch a
  managed deployment has.
- **A random high port in cleartext.** Rejected: the operator types the address
  the box shipped with, and the firewall admits 80 for a reason.

## Evidence

- (local workstation capture) (untracked): the two-mode socket
  suite transcript, the deploy log, the facts on the box (`web.transport`), a
  browser capture of the cleartext page and of the sign-in notice.
- Host proofs in the tree: `tests/unit/webd_http_test.py` section 2k (cleartext
  plane end to end), section 2c (the TLS mode's redirect, unchanged),
  `tests/unit/c/test_web_core.c` (a cleartext answer carries no HSTS and no
  `Secure`), `tests/unit/test_devput.py` (the port guard refuses either fact).
