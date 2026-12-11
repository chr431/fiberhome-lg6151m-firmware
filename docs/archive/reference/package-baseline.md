# P2 Package Baseline
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/package-baseline.md`; see [what `docs/archive/` means](../README.md).

**Conclusion:** alpha.7 tracks the package contract in
`packages/package-baseline.tsv`; it does not claim that every runtime
package is installed in the lab rootfs.

The source pins currently in `sources.lock` cover the lab kernel and
OpenWrt base. Toolchain components are pinned in `toolchain.lock`.
The SBOM generator consumes those two pinned sources and is deterministic
under `SOURCE_DATE_EPOCH`. nftables, dnsmasq, hostapd, iproute2 and
ca-certificates are declared `not-packaged` for alpha.7; their absence
is a release exception, not a hidden claim.

## Direction (2026-11-18, ADR-0024)

[ADR-0024](../adr/0024-openwrt-package-source.md) makes OpenWrt a decided
*source*: standard components (iproute2, ca-certificates first; later
libubox/libubus/libuci and `ubusd` for the application compatibility plane)
are built from pinned sources - the pinned `openwrt-mt6990` fork commit or
hash-verified upstream tarballs - and land in
[sources.lock](../../../sources.lock). Each gains a row in
`packages/package-baseline.tsv` with its first build, so the `not-packaged`
exceptions above are the queue, not the plan. The base system is not
replaced: no netifd, no procd, no LuCI, no vendor packages from the fork
(roadmap P6c, checklist rows 73/74).

**Delivered on 2026-11-18:** `5.0.0-alpha.29` ships libubox, libubus,
libuci, json-c and a supervised `ubusd` (row `service.ubusd`), plus the
ca-certificates bundle and the full iproute2 toolkit - the three
`not-packaged` exceptions above are retired for the current image at the
build and device level (rows 73/74 `done`). The rows in
`packages/package-baseline.tsv` carry the built status.

