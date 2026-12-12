# GUI login latency: 1.45 s of scalar PBKDF2, and the 1 s client recovery it causes

> A correct sign-in takes 1-2 s on `5.0.0-alpha.45.dev.6` because two defects add
> up, and the first one *causes* the second. The daemon spends **1.45 s** deriving
> the key in pure C on a CPU that has ARMv8 SHA-2 instructions and already links
> OpenSSL 3.5.9 into the same binary; the derivation runs in the single-threaded
> poll loop, so the 1 s snapshot poll the login page keeps issuing is answered
> *after* the login response - which loses the forced refresh and puts the login
> form back on screen until the next tick. The second delay is not occasional: a
> 1.45 s window is longer than a 1 s interval, so at least one poll always falls
> inside the derivation and is answered behind it. Fixing the KDF removes ~1.3 s;
> fixing the client removes the rest and the flash.

## Question

Why does the web GUI take 1-2 s to enter the dashboard after a **correct**
password, and what is the smallest change that makes it fast without weakening
the credential?

## Method

Three sources, kept apart:

1. **On-box measurement** (live box, `5.0.0-alpha.45.dev.6`, Slot B,
   `192.168.9.1`), saved under
   (local workstation capture): the credential record,
   `POST /api/v1/session` timed with `wget` (wrong password, so the full KDF runs
   and the answer is a 401 - the KDF cost without the session work),
   `/proc/cpuinfo`, `openssl version`, `openssl speed sha256`, and the same KDF
   through the box's own `openssl kdf`.
2. **Static reading** of the request path (`web_core.c`, `v5webd.c`, `cred.c`)
   and of the client state machine (`app.js`, `api.js`), for what a timing
   cannot attribute.
3. **Arithmetic** from the two: PBKDF2-HMAC-SHA256 at `dkLen=32` is one block,
   one HMAC per iteration, two SHA-256 compressions per HMAC (the pads are
   pre-absorbed, the 32-byte message finalises in one block), so 100000
   iterations is ~200000 compressions of 64 bytes.

The browser-side phase distribution in section 3 is derived from the code and
those timings, not from a captured trace (open item 3).

## Evidence

### 1. The server: 1.45 s, and none of it is I/O

- The record on the box is `"algo":"pbkdf2-hmac-sha256","iterations":100000`
  ([ADR-0027](../archive/adr/0027-gui-password.md), [cred.h](../../src/v5webd/cred.h#L31-L35)).
- `POST /api/v1/session` measured `real 1.45` s on the box. The path is short:
  [api_login](../../src/v5webd/web_core.c#L1106-L1159) parses a 96-byte JSON
  body, [v5web_login](../../src/v5webd/web_core.c#L613-L663) checks the throttle,
  calls `v5cred_verify`, mints a session in memory and formats the cookie.
- Everything except the KDF is microseconds: one `stat` of the record, and only
  on the two auth routes ([v5webd.c:6204-6210](../../src/v5webd/v5webd.c#L6204-L6210));
  an 8-slot session scan; two `v5web_random_hex` calls; an in-memory string.
- The KDF is [v5cred_hash_pw](../../src/v5webd/cred.c#L200-L233): 100000
  iterations of HMAC-SHA256 over a 32-byte message, in scalar C compiled with
  `-std=c11 -Os -static` ([build_services.sh:14](../../tools/build/build_services.sh#L14)).

### 2. Why 1.45 s, when the box can do the same work in ~0.1 s

- The block function is a straightforward scalar loop
  ([cred.c:49-93](../../src/v5webd/cred.c#L49-L93)) and the finaliser pads **one
  byte at a time** ([cred.c:124-138](../../src/v5webd/cred.c#L124-L138)), so every
  32-byte message pays ~50 `sha_update` calls before its single compression.
  Measured: 200000 compressions in 1.45 s = 7.25 us each, 8.8 MB/s of SHA-256.
- The CPU has the instructions: `/proc/cpuinfo` lists `aes pmull sha1 sha2`, and
  `openssl version -a` reports `OPENSSL_armcap=0x3d`, which includes
  `ARMV8_SHA256`. The box's own `openssl speed sha256` reports `209913.79k` at
  16384 B (210 MB/s): the same 12.8 MB of compression is ~0.06 s at that rate.
- OpenSSL is already in the binary: [build_services.sh:87-90](../../tools/build/build_services.sh#L87-L90)
  links `v5webd` with `-lssl -lcrypto` for the TLS listener (ADR-0028), and
  [openssl_build.sh:51-58](../../tools/build/openssl_build.sh#L51-L58) configures
  `linux-aarch64` with asm enabled (no `no-asm`), so the SHA-2 code path is the
  hardware one.
- Measured through the same library: `openssl kdf ... PBKDF2` at the same
  `iter:100000` took `real 0.27` s **including process start**. In-process is
  expected 0.15-0.25 s (6-9x), with ~0.06 s as the compression floor and the
  HMAC/PBKDF2 per-call overhead setting the rest.
- The derivation runs in the daemon's single thread: `v5web_handle` is called
  synchronously from the poll loop ([v5webd.c:6231](../../src/v5webd/v5webd.c#L6231),
  loop at [v5webd.c:7243](../../src/v5webd/v5webd.c#L7243)), so a sign-in stalls
  every other connection for its duration - already recorded as accepted in
  [gui-plane.md section 3](../reference/gui-plane.md#L151-L160).

### 3. The client: the forced refresh is always the one that gets dropped

- The 1 s poll is armed once, at [app.js:503-507](../../rootfs/usr/share/v5web/app.js#L503-L507),
  with no idea whether a session exists: on the login form it keeps issuing
  `GET /api/v1/snapshot`, takes a 401 and runs the 401 branch,
  `snap = null; showLogin(true)` ([app.js:257-260](../../rootfs/usr/share/v5web/app.js#L257-L260))
  - once a second, forever, while nobody is signed in.
- The submit handler does not mark the UI busy
  ([app.js:386-399](../../rootfs/usr/share/v5web/app.js#L386-L399)); `busy` is set
  only inside `refresh` itself ([app.js:248-250](../../rootfs/usr/share/v5web/app.js#L248-L250)).
- `refresh(force)` reads `force` when it decides what to mount
  ([app.js:283](../../rootfs/usr/share/v5web/app.js#L283)) but **ignores it at the
  guard**: `if (busy) return;`. A forced refresh that arrives while any poll is
  in flight is dropped.
- Why a poll is always in flight at that moment: the interval is 1 s and the KDF
  window is 1.45 s, so at least one tick falls inside the window; its request is
  accepted by the daemon on a second keep-alive connection but is not read until
  `v5web_handle` returns from the login POST, so its 401 is written *after* the
  login 200. When `api.login` resolves, the poll's promise has not settled,
  `busy` is still true, and `refresh(true)` returns at line 249.
- The 401 then lands on a signed-in page: `snap = null` and the login form comes
  back. Recovery waits for the next tick: tick at `T+phi` (phi in [0,1)), 401 at
  `T+1.45`, next tick at `T+phi+1` or `T+phi+2`, so the wait after the KDF is
  0-1.0 s. Sign-in is 1.45 s + 0-1.0 s = 1.45-2.45 s, which is the reported
  "1-2 s".
- A second-order defect, when the order flips (a tick completed just before the
  POST): the stale 401 can land *after* a successful refresh and flash the login
  form for one frame. The 401 branch has no way to tell a poll that started
  before the session from a session that expired.
- Why the first version of this page said "occasional": with a 20k record (0.29 s
  KDF, written before 2026-11-21) the window is shorter than the interval and the
  poll often completes before login. On this box the record is 100k, so the race
  is the normal path, not a corner.

### 4. What it is not

| candidate | evidence it is not the cause |
|---|---|
| TLS handshake | the default transport is cleartext ([ADR-0039](../archive/adr/0039-gui-cleartext-plane.md)); the 1.45 s was measured over loopback HTTP |
| the snapshot fetch | a same-session snapshot answers in ~30 ms ([gui-plane.md section 3](../reference/gui-plane.md#L154)) |
| the page render | `mountRoute` builds local DOM from the snapshot already in hand |
| the record read | one `stat`, and only on the two auth routes |
| the iteration count being wrong | 100k is the ADR-0027 decision; the same count is 0.15-0.25 s done properly |
| the browser or the network | `wget` on the box, with no browser, measured the same 1.45 s |

### 5. The other software hashing in the image (audit)

A sweep of every digest path in the shipped system - the algorithm names, the
OpenSSL entry points, AF_ALG, each caller read - finds **two** in-tree
implementations. Step 1 removes one of them; the other is bounded and off this
path.

| where | what | who calls it | bound | cost | verdict |
|---|---|---|---|---|---|
| [cred.c](../../src/v5webd/cred.c#L22-L233) | SHA-256 + HMAC + PBKDF2, a private copy | the sign-in KDF | 100000 iterations | 1.45 s | step 1 deletes it |
| [v5hash.c](../../src/common/lg_hash.c#L1-L395) | MD5, SHA-1, SHA-256 + HMAC | only the plugin host's Lua API ([pluginv5.c](../../src/v5plugin/pluginv5.c#L654-L715)): `md5`, `sha1`, `sha256`, `hmac_md5`, `hmac_sha1`, `hmac_sha256` | 1 MiB a call ([pluginhost.h](../../src/v5plugin/pluginhost.h#L38)) | ~15-20 us a short string, ~120 ms a MiB (estimated from this page's 7.25 us per compression: same block code, same `-Os`) | keep in-tree, fix its padding |
| [v5sha.c](../../src/v5sha/v5sha.c#L1-L36) | SHA-256 through AF_ALG | `v5slot`, `v5update` (~300 MB an apply) | - | 32 MiB in 0.29 s ([ADR-0025](../adr/0025-update-chain.md#L219-L220)) | already right |
| [pluginbroker.c](../../src/v5uplink/pluginbroker.c#L1756) | `X509_digest(cert, EVP_sha256())` | the TLS certificate pin for a plugin | one certificate | OpenSSL | already right |
| [S15netid](../../rootfs/etc/rc.d/S15netid#L65) | busybox `sha256sum` | the LAN MAC derivation, once a boot | ~40 bytes | microseconds | fine |
| [v5update](../../rootfs/usr/sbin/v5update#L96-L116), [v5slot](../../rootfs/usr/sbin/v5slot#L107) | `v5sha256`, busybox only as the fallback | slot write, update | 300 MB | the fast path is the one that runs | fine - "slower, never failed" is deliberate |

**Why `v5hash.c` is not simply "cred.c again".** It exists for one process: the
plugin host is the sandboxed one
([ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md#L73-L82)), in an
empty network namespace under a seccomp allow-list whose only socket is the
channel to the runner
([pluginseccomp.c](../../src/v5uplink/pluginseccomp.c#L80)), so AF_ALG is
unreachable there - and the binary links no crypto library
([build_net.sh](../../tools/build/build_net.sh#L62-L68)). It is also not on a
system path: the image ships no plugin at all (they arrive under
`/data/v5/plugins`, [ADR-0054](../adr/0054-uplink-plugin-is-a-script-on-a-link.md#L66-L68)),
the cap is 1 MiB, and a plugin's typical input is a challenge string.

**It shares both defects with cred.c**: the scalar block function
([v5hash.c](../../src/common/lg_hash.c#L148-L193)) and the byte-at-a-time
finaliser ([v5hash.c](../../src/common/lg_hash.c#L297-L335)). The first is the
same trade-off as before, but the answer is different: linking OpenSSL into the
sandbox would put a large library and its attack surface inside the process that
is meant to hold nothing, to speed up a path no shipped plugin uses. The second
is a plain defect with no trade-off, and the published vectors in
[test_v5hash.c](../../tests/unit/c/test_v5hash.c) hold it either way.

## Conclusion

| segment | today | after both steps |
|---|---|---|
| `POST /api/v1/session`: PBKDF2, 100k iterations | 1.45 s | ~0.15-0.25 s (to confirm) |
| the stale poll's 401 and the dropped `refresh(true)` | 0-1.0 s | 0 |
| `GET /api/v1/snapshot` and the mount | ~0.03 s | ~0.03 s |
| **sign-in to dashboard** | **1.45-2.45 s** | **~0.2-0.3 s** |

The credential is not the problem and must not be weakened: 100000 iterations of
PBKDF2-HMAC-SHA256 is the work factor ADR-0027 chose, and the same count done by
the library the image already ships costs a fraction of a second. The audit in
section 5 finds one more in-tree implementation - the plugin host's - which is
bounded at 1 MiB a call and is not on this path.

## Fix plan

Two layers. Steps 1 and 1b are server-side (the sign-in KDF, then the plugin
host's hasher); step 2 is the client. None of them touches the record format, the
iteration count or the throttle.

### Step 1 - server: the KDF comes from the library the image already links

- Replace the body of [v5cred_hash_pw](../../src/v5webd/cred.c#L200-L233) with
  `PKCS5_PBKDF2_HMAC(pw, (int)len, salt, (int)salt_len, (int)iterations,
  EVP_sha256(), out, V5CRED_HASH_BYTES)`. If it does not return 1, zero the
  output and return: a KDF failure must fail closed (the constant-time compare
  then rejects), never produce a hash that matches.
- Delete the now-dead in-tree crypto: `sha_block`, `sha_init`, `sha_update`,
  `sha_final`, `hmac_key`, `hmac_run`, and the exported `v5cred_sha256` with its
  declaration ([cred.h:70](../../src/v5webd/cred.h#L70)). Its only callers are
  the deleted code and the SHA-256 known-answer tests
  ([test_cred.c:36-48](../../tests/unit/c/test_cred.c#L36-L48)); the PBKDF2
  vectors that pin the chain stay
  ([test_cred.c:86-96](../../tests/unit/c/test_cred.c#L86-L96)).
- `#include <openssl/evp.h>` in `cred.c`. The device build already links
  `-lssl -lcrypto`; the host builds that compile `cred.c` need `-lcrypto` on two
  lines of [run_webd_tests.sh:29-34](../../tests/unit/c/run_webd_tests.sh#L29-L34).
  The TLS unit ([lines 36-40](../../tests/unit/c/run_webd_tests.sh#L36-L40)) and
  the socket suite's `WebdBuild`
  ([_c_suite.py:80-82](../../tests/unit/_c_suite.py#L80-L82)) already require the
  host crypto stack, so this adds no new venue requirement - only says it out
  loud in the script comment.
- Unchanged, deliberately: `V5CRED_ALGO`, `V5CRED_ITERS 100000`, the 16-byte
  salt, the 32-byte hash, the JSON record. Every `gui.passwd` in the field keeps
  verifying unchanged - no rewrite, no migration, and a 20k record still
  verifies at its own count.

### Step 1b - the plugin host's hashes: fix the padding, leave the library out

- `v5hash_final` ([v5hash.c](../../src/common/lg_hash.c#L297-L335)) pads one byte
  at a time, exactly as `cred.c` did: append `0x80`, then absorb the zeros up to
  the 56-byte boundary **in one call** (the boundary moves to 120 when the message
  ends past 56, and the block is compressed on the way), then the 8-byte length.
  No API change, no dependency, and the vectors in
  [test_v5hash.c](../../tests/unit/c/test_v5hash.c) hold it.
- Do **not** link OpenSSL into `v5plugin` this round: it buys speed on a path no
  shipped plugin uses and widens the sandbox. If a plugin ever needs to hash
  megabytes, the request belongs on the broker side (which already links OpenSSL
  and speaks for the plugin), not in the sandbox.
- The three algorithms and the HMAC API stay as they are; only the padding loop
  changes.

### Step 2 - client: one refresh, and no poll while signed out

- Gate the poll on a session: in the interval, return unless `snap` is set
  (`if (!snap || busy || needChange || document.hidden) return;`). The poll
  exists to keep a signed-in page fresh; on the login form it is a 401 a second,
  and it is what makes step 1's gain disappear.
- Never drop a forced refresh: if `busy`, remember `pendingForce = true` and run
  it once in the `finally` (or await the in-flight promise). The forced call is
  the one that hides the login form, so it must land.
- Make a 401 only mean "signed out" when the request started with a session:
  capture an auth epoch (or `snap !== null`) at request start and ignore a 401
  from a request issued while signed out. That closes the flash even if the
  ordering changes again, and it is the part that stops a stale answer from
  clearing a live session.

### Step 3 - prove it

- **Rung 1, `make check`**: `test_cred`'s PBKDF2 vectors now pin the deployed
  OpenSSL path; the socket suite
  ([webd_http_test.py:195-209](../../tests/unit/webd_http_test.py#L195-L209))
  writes records with Python's `hashlib` and the daemon verifies them, so the
  format and the algorithm are checked end to end. No test asserts a wall-clock
  number ([test-discipline](../reference/test-discipline.md)); the time is a
  rung-3 measurement, not a loop assertion.
- **Rung 3, the update chain** ([deploy.py](../../tools/devkit/deploy.py)), then
  the same command the evidence README used (`wget --post-data`, wrong password,
  full KDF): expect <=0.3 s. Then sign in from a browser and confirm: no login
  form flash, no 401 in the console while the form is up, dashboard inside
  ~0.3 s.
- **Acceptance**: server KDF <=0.3 s; sign-in to dashboard <=0.5 s; the existing
  record verifies unchanged; a wrong password still 401s and increments
  `web.auth_failures`; `must_change=1` still forces the change form first.

### Docs that move with the fix (same PR)

- [ADR-0027](../archive/adr/0027-gui-password.md) decision 1 says the KDF is in-tree
  "because the image pins no crypto library". That stopped being true when
  ADR-0028 put OpenSSL in `v5webd`; add an amendment note in the same shape as
  the 2026-11-21 one
  ([ADR-0027:84-89](../archive/adr/0027-gui-password.md#L84-L89)): the KDF now comes from
  the pinned library, the record and the count do not change, the in-tree
  primitive is retired, and the known-answer tests pin the deployed path.
- [gui-plane.md section 3](../reference/gui-plane.md#L151-L160) owns the cost
  table and the DoS arithmetic: the new figure, and the CPU budget the throttle
  now spends.
- [cred.h:31-35](../../src/v5webd/cred.h#L31-L35): the "1.47 s" comment.
- [CHANGELOG.md](../../CHANGELOG.md) under `[Unreleased]`: a sign-in the operator
  can feel is a user-noticeable change, and the repo's rule is one entry for it.

### Rejected alternatives

| alternative | why not |
|---|---|
| lower the iteration count | security regression; ADR-0027 owns the count, and the speedup is what lets 100k stay (or rise) |
| `-O2`/unroll the in-tree SHA-256 | 1.3-2x at best, still no SHA-2 instructions, still hand-rolled crypto: ~1.45 s becomes ~0.7-1.0 s |
| fork a child (the ADR-0034 park) for the KDF | does not cut sign-in latency at all; it only stops the poll loop stalling. Revisit if the count rises enough that the loop stall matters |
| cache the derived key | a cache keyed by the password, or a fast hash of it, is a second credential to protect; the record must stay the only one |
| client-only fix | removes 0-1 s of 1.45-2.45 s and leaves the 1.45 s |

## Open items

1. The in-process OpenSSL figure (0.15-0.25 s) is estimated from the box's own
   `openssl speed` and `openssl kdf`; the fix's first rung-3 measurement
   confirms it.
2. Whether `v5cred_sha256` should survive as a general helper: today it has no
   caller outside `cred.c` and its test, so the fix removes it rather than
   keeping an unused primitive.
3. Capture one browser Performance trace of a sign-in to replace the derived
   phase distribution with a measured one - cheap, the page already exposes an
   instrument() hook through `?selftest`
   ([app.js:508-514](../../rootfs/usr/share/v5web/app.js#L508-L514)).
4. Whether to raise the count now that it is ~7x cheaper: an ADR-0027 decision,
   deliberately not folded into a latency fix.
5. `v5hash`'s block function stays scalar: measure a plugin's real hashing volume
   before considering anything more (today there is no shipped plugin, and the cap
   is 1 MiB).

## Outcome (2026-12-06, `5.0.0-alpha.45.dev.7`)

Step 2 shipped alone, on `fix/gui-login-refresh` (`79a3204`), into slot B. The
poll now runs only with a session - one `GET /api/v1/snapshot` in a 7 s window
on the login form, where it used to be one a second - and on a host fixture the
forced refresh after a sign-in lands 3 ms after the login response instead of on
the next tick; a poll's 401 still signs the page out. The KDF is unchanged at
1.45 s: step 1 (the OpenSSL KDF) is the next round's work. Evidence:
(local workstation capture).

## Outcome (2026-12-07, `5.0.0-alpha.46.dev.1`)

Steps 1 and 1b shipped on `fix/crypto-kdf-and-wheel-gate` (`032ab14`), into slot
B via the update chain (`deploy.py` -> `v5.update.v2`, committed, floor
`5.0.0-alpha.46.dev.1`). `v5cred_hash_pw` now delegates to OpenSSL 3.5.9
`PKCS5_PBKDF2_HMAC` (`EVP_sha256()`), `cred.c`'s scalar SHA-256/HMAC is
deleted, `web_core.c` uses `CRYPTO_memcmp` and `RAND_bytes`, and
`v5hash_final` pads whole blocks instead of byte-by-byte. Measured on the box
with the same wrong-password `wget` probe against `/api/v1/session`: **0.68 s**
on the first cold call after boot and **0.26 s** across all 4 subsequent warm
attempts (5.6x faster than `1.45 s`), with `web.auth_failures` incrementing and
the 429 throttle firing on the 6th attempt in `0.00 s`. Evidence:
(local workstation capture).

