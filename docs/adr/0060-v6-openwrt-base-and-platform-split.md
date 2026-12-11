# ADR-0060: V6 OpenWrt base and platform/userspace split

Status: **accepted 2026-12-11** (following empirical live-device audit on `5.0.0-beta.1`).

> Amended by [ADR-0063](0063-generation-model-by-reference.md): the "shared
> platform layer" is lineage, not parallel maintenance; `v5.0.0` is maintained
> on `release/5.0` alone; and after the freeze there is zero automatic flow
> between the two refs.

## Context

[ADR-0024](../archive/adr/0024-openwrt-package-source.md) chose to keep V5's hand-assembled
userspace (`BusyBox init`, `v5super`, `v5netd`, `v5webd`, read-only SquashFS)
and ship an additive OpenWrt compatibility plane (`ld-musl-aarch64.so.1`,
`libubox`, `libubus`, `libuci`, `libjson-c`, and supervised `ubusd`) so OpenWrt
applications could run without adopting OpenWrt as the base.

An empirical on-device audit on `5.0.0-beta.1` (2026-12-10) verified the exact
boundary of that compatibility plane:

- **Source-built OpenWrt daemons and CLIs against the V5 plane prefix work.**
  In addition to `urngd` (already shipped), source-built `jsonfilter` and `rpcd`
  linked cleanly against V5's plane libraries and `rpcd` connected to
  `/run/v5/ubus.sock` without `-s`, registering `rc`, `session`, and `uci` on
  `ubusd` and completing `session` RPC round-trips.
- **Prebuilt upstream OpenWrt `.ipk` packages fail directly (`rc=127`).**
  Official OpenWrt 24.10.0 `aarch64_generic` binaries require
  `libgcc_s.so.1` (absent from V5) and dated library SONAMEs (such as
  `libubox.so.20240329`, `libubus.so.20250102`), whereas V5 ships unversioned
  `.so` files.
- **LuCI and community OpenWrt packages remain structurally incompatible.**
  V5 has no `procd`, `netifd`, `fw4`, `opkg`/`apk`, `/etc/init.d/*`, or writable
  `/etc/config`. Bridging LuCI onto `v5netd` / `v5nft` / `v5webd` would require
  a fragile dual-writer translation layer and still leave third-party
  `luci-app-*` packages broken.

Because community package and LuCI compatibility is a core value for custom
router firmware, V6 will adopt a native OpenWrt base while preserving V5's
hardware, kernel, recovery, and governance investments without abandoning the
existing repository.

## Decision

1. **Rename and evolve the repository as a shared-platform firmware home.**
   The public repository is renamed from `fiberhome-lg6151m-v5` to
   `fiberhome-lg6151m-firmware` (with GitHub redirects preserving existing
   links) and structured around a shared hardware/platform layer plus two
   userspace generations:
   - **`v5.0.0` (`release/5.0`, V5 Core):** shipped and maintained as the
     minimal, deterministic self-built edition and as the permanent Slot A
     recovery lifeboat.
   - **`v6.0.0` (V6 OpenWrt Edition):** developed on Slot B via symmetric A/B
     slots ([ADR-0050](0050-dual-v5-ab-slots.md)), replacing the V5 userspace
     with native OpenWrt (`procd`, `netifd`, `fw4`, `uci`, `rpcd`, `uhttpd`,
     `LuCI`, `opkg`/`apk`, SquashFS + OverlayFS).
2. **Decouple the shared platform layer from `v5state`.**
   The proven platform assets remain shared across generations:
   - Linux `6.18.44-v5` kernel, tracked patches, and DTS (`patches/kernel/`).
   - MT6990 5G modem stack (`src/libmipc`, `src/v5modemd`, `src/v5mdfs`,
     `src/v5rpcd`).
   - Hardware daemons (`src/v5fan`, `src/v5pmic`, `src/v5hwmon`, `src/v5led`,
     `src/v5keyd`) and confined uplink auth (`v5-uplink-authd`).
   - Device safety, recovery, and CI tooling (`tools/devkit/`, `tools/check/`).
   For V6, modem and hardware daemons are packaged as an OpenWrt feed and
   decoupled from `v5state`/`v5logd` via a thin backend abstraction speaking
   native `ubus` and `syslog`.
3. **Retire and pay down V5 technical debts during the V6 transition.**
   - **Retired automatically by OpenWrt base:** musl `1.2.2` to `1.2.5`
     toolchain upgrade, `hostapd` WPA3-SAE for WiFi 7 MLO, native IPv6 PD,
     `uci` + `rpcd` session/ACL auth, and native community `.ipk` / LuCI
     support.
   - **Paid down during V6 feed packaging:** `v5state` decoupling, remaining
     modem controls (SIM PIN/PUK readback, native SMS delete, RF diagnostics)
     paired with LuCI pages, hardware offload (HNAT/WED) evaluation under
     `fw4`, and remaining `stock-v5-round-trip` serial/first-install branches.
4. **Reuse repository governance.**
   Approximately 75% of existing governance rules and linters (`leak_check`,
   `keycheck`, `doccheck`, `docindex`, `linkcheck`, `device_lock`,
   `lk_bootctrl`, `lk_flash`, A/B write boundaries) carry over unchanged; only
   V5-userspace-specific gates (`p26_gate`, `healthcheck`, `netwriter_check`,
   `webcheck`) are adapted or retired for `procd`/`netifd`/LuCI.

## Consequences

- `v5.0.0` reaches a clean milestone release without accumulating LuCI/bridge
  technical debt, and serves as a zero-brick Slot A fallback while V6 is
  developed on Slot B.
- [ADR-0024](../archive/adr/0024-openwrt-package-source.md) remains in force for `V5.0.x` and
  is amended by this ADR for V6.
- V6 requires an isolated OpenWrt Buildroot workspace (using the pinned
  `openwrt-mt6990` fork as the starting point) and a dedicated OpenWrt feed for
  V5's hardware and modem packages.

## Alternatives

- **Bridge LuCI onto V5 (`uhttpd` + `rpcd` + translation scripts).** Rejected:
  creates a dual-writer conflict with `v5netd`/`v5nft`, requires maintaining a
  large translation layer, and still breaks most third-party `luci-app-*`
  packages.
- **Abandon the current repository and start an unrelated repo.** Rejected:
  discards established A/B slot recovery, kernel/modem provenance, and security
  CI gates that are directly reusable.
