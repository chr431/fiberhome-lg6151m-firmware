# The first application through ADR-0024's five rules: urngd

> [ADR-0024](../archive/adr/0024-openwrt-package-source.md) admitted OpenWrt as a
> package and library *source*. `alpha.29` shipped the plane - the musl
> runtime, libubox/libubus/libuci and a supervised `ubusd` - which proves the
> libraries. It did not prove the **admission path**: that a program can enter
> the image from that tree, be started by our supervisor, be judged by our
> health plane, write nothing it should not, and open nothing it should not.
> urngd is the first program to go through that door, and this page is its
> acceptance record.

## 1. Why urngd

| candidate class | why not |
|---|---|
| netifd, odhcpd, relayd, umdns | network writers or listeners - ADR-0007 makes `v5netd` the only writer, and a new listener changes the port surface (row 64) |
| procd, rpcd, uhttpd, LuCI | excluded by ADR-0024 sections 3 and 4, or owned by the GUI decision (rows 66-68) |
| dnsmasq, hostapd, nftables, iproute2 | already standard components (P6.11); they do not test the *application* door |
| a CLI (`jsonfilter`, `usign`, `ucert`) | vacuously satisfies three of the five rules (no service, no /data, no socket), so it would prove very little |
| **urngd** | a daemon that links **libubox** (the plane's own library), opens **no socket**, writes **nothing**, has upstream's procd script to *not* use, and is genuinely useful: it feeds timing-jitter entropy into the kernel pool, which matters at early boot for host keys and TLS |

## 2. The five rules, one by one

| rule (ADR-0024 section 5) | how urngd satisfies it | evidence |
|---|---|---|
| (a) source-built from a pin in `sources.lock` | `urngd-2025.10.03`: commit `f17e33d9...` and tarball `7ca9e2e7...` **are the fork's own** `PKG_SOURCE_VERSION`/`PKG_MIRROR_HASH`, and the build refuses a fork tree that disagrees | [sources.lock](../../sources.lock), [openwrt_app_build.sh](../../tools/build/openwrt_app_build.sh) |
| (b) started by a `.svc` manifest or `rc.d`, never a procd assumption | [urngd.svc](../../rootfs/etc/v5/services/urngd.svc) - the image ships no procd and no `/etc/init.d/urngd`, and the upstream procd script was not copied | `tests/unit/test_openwrt_app_build.py` asserts the manifest keys and that no procd path is named |
| (c) judged by the health plane | the `service.urngd` process row: `proc:urngd`, cadence 5 s, SEV2, verb `restart:urngd` | [checks.tsv](../../configs/health/checks.tsv); `healthcheck.py` joins manifest to row |
| (d) inside the `/data` budget if it writes | it writes nothing: entropy goes to the kernel pool through `/dev/urandom`, no state file, no database | the device leg below records `/proc/<pid>/fd` and the `/data` tree before and after |
| (e) inside the port surface and the input allowlist | it opens no socket at all | [port-surface.md](../reference/port-surface.md) (row 64's audit) and the device leg's `ss -lntup` before/after |

## 3. What the build asserts, and what it produced

`OUT=<dir> bash tools/build/openwrt_app_build.sh` runs on WSL/Linux with the
pinned musl cross toolchain and a plane prefix from
[openwrt_plane_build.sh](../../tools/build/openwrt_plane_build.sh). Before it
compiles it asserts the fork's `PKG_SOURCE_VERSION` and `PKG_MIRROR_HASH`, then
re-checks the tarball's SHA-256; the tarball is OpenWrt's **source mirror**, not
a git archive, because the build needs the `3rdparty/jitterentropy-rngd`
submodule content that a codeload tarball does not carry (measured: the
codeload tar.gz unzips to an empty submodule directory).

Measured on the host, 2026-11-18:

```
$ file _local/build/app/usr/sbin/urngd
ELF 64-bit LSB pie executable, ARM aarch64, dynamically linked,
  interpreter /lib/ld-musl-aarch64.so.1, stripped
$ readelf -d .../urngd | grep NEEDED
  Shared library: [libubox.so]
  Shared library: [libc.so]
$ du -b .../urngd
22456
```

That is the plane doing its job: a program from the OpenWrt tree, built from
one toolchain generation, asking for the plane's loader and the plane's
library - and nothing else.

## 4. The BusyBox `ip` question (decided here, as the roadmap suspended it)

The roadmap left one small decision hanging on P6.13: whether to remove
BusyBox's `ip` applet now that the image ships iproute2 6.18.0. Measured on
`alpha.29` (read-only):

```
$ ls -l /sbin/ip /bin/ip
-rwxr-xr-x 1 root root 757208 /sbin/ip             <- iproute2-6.18.0
lrwxrwxrwx 1 root root      7 /bin/ip -> busybox   <- the applet
$ /bin/busybox --list | grep -x ip
ip
```

So the image carried **two `ip`s on two paths**, and `CONFIG_FEATURE_PREFER_APPLETS=y`
(with `CONFIG_FEATURE_SH_STANDALONE=y`) made every `ash` script - including
[v5modem-up.sh](../../src/lg6151m-modem/lg6151m-modem-up.sh), which sets the bearer's
addresses and routes - run the *applet* while `/sbin/ip` was the real toolkit.
That is the "two implementations, one fact" hazard this repository bans, and it
is invisible from a diff: nothing in a script says which `ip` it got.

**Decision: the applet goes.** `# CONFIG_IP is not set` in
[full.fragment](../../configs/busybox/full.fragment), so `ip` has exactly one
owner (iproute2) and `busybox --list` no longer answers `ip`. The one-word
legacy spellings (`iplink`, `ipaddr`, `iproute`, `iprule`, `iptunnel`,
`ipneigh`) are separate Kconfig symbols and stay: measured 2026-11-18, a grep
for all six over `rootfs/` and `tools/` finds no caller, and iproute2 ships no
binary of those names, so they cannot shadow the toolkit the way `ip` did.
They are conveniences, not a second `ip`. Removing `ip` is still a behaviour
change inside scripts, so it is stated as one: `ip addr`, `ip link` and
`ip route` in an `ash` script now reach iproute2's implementation instead of
BusyBox's.

Consequences, decided rather than discovered:

- **A stale link cannot survive.** The base image is the previous release, and
  an overlay adds files instead of deleting them: replacing `bin/busybox` would
  have left `/bin/ip -> busybox` pointing at a binary that no longer answers
  it. `rootfs_release.py` gained `--busybox` + `--applet-list`: it installs the
  new binary and its links (`rootfs.install_busybox`, the same code the P1 tree
  builder uses) and then removes every `busybox` link whose name is not in the
  new applet list, reporting what it removed.
- **"Full applet set" now has one recorded exception.** Row 10 and R2 say the
  BusyBox is the full applet set; it is 417 applets, and the one that is gone is
  the one something better owns. The fragment comment is the record; the
  roadmap and the matrix say the same thing in one line each, without
  restating the reason.
- **Scripts keep working.** [v5modem-up.sh](../../src/lg6151m-modem/lg6151m-modem-up.sh)
  uses `ip link set`, `ip addr replace/flush` and `ip route replace ... onlink`,
  all standard iproute2 syntax; the device leg is what proves it rather than
  this sentence.

## 5. The device leg

Run on 2026-11-18, in two images; the first found a defect the app did not
cause, and the second is what the drill certified.

**`alpha.30.dev.1`** (15,994,880 B, sha256 `50b2ce44...`, from `35d2c14`,
`registry_rows: 29`, `health_extra: []`, 417 applets with `bin/ip` removed,
`/usr/sbin/urngd` 22,456 B `aba54767...`) booted with the app working and two
rows stuck `unknown`: `bearer.path` and `time.sync`, the clock at 1970. The
cause was the state plane's fact table filling at exactly its cap - this
change's four service keys and one registry row were the last five entries -
and it is [state-table-saturation.md](state-table-saturation.md)'s subject.
What the app itself promised held on that boot: 29 rows existed,
`service.urngd` came up `ok`, `v5ctl stop urngd` turned it `down` and the
row's verb brought it back, `/bin/ip` was gone, and `ss -lntup` did not move.

**`alpha.30.dev.2`** (15,994,880 B, sha256 `a34baab8...`, from `30e366f` -
dev.1 plus the fact-table fix) carries the certified result:

| line | measured |
|---|---|
| version / commit | `5.0.0-alpha.30.dev.2` from `30e366f`, `dirty: false`, profile dev |
| health | `overall: ok`, 29/29 at 321 s uptime, `service.urngd` `ok` (`matches=1`) |
| clock | `time.sync ok`: one step via `ntp1.tencent.com`, stratum 2, offset 5 ms |
| bearer | `bearer.path ok`: `modem.bearer_rx=532` `tx=776`, counters moving |
| state table | 138 facts live of 256 - the number the gate below predicts |
| stop / restart | `v5ctl stop urngd` -> row `down` (`matches=0`) -> the row's verb -> `ok`, `budget.used=1`, pid 1913 |
| applets | 417, `/bin/ip` absent, `/sbin/ip -V` = `iproute2-6.18.0` |
| listeners | 19 sockets, dnsmasq 18 + dropbear 1 - [port-surface](../reference/port-surface.md) unchanged |
| `/data` | every class inside its cap, 502,013,952 B free |

The release built on these two (the same content, prod profile, from `7f45ffc`)
booted 29/29 at 561 s and its own numbers are
the release note (pre-beta archive)'s. The mechanics - lock,
pre-state, the flash - are
[the plane drill runbook](../archive/runbooks/openwrt-plane-drill.md)'s; only the
acceptance lines differ. Evidence:
(local workstation capture) and
(local workstation capture).

## 6. What this does not decide

- No procd, no netifd, no LuCI, no rpcd: the plane still starts everything
  through `v5super`, and `v5netd` is still the only network writer.
- The next application is not chosen here. What it should be, in one line:
  something that links libubus and publishes an object, because that is the
  part of the plane urngd does not exercise.
