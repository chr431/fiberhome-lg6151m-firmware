# The OpenWrt compatibility plane builds from the fork-pinned commits

> **Answer:** the four components the plane needs - libubox, libubus, libuci
> and their json-c dependency - build cleanly for aarch64 musl from the exact
> commits the pinned `openwrt-mt6990` fork packages, and the staged `ubusd` +
> `ubus` pair speaks the bus protocol under qemu-user. Ten payload files,
> 2,098,640 bytes (the manifest is tracked source, not a build output). The
> plane shipped in `5.0.0-alpha.29` on 2026-11-18: 28/28 health rows
> ok on the device, `ubus` runs against the supervised daemon, and a stop
> recovers through the row's own verb in 7 s
> ([ADR-0024](../archive/adr/0024-openwrt-package-source.md), rows 73/74 `done`).

## Question

[ADR-0024](../archive/adr/0024-openwrt-package-source.md) decided that OpenWrt is a
package and library source, not the base, and that a compatibility plane
(dynamic musl runtime + libubox/libubus/libuci + a supervised `ubusd`) makes
OpenWrt applications runnable. The first question is a build question: can
the plane be produced reproducibly from pinned sources, with the same musl
toolchain the rest of the tree uses, without adopting OpenWrt's buildroot?

## Method

- Pins come from the fork tree, not from memory: `package/libs/libubox`,
  `package/system/ubus`, `package/system/uci` carry `PKG_SOURCE_VERSION`,
  and `package/libs/libjson-c` carries `PKG_VERSION`/`PKG_HASH`. The build
  script asserts the fork tree agrees with its constants before compiling;
  the tarballs are re-hashed against [sources.lock](../../sources.lock).
- Sources are the codeload archives of those exact GitHub commits
  (`openwrt/libubox`, `openwrt/ubus`, `openwrt/uci`) and json-c 0.18
  `-nodoc` from the URL the fork's package uses. The `-nodoc` tarball
  carries no `configure`, so json-c is built with its CMakeLists.
- The tool is [openwrt_plane_build.sh](../../tools/build/openwrt_plane_build.sh);
  its host-side contract is
  [test_openwrt_plane_build.py](../../tests/unit/test_openwrt_plane_build.py).
- Host: WSL2 Ubuntu 24.04, `aarch64-linux-musl-cross` GCC 11.2.1, cmake
  3.28.3, at `/root/plane-src` + `/root/plane-build`.

## Result

Pins, as asserted against the fork and recorded in sources.lock:

| component | commit / version | tarball SHA-256 |
|---|---|---|
| libubox | `1fe93d2fefb213ec987763e7e94ce5eaa757bfc3` | `27d830da...8976b` |
| ubus | `24864e7840b3a02a9ef76284a373f6b2f00b8a9b` | `227ea7f9...4120c` |
| uci | `66127cd76c5d0bd46d5a90302cc6110f53a4e2f8` | `3c29f63e...0abe` |
| json-c | 0.18 (`-nodoc`) | `602cdefc...c160` |

Artifacts staged (regular files; hashes in
(local workstation capture)):

| path | bytes | role |
|---|---:|---|
| `lib/libc.so` | 937,808 | musl runtime, staged from the pinned cross toolchain |
| `lib/ld-musl-aarch64.so.1` | symlink -> `libc.so` | the `PT_INTERP` every plane binary asks for |
| `usr/lib/libubox.so` | 380,960 | core library |
| `usr/lib/libblobmsg_json.so` | 88,544 | blobmsg JSON (libubus needs it) |
| `usr/lib/libjson_script.so` | 98,432 | libubox's JSON script |
| `usr/lib/libjson-c.so.5.4.0` (+`.so.5`, `.so` links) | 93,360 | libubox dependency |
| `usr/lib/libubus.so` | 213,680 | bus client library |
| `usr/lib/libuci.so` | 213,320 | config library |
| `usr/sbin/ubusd` | 35,400 | bus daemon |
| `usr/bin/ubus` | 18,560 | bus CLI (diagnostics) |
| `usr/bin/uci` | 18,576 | config CLI |
| **total** | **2,098,640** | 10 regular files (payload; `SHA256SUMS` itself is not counted) |

The manifest is not in this tree: it is tracked source at
`rootfs/etc/v5/services/ubusd.svc`, and its `service.ubusd` row is in
`configs/health/checks.tsv`, so an `--overlay-root` of the staged tree ships
only the binaries.

Three findings worth keeping:

1. **This libubox pin requires json-c.** Its CMakeLists carries
   `PKG_SEARCH_MODULE(JSONC json-c REQUIRED)`; the plane therefore pins and
   builds json-c 0.18, because the pinned fork package says so, not by our
   choice. A host json-c cannot leak in: `PKG_CONFIG_LIBDIR` points at the
   cross prefix only, so pkg-config fails closed instead of resolving host
   libraries.
2. **The toolchain's `ld-musl-aarch64.so.1` is an absolute symlink** to
   `/lib/libc.so`; `cp` dereferences it into a target that does not exist on
   the host. The script stages the real `libc.so` and recreates the link
   relative (`ld-musl-aarch64.so.1 -> libc.so`), so the staged tree resolves
   in the image where `/lib/libc.so` is the shipped file.
3. **ubusd creates the directory of its compile-time default even when `-s`
   names another path.** `mkdir_sockdir()` reads `UBUS_UNIX_SOCKET`
   (`/var/run/ubus/ubus.sock`) and `mkdir`s its parent; this image has no
   `/var` and its rootfs is read-only, so the daemon returned -1 (255) with
   no message. The build patches the CMakeLists default to
   `/run/v5/ubus.sock`, the directory v5super creates before any unit starts,
   and the manifest's `-s` names the same path. The first device image
   (dev.1) failed exactly here; qemu-user could not catch it, because the
   host's own `/var/run` satisfies the `mkdir`.

## Functional proof (host, emulated)

`qemu-aarch64-static -L <stage>` runs the staged binaries against the staged
runtime (the same sysroot the image will carry):

```text
$ qemu-aarch64-static -L . ./usr/sbin/ubusd -s /tmp/ubus-test.sock &
$ qemu-aarch64-static -L . ./usr/bin/ubus -s /tmp/ubus-test.sock list
rc=0
$ qemu-aarch64-static -L . ./usr/bin/ubus -s /tmp/ubus-test.sock call system board
Command failed: Not found
rc=4
$ timeout 2 qemu-aarch64-static -L . ./usr/bin/ubus -s /tmp/ubus-test.sock monitor
rc=124   (killed by the timeout, as intended)
```

`list` on an empty bus answers 0 objects, a call to a missing object answers
the protocol's `Not found` (rc 4), and `monitor` stays connected until the
timeout - the connect/subscribe/request paths of ubusd all work. A dynamic
hello-world built with the same toolchain prints through the staged runtime,
which rules out "it only worked because of a host library".

## Reproducibility

Two clean builds (separate OUT, fresh extract and cmake trees) produced the
same `SHA256SUMS`: all 10 payload files bit-identical. The manifest is
tracked source and not part of the build. The toolchain is pinned
([toolchain.lock](../../toolchain.lock)), the sources are pinned, and no
build timestamp reaches an artifact.

## Application acceptance (row 74, host half)

`tests/unit/c/run_plane_app_tests.sh` builds an OpenWrt-style application
against the plane (libubox uloop + libubus object registration,
[test_plane_app.c](../../tests/unit/c/test_plane_app.c)), starts a real
`ubusd`, publishes `plane.test`, and calls it with the `ubus` CLI:

```text
plane_app: published plane.test
PLANE_APP_OK: plane.test answered {"answer":"pong"}
```

Three consecutive runs answered; the Python wrapper
([test_plane_app.py](../../tests/unit/test_plane_app.py)) drives it through
WSL and skips when the venue is absent. Two venue facts came out and are
encoded in the runner:

1. The application must be compiled with `-std=gnu11`; musl hides `struct
   sigaction` under strict `-std=c11` and libubox's `uloop.h` uses it.
   OpenWrt builds with gnu99, so this is the convention the plane expects.
2. The ubus socket must live on a Linux filesystem: WSL2's DrvFS
   (`/mnt/...`) answers `usock: Not supported` for `AF_UNIX`, so the
   harness creates the socket under `/tmp`.

Under qemu-user the uloop timeout returns early (the whole harness runs in
~0.6 s against the app's 3 s bound), so the publish/reply path is proved;
the loop duration is not a measurement.

## Device result (2026-11-18)

`5.0.0-alpha.29.dev.2` (16,076,800 B, sha256 `182796c7...`, built from
`3300ced`) booted from p26 with the plane as the default:

- 28/28 health rows `ok` after the dwell, `service.ubusd` and `bus.snapshot`
  among them; `ubusd` is one supervised instance, exact argv
  `/usr/sbin/ubusd -s /run/v5/ubus.sock`.
- `ubus list` rc 0 with no `-s` (the compiled default socket), and
  `ubus call no.such.object ping` answers `Not found` rc 4.
- `v5ctl stop ubusd` turns the row down (SEV2, `matches=0`); the row's own
  verb restarted the daemon and the ledger shows `down->ok` after 7 s.
- `ss -lntup` shows only the pre-existing dnsmasq (53/67/547) and dropbear
  (22) listeners - ubusd is a Unix socket. Every `v5disk` class stayed
  inside its cap; `/data` free 520,458,240 B.
- Boot: `rcS: start S98v5boot` at 00:00:35, `rcS: done` at 00:00:36,
  bootctrl bytes unchanged.

The first image of the session, dev.1, failed acceptance and was not a
release: `ubusd` sat in backoff because of finding 3 (the `/var` directory
of its compile-time default). The fix is in the build, and dev.2 passed.
The next image, **dev.3** (`68ad3ad`, sha256 `8fadc378...`), is the same
content built from the default trees - manifest in
`rootfs/etc/v5/services`, row in `configs/health/checks.tsv`, no
`--health-extra` (`registry_rows: 28`, `health_extra: []`) - and it passed
the same acceptance. The release image **`5.0.0-alpha.29`** (`601d5e3`,
sha256 `733a54af...`, profile prod) is that content with the version string;
it passed the same acceptance on its own boot and is what slot A holds
([the drill record](../archive/runbooks/openwrt-plane-drill.md), evidence in
(local workstation capture) and
(local workstation capture)).

Two build defects surfaced during the same drill and are fixed in the
release builder: `--health-extra` read the registry's comment line as its
header, and `overlay_tree` wrote an overlay file through a base-image
symlink (the base's `libc.so -> ld-musl` swallowed the plane's real libc;
the image now carries a 937,808-byte `lib/libc.so`).

## What this does not prove

- **Not a performance or stability measurement.** qemu-user is a functional
  check; the device run is one attended session, not a soak.
- **No third-party OpenWrt application is admitted yet.** The on-device
  application proof is the `ubus` CLI built from the pinned ubus package;
  `plane.test` remains a host test because the test app is not shipped.
  Admitting a real application is roadmap P6.13.
- **The supervisor's restart is the recovery path.** The row deliberately
  does not claim a hot reload; a restart is what the verb does.

## Wiring (now the default)

The manifest and its row are tracked source, so the image carries the plane
whenever the three trees are passed as overlays:

```sh
python3 tools/build/rootfs_release.py --base-image <base.squashfs> \
  --overlay-root _local/build/plane \
  --overlay-root _local/build/ca \
  --overlay-root _local/build/iproute2 \
  --squashfs out/v5-rootfs.squashfs --report out/v5-rootfs.json
```

- `--overlay-root` copies image-internal symlinks (relative links must stay
  inside the tree; absolute links must name a path the image provides), and
  replaces a base-image symlink instead of writing through it - the plane's
  `ld-musl -> libc.so`, the ca bundle's `cert.pem -> /etc/ssl/certs/...` and
  iproute2's `rtstat -> lnstat` are all of the accepted kind.
- The builder still runs `healthcheck.py`'s own parser and `check()` over
  the assembled tree on every build: a shipped manifest without its row, or
  a row without its manifest, fails before anything is packed.
- `--health-extra` remains available for an overlay that brings a manifest
  the repository table does not carry; the plane no longer needs it. The
  `service.ubusd` row lives in `configs/health/checks.tsv` and the manifest
  in `rootfs/etc/v5/services/ubusd.svc`; the staged copies are retired.

## Evidence

- (local workstation capture) - every staged file.
- (local workstation capture) - pre-state, both flash
  logs, the health snapshots, the stop/restart ledger and `acceptance.md`.
- Build logs: re-run
  `OUT=<dir> bash tools/build/openwrt_plane_build.sh` inside WSL (the script
  prints `OPENWRT_PLANE_OK` with the pins and total bytes).
- Release-builder contract: `tests/unit/test_rootfs_release.py`
  (`OverlayTreeLinksTest`, `HealthExtraTest`, `ImageRegistryGateTest`).
