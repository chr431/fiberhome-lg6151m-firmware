# Compatibility Matrix

> Status: active (beta-entry baseline; only verified combinations are listed).

| Firmware | Hardware | Kernel | Plugin API | Status |
|---|---|---|---|---|
| V4.x (retired 2026-12-03) | LG6151M RP0103 | 5.15.134 vendor | v1 | retired legacy baseline; no V4 <-> V5 cutover ([ADR-0050](docs/adr/0050-dual-v5-ab-slots.md), [matrix](docs/reference/V5_PARITY_MATRIX.md) row 72) |
| V5.0.0-alpha.0 | LG6151M RP0103 | not built | v1 target | repository skeleton only |
| V5.0.0-alpha.7 | LG6151M RP0103 | 6.18.44-v5 | v1 frozen | lab p26 rootfs; P2 service plane verified on device; WiFi/modem/network gates excepted |
| V5.0.0-alpha.43.dev.12 | LG6151M RP0103 | 6.18.44-v5 | v2 | wired login is a confined Lua package; the private 802.1X package logged in on the real wire; the v1 `AUTHD_CMD` path is deleted and the migration adopts the `wan.env` address only, with no login |
| V5.0.0-alpha.43 | LG6151M RP0103 | 6.18.44-v5 (`g26`) | v2 | the release of the `alpha.43.dev.13` image as built - built from `791ea9e` with a clean tree, carrying the plugin round's audit fixes (`c4f203d`), and checked on the device by its own audit; it reports `5.0.0-alpha.43.dev.13` |
| V5.0.0-alpha.44 | LG6151M RP0103 | 6.18.44-v5 (`g26`) | v2 | the release of the `alpha.44.dev.5` image as built - built from `f01180a` with a clean tree, carrying the log plane and crash-retention round ([ADR-0056](docs/adr/0056-crash-retention-and-log-plane.md)), and checked on the device by its own audit; it reports `5.0.0-alpha.44.dev.5` |
| V5.0.0-alpha.47 | LG6151M RP0103 | 6.18.44-v5 (`g26`) | v2 | pre-beta public repository baseline (`B2=0`, all functional `must` rows closed; `5.0.0-beta.1` preparation) |
| V5.0.0 | LG6151M RP0103 | 6.18.44-v5 (`g26`) | v2 | the GA marker: tag `v5.0.0` on `1e2c560`, whose tree reports `5.0.0-beta.1`; the artifacts are `5.0.0-beta.1`'s ([why](docs/releases/v5.0.0.md)) |
| V5.0.1 | LG6151M RP0103 | 6.18.44-v5 (`g26`) | v2 | the closeout release over `5.0.0-beta.1`'s payload: no source change (`git diff --stat v5.0.0-beta.1..HEAD -- src/ rootfs/ board/ patches/ configs/` is empty); the per-file version-identity comparison is in [the release notes](docs/releases/v5.0.1.md) |

**Plugin API v2** replaces v1 as a MAJOR change
([ADR-0054](docs/adr/0054-uplink-plugin-is-a-script-on-a-link.md)):
`AUTHD_CMD`, `uplink.conf`, `uplink_*` and `plugins.js` are retired. The N-1
migration leaves an old `uplink.conf` untouched and unread - it never reads
its command - and adopts the address in `wan.env` only: the login is `none`
and no cadence crosses. The v1 rows above stay as the record of the images
that shipped them.

## Rules

- A row is added only after a device-side or CI-verifiable check.
- Plugin API changes require a major version and an ADR.
- Configuration schemas carry a version and must support N-1 migration.
- V5 production images must not contain `adbd`, ADB keys, or root ADB.
