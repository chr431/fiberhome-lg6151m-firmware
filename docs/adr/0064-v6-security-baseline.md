# ADR-0064: the V6 security baseline - transport, first-boot access, the exposed set and DNS

Status: **accepted 2026-12-12**

> Amended by [ADR-0069](0069-v6-firstboot-wifi-gate.md): the first-boot
> authority boundary is the wired LAN, radios stay off before a root
> credential, and the first claim enables unique per-device Wi-Fi keys.
> Password input is stdin-only and never enters argv.

> Amended by [ADR-0068](0068-v6-lead-rulings-on-stock-return-portal-and-scope.md):
> confirms HSTS `max-age` at `600` seconds in decision 3.

## Context

V5's final decision on the management plane is
[ADR-0039](../archive/adr/0039-gui-cleartext-plane.md): port 80 cleartext on
`br-lan` is the default, TLS is the opt-in mode (`--tls on`), and the reason is
the operator's report that the desktop's anti-malware blocked the management
page. A self-signed certificate stops a passive sniffer and nothing more, while
every new client is blocked or taught to click through. V6's interface is LuCI,
not V5's own daemon, so ADR-0039's mechanism does not carry; its decision does,
and the three premises it rested on must be re-verified for LuCI rather than
inherited.

Measured on 2026-12-12:

- The current V6 prototype has one transport: cleartext HTTP. `10-lg6151m-defaults`
  seeds no `uhttpd` TLS configuration and no root password; it turns password
  authentication off for both dropbear paths and copies
  `/data/v5/etc/authorized_keys` when that file exists. The V6 README says
  "default HTTPS hardening pending".
- The `luci.lg6151m` ACL has 8 read methods (`slot_status`, `thermal_fan`,
  `modem_status`, `upgrade_status`, `modem_cells`, `modem_config_get`,
  `sms_list`, `usb_status`) and 8 write methods (`slot_commit`,
  `slot_rollback`, `modem_redial`, `modem_config_set`, `modem_reattach`,
  `sms_send`, `sms_delete`, `usb_mode_set`), and no `unauthenticated` section.
  The handlers' argument validation has not been audited.
- `lg6151m_5g.sh` adds `223.5.5.5` and `119.29.29.29` to every dial after the
  resolver the modem hands down.
- A public CA does not issue a browser-trusted certificate for a private
  address. The device is reached at `192.168.9.1`; Let's Encrypt's IP
  certificates cover public addresses only. In the default case there is no
  valid certificate, and the only routes to one are the operator's own domain
  through DNS-01 or a manually installed certificate.

**Ruled by the Lead on 2026-12-12:** the management interface is plain HTTP on
the LAN by default, as in V5; HTTPS is forced only when a certificate the
browser trusts is available, and otherwise it stays HTTP. First boot must set
the root password. The ruling carries five points: the HTTP default; the
first-boot password and key-only SSH; forced HTTPS as a mode, not a default;
no silent fallback to HTTP when a certificate expires; and the notice on the
cleartext login page. **Ruled by the Lead on 2026-12-12:** dial-up DNS takes no
hard-coded public resolver; by default only the DNS the modem hands down.

## Decision

1. **The default plane is cleartext HTTP on port 80 over the LAN.** It serves
   the whole management surface, as ADR-0039 decided for V5. The reason is the
   same: the default case has no browser-trusted certificate (the box is
   reached by a private address), a self-signed certificate buys little against
   an active attacker and costs every client an interstitial, and the
   management page must work on a client the operator does not administer.

2. **Forced HTTPS is a mode, and entering it requires a certificate the image
   can verify.** The mode is selected by configuration, not by the presence of
   a file. When it is entered, the box verifies that the certificate chains to
   a trust anchor in the image, covers the name the box is reached by, and is
   inside its validity window. Only then does 443 serve LuCI, 80 answer a 308
   redirect, and every answer carry HSTS. A self-signed certificate does not
   enter the mode; neither does a certificate for another name. The box
   re-checks the certificate at start and on reload and publishes the result;
   once the mode is entered it is sticky (decision 3), so a failed re-check
   does not drop the box to HTTP.

3. **A certificate that expires does not silently return the box to HTTP.**
   Once forced HTTPS is entered, the mode is sticky: an expired or
   no-longer-verifying certificate leaves 443 serving LuCI with that
   certificate, logs the failure and publishes it as a management fact; the
   box does not answer the application on 80. The operator disables forced
   HTTPS explicitly over SSH or the serial console, and that action is logged.
   HSTS is sent with a bounded `max-age` - proposed: 600 seconds - so a browser
   pinned by the mode can reach the explicit switch within the bound instead of
   being pinned to a plane the box no longer serves. The exact value and the
   status field are proposed and open; the no-silent-fallback rule is the
   Lead's.

4. **First boot has no default or empty management credential.** No image
   ships a root password hash. The first management session is a
   password-setting session: LuCI serves that page and refuses every other
   view, and rpcd refuses every method outside it, until the root password is
   set. The password authenticates the management session; SSH stays key-only
   (`PasswordAuth=off`, `RootPasswordAuth=off`) and the password is not an SSH
   credential. A box with neither a seeded key nor an operator key is managed
   over the serial console until a key is installed; the seeded key from
   `/data/v5/etc/authorized_keys` is the registered interoperation surface
   (ADR-0062 decision 4), not a password path. The page and the exact rpcd
   gate are proposed; the requirements - no default credential, a password
   before any other view, key-only SSH - are the Lead's.

5. **The exposed set is an allowlist, and the audience is part of it.** The
   baseline is the table below. Anything else listening is a defect.

   | Service | Port / protocol | LAN (`br-lan`) | USB (`usb0`) | WAN |
   |---|---|---|---|---|
   | LuCI (`uhttpd`) | 80/tcp; 443/tcp in forced HTTPS | yes | no | no |
   | SSH (`dropbear`) | 22/tcp, key-only | yes | yes | no |
   | DNS (`dnsmasq`) | 53/udp and 53/tcp | yes | no | no |
   | DHCP (`dnsmasq`) | 67/udp, 68/udp | yes | no | no |
   | DHCPv6 and RA (`odhcpd`) | 547/udp, 546/udp, ICMPv6 RA | yes | no | no |
   | `rpcd` and `ubus` | unix socket | local only | local only | local only |
   | `luci.lg6151m` RPC | `ubus` object | session and ACL; 8 read / 8 write; no unauthenticated method | same | same |

   The USB zone is a point-to-point management link (ADR-0016) and the
   prototype admits SSH and ICMP there, not HTTP; LuCI is a LAN service. The
   WAN admits no management service: the firewall's WAN input policy is the
   gate, and the listener's bind address is not trusted to provide it.

6. **The RPC surface is the 16 methods in the ACL, and every method is in the
   ACL.** The read set is `slot_status`, `thermal_fan`, `modem_status`,
   `upgrade_status`, `modem_cells`, `modem_config_get`, `sms_list` and
   `usb_status`; the write set is `slot_commit`, `slot_rollback`,
   `modem_redial`, `modem_config_set`, `modem_reattach`, `sms_send`,
   `sms_delete` and `usb_mode_set`. No method is unauthenticated. A method
   that is not in the ACL is not reachable, and a handler whose arguments are
   not validated is a defect: the validation review is part of the LuCI app
   change, one row per handler naming the input, the check and the command it
   reaches.

7. **Dial-up DNS takes no hard-coded public resolver.** The dial-up protocol
   adds only the resolver the modem hands down. If the modem hands none, the
   interface has no resolver and the LAN has no DNS until the operator
   configures one; that is the default, not a failure to paper over. The LAN
   resolver is configured so that it does not add an upstream of its own: no
   `/etc/resolv.conf` entry and no static forwarder is used unless the operator
   sets one. An operator's explicit upstream is a configuration change, not a
   default. The two literals in `lg6151m_5g.sh` are removed, and a test refuses
   a public resolver literal in the feed.

8. **ADR-0039's three premises are re-verified for LuCI, not inherited.**
   - **LAN-only.** The prototype seeds no listener restriction; the LAN-only
     property is the firewall's, not `uhttpd`'s. The baseline requires the
     listener to bind the LAN bridge or the firewall to prove the WAN
     exclusion, and a test checks that the WAN cannot reach 80, 22 or 53. The
     premise is a requirement to prove, not a fact carried from V5.
   - **No feature needs a secure context.** LuCI is not V5's interface, and
     its views have not been checked. The baseline requires a check that lists
     the browser APIs the shipped views use and refuses a secure-context-only
     API in the HTTP default; until that check exists, the premise is
     unverified and the default rests on the Lead's ruling, not on the V5
     argument.
   - **The middleware is transport-independent.** LuCI's session, ACL and
     rpcd sit above HTTP, but the session cookie's `Secure` flag and HSTS must
     follow the transport, not a constant. The baseline requires
     `HttpOnly; SameSite=Strict` in both modes, `Secure` only in the HTTPS
     mode, and no HSTS in the HTTP mode, with a test for each mode.

9. **The cleartext login page says what cleartext means.** When the page is
   served over HTTP, the sign-in view carries one line: the password crosses
   the LAN unencrypted, this is the default plane, and HTTPS is the opt-in
   mode. It is translation-catalogued like every other string and it sits on
   the page that collects the credential, not in a document the operator has
   to find (ADR-0039 decision 8, carried).

10. **What enforces this.**
    - The V6 security-baseline check lands with the V6 base-files change. It
      refuses: a `luci.lg6151m` ACL with an `unauthenticated` section or a
      method outside the 16; an image with a root password hash; a default
      `uhttpd` configuration with TLS enabled; a forced-HTTPS configuration
      without a certificate; the two public resolver literals, or any other
      public resolver literal, in the feed; a service table row that the
      firewall zones do not admit; a missing cleartext notice; and a session
      cookie with a constant `Secure` flag or HSTS in the HTTP mode.
    - The LuCI app change lands the per-handler validation review and a
      `test_v6_modem_rpcd` case per handler; the port-surface audit compares
      the box's listening sockets with decision 5's table.
    - The V6 base-files change verifies both paths on the device: the HTTP
      default, and the forced-HTTPS mode with a trusted certificate and with
      an expired one. The expired-certificate case is the test of decision 3:
      443 still serves, 80 does not serve the application, and the explicit
      disable works.
    - The DNS test is part of the V6 modem change: a literal `223.5.5.5` or
      `119.29.29.29` in the feed fails, and a dial with no modem DNS leaves the
      interface without a resolver.

## Consequences

- **The default is a page that opens.** The box ships the plane ADR-0039
  chose, for the same reason, and the operator who wants HTTPS gets a mode
  that is entered only when a certificate can actually be verified. The cost
  is named: on the LAN, the password and the session cookie are in flight in
  cleartext.
- **A certificate failure does not take the management plane away.** The mode
  is sticky, the failure is published, and the explicit switch is a logged
  action. The cost is that an expired certificate shows a browser
  interstitial until the operator replaces it or disables the mode; that is
  the honest failure, not a silent downgrade.
- **First boot has one credential path and no empty one.** A fresh box has no
  password and no SSH password; the first session sets the password, and SSH
  needs a key. A box with no key is a serial-console box until a key is
  installed, which the install ruling already assumes.
- **The exposed set is small and written down.** Seven rows, one audience
  each. A new listener is a change to this table, and the port-surface audit
  is where it shows.
- **DNS follows the modem.** A modem that hands no resolver gives the LAN no
  DNS; the operator can set one, but the firmware no longer chooses a public
  resolver for the operator. That is the ruling's intent: the box does not
  silently direct the operator's queries to a third party.
- **What is given up.** There is no HTTPS by default, no self-signed
  certificate path that pretends to be trusted, and no public resolver
  fallback. A user who wants a trusted certificate must own a name and use
  DNS-01, or install a certificate by hand.

## Alternatives

- **HTTPS-only with a self-signed certificate, as V5 tried before ADR-0039.**
  Rejected: it is the configuration that made the management page unreachable
  behind desktop anti-malware, and a self-signed certificate does not stop the
  attacker who can serve his own.
- **HTTP and HTTPS both serving the application by default.** Rejected: two
  answers to "what is being served", and a browser that used 80 would never
  see the TLS one; ADR-0039 rejected the same alternative for V5.
- **Fall back to HTTP when the certificate expires.** Rejected by the ruling:
  a browser pinned by HSTS would then be unable to open the box, and the
  operator would have no page to fix it from.
- **Keep a public resolver as a fallback when the modem hands none.**
  Rejected by the ruling: the default path would send the operator's queries
  to a third party the operator did not choose. No resolver is the honest
  state, and an explicit upstream is one configuration line away.
- **Trust the listener's bind address for LAN-only.** Rejected: the prototype
  seeds no bind restriction, and a listener configuration is easier to change
  than the firewall. The firewall proves the WAN exclusion; the audit checks
  it.
