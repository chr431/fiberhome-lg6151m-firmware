# ADR-0027: the GUI credential is a password, with a published default and a forced first change
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0027-gui-password.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-19**

## Context

[ADR-0026](0026-gui-plane.md) decision 3 made the gateway GUI's credential a
provisioned 32-byte bearer token, readable only over SSH. It worked - the plane
shipped, the socket suite proves 401/403/429 and the cookie flags, and the box
served its pages. It also failed its own usability test on the first real use:
the operator's verdict was that copying a 64-hex secret out of `/data` and
pasting it into a browser is too much friction for a management surface, and the
request was a password with an image default and a forced first change.

The constraints that shape the replacement:

- **There is no password path on this box.** Both `/etc/shadow` accounts are
  locked (row 63, a deliberate hardening), so there is nothing to reuse and no
  `crypt()` in the image's musl build to reuse it with.
- **No TLS server library is pinned** (ADR-0026 decision 4, still true): the
  credential crosses `br-lan` in cleartext either way, so the change does not
  alter that exposure - it is recorded again below.
- **The listener is `br-lan` only.** Port 80 is admitted on the LAN bridge
  alone; the guest bridge is a second bridge with its own L2, and the WAN cannot
  reach it ([port-surface.md](../../reference/port-surface.md) row 20).
- **A gateway's first run must not need a console.** A consumer CPE ships a
  default password for exactly this reason: the person holding the browser has no
  shell, and requiring one makes the GUI a feature for people who already have
  root.
- **The bus factor is one operator with SSH.** Every failure mode has to be
  recoverable in one command, on the box, without a reflash.

## Decision

1. **One account, one credential: a PBKDF2-HMAC-SHA256 record.** `admin` at
   `/data/v5/secrets/gui.passwd`, mode 0600, root-owned, a documented JSON
   document (`v5.gui.credential.v1`: schema, user, algo, iterations, salt, hash,
   must_change, changed_ms). The hash is salted with 16 bytes from `/dev/urandom`
   and derived at 100000 iterations over one 32-byte block (20000 until the
   2026-11-21 amendment below). The iteration count is
   stored in the record, so raising it later is a rewrite, not a migration. The
   KDF is implemented in-tree (`src/v5webd/cred.c`) because the image pins no
   crypto library; it is verified against published known-answer vectors for
   SHA-256, HMAC and PBKDF2, and the socket suite writes and reads the record with
   Python's `hashlib` so the format cannot drift into a private dialect.
2. **The image carries one published default password.** It is defined once, in
   `src/v5webd/cred.c`, and named in
   [the runbook](../../runbooks/gui-access.md). It is not a secret and is not treated
   as one: an operator has to be able to type it without touching the box, which is
   the entire point of the decision. It is a **handover** credential.
3. **Every provisioned record carries `must_change=1`.** A session minted while
   that flag is set may change the password and do nothing else: every data
   endpoint answers `403 password_change_required`, and `GET /api/v1/session` is
   allowed only so the form can get its CSRF value after a reload. The new
   password is 10 to 128 bytes, free of control characters, not the default, not
   one repeated character, not on a six-entry refusal list, and not the current
   one. It is persisted before it is adopted: a failed write must not change who
   can sign in.
4. **First boot provisions, and the manual paths stay explicit.** An absent
   record is written from the default before the daemon binds; `v5webd
   --provision` does it by hand (refusing an existing record) and `v5webd
   --reset-password` rewrites it with the default and `must_change=1`. A running
   daemon stats the record on every sign-in attempt and reloads it when it moved,
   dropping every session: an operator's reset is effective at the next attempt,
   without a signal or a restart.
5. **The token path is removed, not kept beside the password.** `--init-token`,
   `gui.token` and `{"token":...}` are gone. Two credentials would mean two
   throttles, two rotation stories, two ways to be locked out, and a permanent
   "which one is authoritative" question - for no capability the password lacks.
   A record left on an upgraded box is inert.
6. **No TLS, unchanged.** ADR-0026 decision 4 stands: the cookie and now the
   password cross `br-lan` in cleartext until a TLS server library is pinned and
   reviewed. This ADR does not make that worse (the token crossed the same wire)
   and does not fix it.

## Consequences

> **Note (2026-11-21, Lead decision, audit A24):** the KDF cost in decision 1
> moved from 20000 to **100000** iterations - 1.47 s a sign-in on this box
> (14.7 us per 1000, linear to the 2M code limit). Records written before this
> date keep 20000 and still verify unchanged, because the count travels in the
> record; only new writes move. The cost table and its DoS arithmetic are owned
> by [gui-plane.md](../../reference/gui-plane.md) section 3.
>
> **Note (2026-12-07, amendment):** decision 1's KDF (`src/v5webd/cred.c`) now
> calls the pinned OpenSSL 3.5.9 library (`PKCS5_PBKDF2_HMAC` with
> `EVP_sha256()`, ARMv8 SHA-2 asm enabled per [ADR-0028](0028-gui-tls.md)),
> and `v5web_random_bytes` / CSRF comparison in `web_core.c` use OpenSSL
> `RAND_bytes` / `CRYPTO_memcmp`. The in-tree scalar SHA-256 primitive
> (`v5cred_sha256`) is retired, the PBKDF2 known-answer tests pin the deployed
> OpenSSL path, and the record format and 100000 iteration count are unchanged
> (measured on `5.0.0-alpha.46.dev.1`: **0.26 s** steady-state, down from 1.45 s).

- **A fresh box is reachable before anyone has signed in.** That is the price of
  "usable out of the box", and it is bounded: `br-lan` only, a session that can
  read nothing, one write to take the default away, and `web.must_change` telling
  the truth until then. The window closes at the first sign-in.
- **Whoever signs in first owns the GUI.** On an untrusted LAN that is a real
  risk; the recovery is the same as a forgotten password (root over SSH), and the
  alternative - no default - is the friction this ADR exists to remove.
- **The KDF runs in the daemon's single thread.** One sign-in stalls the poll loop
  by the measured cost (see [gui-plane.md](../../reference/gui-plane.md) section 3);
  the 5-per-minute-per-source throttle bounds the rate, and `web.serving`'s 15 s
  staleness window is far away from it. A future move to a worker is a change of
  *where* the hash runs, not of the record.
- **Port 80 is no longer free on a fresh box.** `devput.py`'s "port 80 is free -
  the image has no httpd" assumption dies: a bulk push now either goes over SSH
  (`push.py`) or stops the unit first. The runbook says so.
- **Row 67's evidence changes shape.** The token suite becomes the password suite:
  87 decision-core checks, 42 credential checks, 54 socket checks, plus the
  cross-implementation record test in Python.
- **Docs, not code, carry the default.** If the default ever changes, the runbook
  and `cred.c` move together; the constant is the owner and the runbook quotes it.

## Alternatives considered

- **Keep the token.** Rejected by the operator's use, not by a defect: the token
  is correct, and unusable for the person it is for.
- **A per-device default derived from the serial, or printed at first boot.** Both
  need the operator to read something off the box, which is the friction being
  removed. A serial-derived default is also computable by anyone who can read the
  serial, so it buys no secrecy - only a harder procedure.
- **Token *and* password.** Rejected: two auth paths, two throttles, two sets of
  docs, and the token would become a permanent bypass of the change policy.
- **No default; provision over SSH.** Rejected: "sign in once with the default and
  set your own" is one browser step; "create a record over SSH first" is the chore
  being removed.
- **Multi-user with usernames and roles.** Out of scope: one operator account is
  what the management surface needs today, and a user store, per-user audit and a
  role model are a design of their own. The record's `user` field exists so that
  design has a place to land.
