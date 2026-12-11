# ADR-0029: port 80 answers one redirect, and the dev transfer channel moves to SSH
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0029-cleartext-redirect.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-19**

> **Amends [ADR-0028](0028-gui-tls.md) decision 2** ("one port: 443, TLS only, no
> cleartext fallback"). The *content* rule does not move: nothing but a status
> line is ever served in clear.
>
> **Amended by [ADR-0039](0039-gui-cleartext-plane.md): decision 1** no longer
> describes the default. The cleartext port now serves the application itself,
> and this redirect is what the `--tls on` mode answers on 80 - every rule below
> (GET/HEAD only, 405 with `Allow`, 421 on a foreign Host, 400 on an
> absolute-form target, the built Location, `no-store`) still governs it there.
> Decision 5's port guard is widened, not repealed: `devput.py` refuses `:80`
> on either fact.

## Context

The operator's report after `5.0.0-alpha.33` was short: typing `192.168.9.1`
into a browser is refused. The box was working as designed - a bare address
makes the browser use `http://` on 80, where nothing listens - and the runbook
said so. The design was still wrong for a gateway, for two reasons:

1. **No header can fix it.** HSTS applies only to domain names: RFC 6797 section
   8.1.1 says a user agent MUST NOT note an IP-literal host as a known HSTS
   host, and section 4 says address identification is excluded outright. An
   operator who types the address the box shipped with therefore cannot be
   helped by anything the TLS listener sends. The first roundbook edit after
   alpha.33 claimed otherwise; that sentence was wrong and is fixed.
2. **A refusal is indistinguishable from a broken box.** "Connection refused"
   is what a dead daemon, a wrong address and a firewall drop all look like. On
   a gateway whose whole job is to be reachable, that is a bad first message.

Port 80 was also carrying the dev transfer channel: `devput.py` has the box run
`nc -l -p 80` over the serial console and streams a file into it at ~68 MiB/s.
That listener is **unauthenticated**: while it is up, any host on the LAN can
connect and write into the file it was pointed at. It exists only during a
build session, but it is a write surface with no credential.

## Decision

1. **`v5webd` opens a second listener on 80 that serves one thing: a `308`
   to the TLS listener.** No body, no bundle, no API, no `/healthz`, no error
   page with prose. `GET`/`HEAD` are redirected; any other method is `405`
   with `Allow: GET, HEAD`; a `Host` the box does not own is `421` (the same
   anti-rebinding rule the API uses); an absolute-form target is `400`.
2. **The redirect inherits deny-by-default.** It binds only after the TLS
   listener is up, and an unprovisioned box binds neither port. A failure to
   bind 80 (a transfer, another httpd) logs once and leaves 443 serving: a
   convenience may never cost the plane.
3. **The Location is built from the validated Host and the decoded path**,
   with the Host's port dropped (a browser sent `:80`; keeping it would loop)
   and the TLS port added only when it is not 443. It is capped at 768 bytes.
4. **Cleartext answers carry no HSTS and are never cached** (`no-store`). One
   log line a minute carries the count, not one line a request.
5. **The dev transfer channel moves to SSH.** [push.py](../../../tools/devkit/push.py)
   is the bulk path (key-only, digest on both ends, `--skip-if-match` so an
   unchanged image costs one hash). `devput.py` refuses a box whose
   `web.redirect` fact is 1 and names push.py; it stays for a box that runs no
   GUI (`--http-port off`).
6. **Two facts, no health row:** `web.redirect` (1/0) and
   `web.redirect_requests` (since start). A redirect port that failed to bind is
   a fact an operator can read, not a red row on a healthy box.

## Consequences

- **A bare address now reaches the sign-in page.** The first visit is still the
  certificate warning; the redirect only removes the dead end.
- **The LAN's port-80 surface is now answered by the GUI** for every admitted
  host, not only during a build. It answers `308`/405/421 and nothing else,
  which is a smaller surface than the unauthenticated `nc` it replaces - but it
  *is* a listener, so [port-surface](../../reference/port-surface.md) recounts.
- **Staging a drill costs an SSH transfer.** Measured on this box: 18.5 MiB in
  24.2 s through push.py's paramiko transport (0.77 MiB/s), 6.2 s through the
  system `ssh` binary (3.0 MiB/s); the retired `nc` path was ~68 MiB/s. A
  drill stages one changed image, and `--skip-if-match` keeps an unchanged p25
  at one hash. If the transport ever becomes the bottleneck, the fix is a
  measured transport inside push.py, not a second listener.
- **IPv6 literals work again, by accident of the fix.** The Host check's
  character-count heuristic refused every IPv6 literal whose first character was
  a-f - including `fd00:9::1`, the box's own ULA (measured on the box: `Host:
  [fd00:9::1]` answered 421 while `[::1]` answered 401). It now parses with
  `inet_pton`, so the second way in the runbook documents actually works, and a
  dotted quad that is not an address (`999.1.1.1`) is no longer accepted as a
  literal.
- **Still absent, deliberately:** a redirect page with a link, `Alt-Svc`,
  HSTS preload (impossible for an address), and any cleartext content.

## Alternatives

- **A small HTML page on 80 ("click here for https").** Rejected: it is content
  in clear, and a page invites the assumption that the plane works in clear.
- **Keep 80 for `devput` and tell operators to type the scheme.** Rejected:
  that is the report that started this round, and it leaves an unauthenticated
  write listener in the image's story.
- **Bind 80 only when idle, hand it to a transfer on request.** Rejected: two
  owners of one port, coordinated by a race; the transfer path already has a
  credential (SSH) and does not need the port.
- **A public hostname plus a CA certificate.** Out of scope and out of reach:
  the box is reached by address on a LAN.

## Evidence

(local workstation capture) (untracked): the redirect on the box
(`curl -i`), the fact pair in `state.json`, the socket suite's cleartext
transcript (88 checks), and the staging measurement above.
