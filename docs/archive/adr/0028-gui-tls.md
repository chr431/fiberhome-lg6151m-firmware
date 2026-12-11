# ADR-0028: TLS on the GUI plane, with a certificate the box mints for itself
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0028-gui-tls.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-19**

> **Amended by [ADR-0039](0039-gui-cleartext-plane.md): decision 2** ("one port:
> 443, TLS only, no cleartext fallback") no longer describes the default. The
> cleartext plane serves the application on 80, and TLS is what `--tls on`
> selects. Every other decision here - the pinned OpenSSL, the minted leaf with
> its fixed validity window, the 0600 key, the TLS 1.2+ AEAD floor, the poll-loop
> handshake - is unchanged and still governs that mode.

## Context

[ADR-0026](0026-gui-plane.md) put the gateway's own GUI on TCP 80 over
`br-lan`; [ADR-0027](0027-gui-password.md) replaced the provisioned token with a
password. Both accepted cleartext, and ADR-0027 recorded the reason: the image
had no TLS-capable stack, only hostapd's internal crypto, which on this snapshot
has no EC. The result was a single credential crossing the wire in the clear and
a session cookie anyone on the LAN could read and replay for eight hours.

That is the last gap in the plane. Everything else ADR-0026 promised - one
in-tree daemon, deny-by-default, memory-only sessions, per-session CSRF - is
built and proved on the box.

The options were:

1. **Leave it in cleartext.** Rejected. The password is now the only credential;
   cleartext transport turns every LAN observer into an operator.
2. **Terminate elsewhere.** There is no second box on this plane; the lab is one
   device and one workstation.
3. **TLS on port 80.** Rejected. Port 80 is the dev transfer channel
   (`devput.py` fills a `/data` path over TCP with the device-side `nc`), and the
   GUI would have to be stopped for every file move.
4. **Own a crypto stack.** Chosen.

## Decision

1. **One backend: OpenSSL 3.5 LTS (3.5.9), static for aarch64-musl.**
   Pinned in [sources.lock](../../../sources.lock) (tarball SHA-256
   `603f5602…`, verified against upstream's published `.sha256`), built by
   [openssl_build.sh](../../../tools/build/openssl_build.sh). It was chosen over
   mbedTLS and BearSSL for one reason beyond TLS: the same "OpenSSL-class
   backend" is the documented blocker for WPA3-SAE on the AP build
   ([hardware-driver-gaps](../reference/hardware-driver-gaps.md), row 6). One
   dependency, two payoffs.
2. **One port: 443, TLS only, no cleartext fallback.** A box that cannot mint or
   load a certificate opens no port at all - the same deny-by-default as
   ADR-0026 decision 1. The firewall admits 443 on `br-lan`
   ([configs/net/nft.json](../../../configs/net/nft.json)); 80 stays admitted
   because it belongs to the dev transfer channel, not to the GUI.
3. **The certificate is minted on the box, not shipped in the image.** A
   self-signed P-256 leaf with a **fixed validity window** (2020-01-01 ..
   2040-01-01) and SANs for `192.168.9.1`, `127.0.0.1`, `localhost` and the
   box's host name. The fixed window is the decision that matters: a box with no
   uplink never sees SNTP, and a certificate minted at 1970 is refused by every
   client that has the right time. The client judges the window, so the box does
   not need a clock to be believed. `--san` replaces the name list and
   `--regen-cert` re-mints; a changed LAN address therefore has a one-line
   remedy.
4. **The key is a device secret, and it lives like one.**
   `/data/v5/secrets/gui.key`, mode 0600, next to the credential record; the
   certificate at `gui.crt`, 0644. Both are minted on first start, both are
   reloaded by SIGHUP (a live session keeps the context it negotiated; the next
   connection uses the new one).
5. **Protocol floor TLS 1.2, AEAD only, nothing resumable.** Minimum version
   TLS 1.2, cipher list `ECDHE+AESGCM:ECDHE+CHACHA20`, TLS 1.3 negotiated when
   offered, no tickets, no renegotiation, no compression, server preference on.
6. **What the browser gets on top of the old plane:** the session cookie is
   `Secure`, every answer carries `Strict-Transport-Security`, and the CSP,
   `nosniff` and referrer policy are unchanged. HSTS is a no-op for an IP
   literal (RFC 6797) and effective the moment the box is reached by name.
7. **The handshake is driven by the poll loop.** No thread, no blocking accept:
   a peer that connects and says nothing costs one of the eight slots and its
   5 s deadline, never the daemon.

## Consequences

- **The first visit is a browser warning**, by construction: nothing signs this
  certificate but the box. The operator compares the fingerprint the daemon logs
  with the one the browser shows and accepts once (the runbook has the exact
  steps). That is trust-on-first-use on a LAN, stated plainly rather than dressed
  up as PKI.
- **Cost measured on the box** (2026-11-19, WiFi, 10 trials): handshake median
  **30.7 ms** (min 10.0, max 31.9); TLS 1.3 / `TLS_AES_256_GCM_SHA384`
  negotiated; forced TLS 1.2 succeeds; forced TLS 1.1 is refused. The PBKDF2
  cost from ADR-0027 (0.29 s per attempt) is unchanged and now happens inside
  TLS.
- **Image size:** the linked daemon is 6.6 MB (from 319 KB), 2.23 MB after xz -
  a 2.2 MB growth of a 16 MB squashfs in a 128 MiB rootfs partition (`p26`).
  Measured, not estimated, and it is the price of a static OpenSSL 3 provider.
- **OpenSSL joins the SBOM and `cvecheck`.** A CVE in the stack is now a GUI
  outage risk, so the pin is a real maintenance object, not a build detail.
- **Still absent, deliberately:** client certificates, per-user accounts,
  HSTS preload, OCSP/CRL. One admin, one password, one self-signed leaf.
- **The dev loop needs the model, not just the binary.** `v5fw` re-applies the
  image's firewall model when it drifts, so a hand-added 443 rule is gone within
  one tick. Before an image carries the new model, the loop bind-mounts
  `/data/v5/dev/nft.json` over `/etc/v5/net/nft.json` - which is what made the
  dev-loop measurement above possible (evidence `02-ruleset.txt`).

## Alternatives considered

- **mbedTLS 3.6 (smaller, ~150-250 KB):** rejected; it does not unblock SAE.
- **OpenSSL 3.0 LTS:** support ends 2026-09, before this image's window.
- **TLS on 80, keeping the GUI there:** rejected (devput collision, above).
- **A published key in the image:** rejected outright. A key everyone can read
  is not a key; the certificate must be per-device or the plane is theatre.

## Evidence

(local workstation capture) (untracked): the pinned-client proof
(`01-tls-proof.json`), the ruleset and its 443 line (`02-ruleset.txt`,
`03-input-chain.txt`), the converged model (`04-nft-status.json`), the facts
(`05-state.json`), the certificate text
(`06-cert.txt`), `v5ctl status` (`07-v5ctl-status.txt`) and the three browser
screenshots over `https://192.168.9.1/` (`08`-`10`).
