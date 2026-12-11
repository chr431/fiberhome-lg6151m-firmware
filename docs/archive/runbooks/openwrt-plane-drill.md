# OpenWrt plane drill: a flagged dev image on the device
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/runbooks/openwrt-plane-drill.md`; see [what `docs/archive/` means](../README.md).

## Scope

The device run of the [ADR-0024](../adr/0024-openwrt-package-source.md)
compatibility plane: build a **dev** image with the plane, the ca bundle and
iproute2 staged (`--overlay-root`), flash it, and accept the plane. The
manifest (`rootfs/etc/v5/services/ubusd.svc`) and its health row
(`configs/health/checks.tsv`) are tracked source, so the plane is part of any
image built with the three trees; this runbook is how a change to the plane is
accepted on the box. The build-side contract and the host results are in
[the plane investigation](../../investigations/openwrt-plane-host-build.md);
the first pass is recorded under **Result** below.

## Preconditions

- The device lock ([device_lock.py](../../../tools/devkit/device_lock.py)); a
  hard reboot or a power cycle needs the operator's notice per AGENTS.md
  section 6, and the cycle itself is a command (power-cycle).
  A soft reboot is all a flash needs ([access.md](../../access.md) section 9).
- The three staged trees exist (WSL, 2026-11-18 recipe):
  `OUT=_local/build/plane bash tools/build/openwrt_plane_build.sh`,
  `OUT=_local/build/ca bash tools/build/ca_certificates_build.sh`,
  `OUT=_local/build/iproute2 bash tools/build/iproute2_build.sh`.
- The base rootfs image is the previous release, and a copy of it plus a
  rollback copy sit in `/data` (ADR-0017 pins them). At the first pass the
  base was `rootfs-5.0.0-alpha.28.squashfs` and the rollback was
  `/data/v5/update/rootfs-5.0.0-alpha.28.sq`.
- Pre-state recorded: `p25`/`p26`/`p39` hashes, the ten bootctrl bytes,
  `v5ctl status` and `v5ctl health --json` from the running image.
- No release tag and no `VERSIONS.tsv` row: the image is
  `5.0.0-alpha.29.dev.N`, identified by the commit it was built from
  ([versioning rule](../../../AGENTS.md) section 5).

## Procedure

1. **Build** (host, from the commit under test):

   ```sh
   python3 tools/build/rootfs_release.py --base-image <previous-release.squashfs> \
     --overlay-root _local/build/plane \
     --overlay-root _local/build/ca \
     --overlay-root _local/build/iproute2 \
     --version 5.0.0-alpha.29.dev.N --git-sha "$(git rev-parse --short HEAD)" \
     --profile dev \
     --squashfs out/release/plane-dev.squashfs --report out/release/plane-dev.json
   ```

   Accept the build only if the report's `gate.pass` is true and the image's
   `build.json` says `registry_rows: 28` with `health_extra: []` (the row is
   the repository's, not injected). The builder runs healthcheck's own rules
   over the assembled tree, so a manifest without its row - or a row without
   its manifest - cannot produce an image.

2. **Inspect the artifact** before it touches the device:

   ```sh
   unsquashfs -l out/release/plane-dev.squashfs | grep -E \
     'usr/sbin/ubusd|usr/lib/libubus|lib/ld-musl|ca-certificates.crt|sbin/ip|etc/v5/services/ubusd.svc'
   ```

   Expect the 10 plane payload files (the manifest comes from `rootfs/`),
   `ubusd.svc` under `etc/v5/services`, the ca bundle plus `cert.pem`, and
   the iproute2 toolkit. Check that `lib/libc.so` is a regular file, not a
   link cycle with `ld-musl-aarch64.so.1`.

3. **Transport** with [devput](../../../tools/devkit/devput.py) to
   `/data/v5/update/rootfs-5.0.0-alpha.29.dev.N.sq`; the sha256 must match on
   both ends. The device-side listener is `nc -l -p 80` started over the
   console; retry the kick if the connect is refused, the console can swallow
   a long command.

4. **Flash** with the [access.md](../../access.md) section 9 recipe
   ([lk_flash.py](../../../tools/devkit/lk_flash.py) with the trap armed). Keep
   the lock held and the serial raw log on.

5. **Boot acceptance** (SSH; the serial raw log carries the boot markers):

   - `S98v5boot` cleared `TRY_A` only after `rcS` completed (boot.log line:
     `rcS: start S98v5boot`, then `rcS: done`).
   - `v5ctl health --json`: `overall: ok` after the dwell, 28 rows,
     `service.ubusd` `ok` and `bus.snapshot` `ok`.
   - `v5ctl status`: the service table lists `ubusd` running, one instance,
     no restarts.
   - `ps` / exact argv: `/usr/sbin/ubusd -s /run/v5/ubus.sock`, and
     `/run/v5/ubus.sock` exists.
   - `ubus list` rc 0 with no `-s` (the compiled default);
     `ubus call no.such.object ping` prints `Not found` and exits 4.
   - **Stop/restart drill:** `v5ctl stop ubusd` -> after one cadence
     `service.ubusd` reads `down` (SEV2, `matches=0`); the row's own verb
     `restart:ubusd` restarts the daemon and the ledger shows `down->ok`
     inside the 10 s backoff cap. `v5ctl status` shows the daemon running
     again; `v5ctl start ubusd` returns OK if the verb has already done it.
   - **Port surface (row 64):** `ss -lntup` shows no new TCP/UDP listeners
     (ubusd is a Unix socket); the input allowlist is unchanged.
   - `/data` budget: `v5disk status` inside the caps (the image adds ~5.4 MB
     to the read-only rootfs, nothing to `/data`; the two images of the first
     pass were each 16,076,800 B).

6. **Rollback** (any abort): restore the previous `p26` image from `/data`
   with the same section 9 recipe, then re-run the four-fold gate and
   compare `p39`'s hash with the pre-state. Nothing else is cleared.

## Abort conditions

- The four-fold gate fails at build (rcS anchor, `toor`, `S98` link,
  `S99zmtk_boot_done` present) - do not flash.
- SSH is not up 120 s after the boot markers, or `overall` is red for any
  reason other than `service.ubusd` - roll back.
- `ubusd` crash-loops (health flapping at the 10 s backoff cap) - roll back
  and file the defect with the health ledger and the supervisor's unit log.
- Any `p39` hash change stops all writing; recover per
  [recovery.md](../../runbooks/recovery.md).

## Result (2026-11-18)

The first pass took two images, both `16,076,800 B`, and a third confirmed
the defaultization:

1. `5.0.0-alpha.29.dev.1` (git `c8b3768`, sha256 `a15aafa7...`) booted
   26 ok / 1 down / 1 unknown: `ubusd` was in backoff. The daemon exits 255
   when the directory of its compile-time socket default (`/var/run/ubus`)
   cannot be created - this image has no `/var` and a read-only rootfs. It
   was not a release.
2. `5.0.0-alpha.29.dev.2` (git `3300ced`, sha256 `182796c7...`) patches
   `UBUS_UNIX_SOCKET` to `/run/v5/ubus.sock` in the plane build and passed:
   28/28 rows ok, exact argv, `ubus` rc 0 / `Not found` rc 4, stop ->
   `down` -> verb -> `ok` in 7 s, no new listeners, disk inside the caps.
3. `5.0.0-alpha.29.dev.3` (git `68ad3ad`, sha256 `8fadc378...`) is the same
   content built after the manifest and row moved into the default trees:
   no `--health-extra`, `registry_rows: 28`, `health_extra: []`, and the
   same acceptance passed (28/28 after the dwell, stop/restart 7 s,
   `/sbin/ip`/`ss`/`tc` report 6.18.0).
4. `5.0.0-alpha.29` (git `601d5e3`, sha256 `733a54af...`, profile prod) is
   that content with the release version string; it passed the same
   acceptance on its own boot and is what slot A holds. The alpha.28
   rollback image was restored to `/data/v5/update/` and pinned before the
   tag.

The drill also found two release-builder defects, fixed before dev.2:
`--health-extra` read the registry's comment line as its header, and an
overlay file was written through a base-image symlink (the base's
`libc.so -> ld-musl` swallowed the real libc). Checklist rows 73/74 moved to
`done`, and the manifest/row moved into the default trees in the same change.

## Evidence

(local workstation capture): `pre-state.txt`, the flash
logs, `health-dev2*.json`, `stop-restart2.txt`, and `acceptance.md` with the
full transcript. Only on that evidence did rows 73/74 move and the default
trees change.
