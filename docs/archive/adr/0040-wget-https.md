# ADR-0040: wget's https is the OpenSSL client from the pinned tree, and it verifies
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0040-wget-https.md`; see [what `docs/archive/` means](../README.md).

Status: **accepted 2026-11-23**

## Context

Every image since P1 shipped a BusyBox that resolves a URL's port by service
name and no `/etc/services`, so `wget` died on `bad port 'http'`. That file has
been in the image since PR #143 and http works; https still fails, for a second
and unrelated reason ([wget-services](../../investigations/wget-services.md)).

The fragment sets `CONFIG_FEATURE_WGET_OPENSSL=y`
([full.fragment](../../../configs/busybox/full.fragment)), so `wget` spawns
`openssl s_client` as its TLS helper. The image has no `openssl` binary:
[openssl_build.sh](../../../tools/build/openssl_build.sh) configures the pinned
3.5.9 source with `no-apps`, on purpose, because until now the only TLS consumer
was the GUI server (ADR-0028), which links the libraries. The helper child
fails its exec and exits; the parent writes its request into the dead
socketpair and reads `ECONNRESET`. The fallback the source appears to have
(`if (fd < 0) { /* no openssl? try internal */ }`) does not run, and the
internal TLS would not validate a certificate anyway - its own note says
`TLS certificate validation not implemented`, and that note never printed.

The investigation recorded three ways out: build the CLI from the pinned
OpenSSL; drop the helper and use the internal TLS; or refuse https outright.
The internal TLS validates nothing, which makes https look present while
providing no security; a refusal is honest but leaves the box unable to fetch
a URL any operator will type. The Lead chose the CLI on 2026-11-23.

## Decision

1. **The `openssl` app is built from the same pinned source, with the same
   configure line minus `no-apps`.** No new source pin and no second crypto
   stack: one version serves the GUI and the fetch. The build installs the app
   (the `apps/openssl` target, or `make install` instead of `install_dev`
   alone), and the services stage copies it into the image at
   `/usr/sbin/openssl` - the directory every built service binary lands in,
   which is on BusyBox's default `PATH`. BusyBox's `execvp` lookup is what
   finds it.
2. **The default trust store is the bundle the image already carries.**
   [ca_certificates_build.sh](../../../tools/build/ca_certificates_build.sh)
   produces the pinned Debian `ca-certificates` tree at
   `/etc/ssl/certs/ca-certificates.crt` with `/etc/ssl/cert.pem` as its link,
   and the image ships both (checked in `rootfs-5.0.0-alpha.37.squashfs`). The
   OpenSSL configure moves `--openssldir` from `/etc/v5/ssl` - a path no file
   in the image or the tree names - to `/etc/ssl`, so the CLI's default store
   is that bundle: no `-CAfile`, no `SSL_CERT_FILE`, no second copy of the
   anchors. The libraries' compiled-in default moves with it; the GUI names
   its own certificate and key explicitly and does not read the default
   store, so nothing else changes behavior.
3. **Verification is enforced, not merely reported.** BusyBox's compiled
   helper argv already passes `-verify`, `-verify_return_error`,
   `-verify_hostname` and `-verify_ip` (the strings are in the shipped binary;
   the investigation's `qemu -strace` run shows the child never reaches the
   exec), so a chain that does not verify, or a name that does not match, must
   fail the fetch. No BusyBox patch and no wrapper are needed. The acceptance
   is a negative test as well as a positive one: a fetch from a host whose
   chain or name does not verify must fail, not silently succeed.
4. **The management plane keeps its own decision.** ADR-0039 makes the GUI
   cleartext on `br-lan` with TLS as the opt-in mode; this ADR is about an
   outbound client. A box whose GUI answers HTTP can still fetch https
   correctly, and the two decisions do not constrain each other.

## Consequences

- The image grows by the client: **7,471,304 bytes**, a stripped static-pie
  aarch64 binary (measured 2026-11-24; the ~3 MB estimate was low because a
  static musl libc and the full libcrypto/libssl are linked in). The update
  bundle carries the same bytes, and squashfs compresses them.
- One TLS stack, one version: a security fix to OpenSSL moves the GUI server
  and the fetch helper together.
- The trust anchors are the pinned Debian bundle; updating them is
  `ca_certificates_build.sh`'s job, not an operator's, and a fetch's verdict
  is only as current as that pin.
- Shipped on 2026-11-24 (`alpha.38.dev.1`): the box's `/usr/sbin/openssl`
  reports 3.5.9, `wget https://www.baidu.com/` fetches, and a local
  self-signed server fails the fetch - the helper exits 1 with
  `verify error:num=18`, while the same invocation without
  `-verify_return_error` reports the error and keeps the connection. The
  investigation's open item closed with those two readings.
- `openssl`'s config-loading subcommands (`req`, `ca`) need
  `/etc/ssl/openssl.cnf`, which the image does not ship; `s_client` does not
  read it, so the fetch is unaffected. The fix - ship the upstream
  `apps/openssl.cnf` - is the wget investigation's open item 3.
- `wget`'s internal TLS stays compiled in the BusyBox and is not reached
  while the binary exists. It is not a fallback, and no document may present
  it as one.

## Alternatives considered

- **Drop `CONFIG_FEATURE_WGET_OPENSSL` and use the internal TLS.** Rejected:
  it validates neither certificate nor hostname; it would make https look
  present while providing no security, and would need its own ADR to say so.
- **Refuse https explicitly and document http only.** Rejected now that the
  trust store is in the image and the helper already asks for verification.
  It remains the fallback if the client's size or its maintenance cost turns
  out to be unaffordable.
