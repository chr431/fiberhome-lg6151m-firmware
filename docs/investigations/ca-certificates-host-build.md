# The ca-certificates bundle builds from the Debian source the fork packages

> **Answer:** the OpenWrt `ca-bundle` shape builds from the Debian
> ca-certificates 20260601 source the pinned fork packages: 121 certificates
> in one 182,140-byte PEM bundle plus the `cert.pem` link. No toolchain
> involved. It shipped in `5.0.0-alpha.29.dev.2` with the plane (roadmap
> P6.11, [ADR-0024](../archive/adr/0024-openwrt-package-source.md)).

## Question

P6.11 asks for the standard components to be built from pinned sources so
the `not-packaged` exceptions retire one at a time. ca-certificates is the
first one without a compiler in the loop: is the source's own build
sufficient, and which of OpenWrt's two shapes fits a read-only V5 rootfs?

## Method

- Pin: the fork's `package/system/ca-certificates/Makefile` names
  `PKG_VERSION:=20260601`, the Debian pool tarball and its `PKG_HASH`. The
  script asserts those three values against the fork before use, then
  re-hashes the tarball against [sources.lock](../../sources.lock).
- Build: the source's own `make -C mozilla` (python3 `certdata2pem.py`),
  then `make install DESTDIR=...` - no cross compiler, no CMake.
- Shape: OpenWrt ships two packages. `ca-certificates` installs one file per
  certificate plus `openssl x509 -hash` symlinks; `ca-bundle` installs one
  concatenated PEM. V5 takes the bundle: a squashfs root cannot run
  `update-ca-certificates` (it rewrites `/etc/ssl/certs`), and the per-cert
  hash links exist for OpenSSL's hashed-directory lookup only. Clients point
  at the bundle (`/etc/ssl/certs/ca-certificates.crt`, and `/etc/ssl/cert.pem`
  is a symlink to it, the conventional second path).
- Tool: `ca_certificates_build.sh` (V5 host-build helper, preserved on `release/5.0`; V6 uses OpenWrt `ca-bundle`);
  contract: `test_ca_certificates_build.py` (on `release/5.0`).
- Host: WSL2 Ubuntu 24.04, python3 3.12.

## Result

```text
CA_BUNDLE_OK out=/root/ca-out certs=121 blocks=121 bytes=182140 version=20260601
```

| item | value |
|---|---|
| source | Debian pool `ca-certificates_20260601.tar.xz` |
| tarball SHA-256 | `7ab6301f...bea21` (the fork's `PKG_HASH`) |
| staged | `etc/ssl/certs/ca-certificates.crt` (182,140 B), `etc/ssl/cert.pem` -> the bundle |
| bundle SHA-256 | `9481fcd9...8bdd` |
| certificates | 121 files, 121 `BEGIN CERTIFICATE` blocks (the script fails on a mismatch) |
| not staged | `update-ca-certificates`, the per-certificate tree, the openssl hash links |

One source-level warning is expected and harmless: `certdata2pem.py` prints a
Python deprecation notice for `datetime.utcnow()`; the build's exit status is
what the script gates on.

## What this does not prove

- **Not in an image.** The bundle sits in a staging tree; the release build
  does not carry it yet.
- **No HTTPS client has used it.** The first consumer (a future `v5webd` or
  any OpenWrt application) picks its trust path at build time; the bundle
  path above is the one to point at, and that is an admission note for the
  application row (74), not a measured fact yet.
- Rotation is a rebuild: there is no runtime updater, by design on a
  read-only rootfs.

## Status (2026-11-18)

The bundle shipped in `5.0.0-alpha.29.dev.2` with the plane, which booted
28/28 health rows `ok`; the `cert.pem` link resolves inside the image (the
overlay copies image-internal links, and the base-symlink fix from the same
day does not affect it). There is no runtime updater, by design on a
read-only rootfs; rotation is a rebuild. iproute2, the other
`not-packaged` exception, shipped in the same image.

## Evidence

- (local workstation capture) - the run's output.
- Re-run: `OUT=<dir> bash tools/build/ca_certificates_build.sh` inside WSL.
