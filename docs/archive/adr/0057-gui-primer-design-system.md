# ADR-0057: the gateway GUI follows GitHub Primer as an in-tree pure-CSS design system
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/adr/0057-gui-primer-design-system.md`; see [what `docs/archive/` means](../README.md).

> Status: **accepted 2026-12-06** by the Lead (chosen as Option A after reviewing
> GitHub Primer, IBM Carbon, and shadcn/ui interactive prototypes).
> Implementation is scheduled for `5.0.0-alpha.45` in staged pull requests.
> The token table, component contracts, shell layout, and per-page migration
> blueprint live in [gui-design-system.md](../reference/gui-design-system.md).
> Backend HTTP/API/auth/TLS/control-plane invariants in
> [ADR-0026](0026-gui-plane.md), [ADR-0027](0027-gui-password.md),
> [ADR-0028](0028-gui-tls.md), [ADR-0039](0039-gui-cleartext-plane.md),
> [ADR-0054](../../adr/0054-uplink-plugin-is-a-script-on-a-link.md), and
> [ADR-0055](../../adr/0055-address-controls-are-a-trial.md) stay unchanged.

## Context

The gateway GUI grew organically across `alpha.33` to `alpha.43` from 11 to 16
routes while keeping its initial skeleton shell and stylesheet. Measured on
`5.0.0-alpha.44`:

- **The top bar is overloaded.** [index.html](../../../rootfs/usr/share/v5web/index.html)
  and [app.js](../../../rootfs/usr/share/v5web/app.js) place all 16 route links
  (9 `Control` + 7 `Data`), 5 live status badges/ages, and the language picker
  into one sticky `<header class="top">` that wraps across multiple rows and
  competes with page content for visual focus.
- **There is no design token scale or component layer.**
  [style.css](../../../rootfs/usr/share/v5web/style.css) is 174 ad-hoc lines with
  11 hardcoded dark-only variables (`--bg`, `--panel`, `--panel-2`, `--line`,
  `--text`, `--muted`, `--ok`, `--degraded`, `--down`, `--unknown`, `--accent`),
  while [ui.js](../../../rootfs/usr/share/v5web/ui.js) offers only 7 low-level
  helpers (`card`, `badge`, `pill`, `kv`, `grid`, `table`, `details`). Each
  page module (`wan.js` 32.7 KB, `traffic.js` 15.8 KB, `qos.js` 11.7 KB,
  `forwards.js` 11.1 KB, `lan.js` 11.1 KB, `wifi.js` 10.6 KB, `cellular.js`
  10.1 KB) hand-rolls its own alerts, toolbars, field groups, and tables,
  producing inconsistent hierarchy and layout drift across routes.
- **The bundle is 97.9% full.** `rootfs/usr/share/v5web/` holds 26 files
  totaling `256,638 B` against [webcheck.py](../../../tools/check/webcheck.py)'s
  `262,144 B` (`256 KiB`) ceiling (`5,506 B` remaining). Any systematic UI
  cleanup or theme support hits that cap immediately unless shared primitives
  deduplicate page code and the ceiling is adjusted explicitly.

At the same time, [ADR-0026](0026-gui-plane.md) and
[webcheck.py](../../../tools/check/webcheck.py) enforce hard architectural
boundaries that any redesign must preserve: zero external network requests or
CDNs, zero `@import`, zero Node/npm build tooling in `toolchain.lock`, strict
`textContent`-only DOM construction (no `innerHTML` or inline `<script>`/`style=`),
mounted `mount()`/`update()` region updates (`view.js`), a single `setInterval`
in `app.js`, `state.js` as the sole browser-storage owner, and flat bilingual
catalogs under `i18n/`.

## Decision

1. **Adopt GitHub Primer (`primer.style`) as the canonical visual and component
   specification, implemented in-tree as pure CSS tokens and `ui.js` DOM
   factories.** No npm package, runtime framework, icon font, or external CDN
   is introduced; the bundle remains self-contained native ES modules and a
   single `style.css`.
2. **Replace the wrapping top bar with a 48px utility bar and a 4-group
   sidebar (`index.html`, `app.js`).** The top bar retains only the mobile
   drawer button, brand, compact version, overall health pill, bus freshness
   summary, active slot/trial indicator, theme toggle, and language picker. All
   16 existing routes move into a 240px left sidebar grouped into **Overview**,
   **Network**, **System**, and **Diagnostics**, collapsing into an off-canvas
   drawer below `768px`. Existing hash routes (`#/home`..`#/about` and
   `#/overview` -> `#/health`) remain intact.
3. **Adopt Primer semantic color, spacing, and radius tokens with Light and Dark
   modes (`style.css`, `state.js`).** Replace the 11 dark-only variables with
   Primer semantic roles (surfaces, borders, foregrounds, accent, and
   4-state `ok`/`degraded`/`down`/`unknown` verdict roles), a 4px spacing scale,
   and 6px default radii. `<html data-color-mode="...">` switches between
   `dark` and `light` (plus `auto` following `prefers-color-scheme`);
   `state.js` owns `v5web.theme.v1` in `localStorage` beside `v5web.lang.v1`,
   preserving `webcheck.py`'s single-storage-owner invariant.
4. **Standardize `ui.js` component primitives.** Extend `ui.js` with
   Primer-mapped, `textContent`-only factories (`pageHeader`, `box`,
   `statGrid`/`statTile`, `label`, `flash`, `toolbar`, `fieldRow`/`formSection`,
   `segmented`, `button`, `tableWrap`, `emptyState`). Pages compose these
   primitives rather than inventing local layout or alert styles; bespoke CSS
   is restricted to genuinely specialized views (such as `traffic.js`'s
   box-and-border chart).
5. **Raise the bundle budget from `256 KiB` to `384 KiB` in `webcheck.py` when
   implementation begins.** `TOTAL_MAX` moves from `262,144 B` to `393,216 B`
   (`FILE_MAX` stays `128 KiB`, `v5webd`'s static limit stays `1 MiB`) in the
   first implementation PR so Primer tokens, dual-theme palettes, and sidebar
   navigation fit cleanly while `ui.js` deduplication offsets per-page weight.
6. **Preserve all daemon, security, and verification invariants.** `v5webd` C
   code, HTTP endpoints, CSP headers, PBKDF2/session auth, `mount()`/`update()`
   region preservation (`view.js`), `window.__v5web`, `?selftest=1`, and
   `en`/`zh-Hans` catalog parity remain unchanged.

## Consequences

- **One durable specification for future iterations.** Future pages and edits
  target named Primer primitives and tokens in [gui-design-system.md](../reference/gui-design-system.md)
  instead of improvising one-off CSS rules per page.
- **Legibility across environments.** Removing the 16-link wrapping header frees
  above-the-fold vertical space on desktop and mobile; dual light/dark themes
  improve readability in bright or daytime environments without relaxing CSP or
  `textContent`-only safety.
- **Bounded staged rollout.** Every module in `rootfs/usr/share/v5web/pages/`
  is updated, so implementation ships across five reviewable PRs in
  `5.0.0-alpha.45`, leaving [gui-plane.md](../../reference/gui-plane.md) §8.1
  and its `256 KiB` figure untouched until the matching code PRs land.
- **Squashfs footprint.** Raising `TOTAL_MAX` by `128 KiB` uncompressed allows
  at most ~30–40 KiB of compressed rootfs growth under xz while keeping the
  entire bundle under 0.4 MiB uncompressed.

## Alternatives

- **IBM Carbon:** Strong industrial density for 54 health checks and multi-NIC
  diagnostics, but carries a heavier CSS surface (~16 KB) and a colder 0px
  geometry that fits routine gateway forms less comfortably.
- **shadcn/ui (Radix semantics):** Modern consumer polish and spacious dual-column
  cards, but looser spacing lowers table density on operational pages
  (`health`, `facts`, `logs`) and requires more custom segmented/switch styles
  away from existing `details`/table structures.
- **Import `@primer/css`, Tailwind, or React with a build step:** Adds Node/npm
  into `toolchain.lock`, increases bundle size well beyond embedded limits, and
  breaks direct zero-build inspection of `rootfs/usr/share/v5web/`.
- **Keep patching `style.css` ad hoc:** Leaves the 16-link wrapping top bar,
  dark-only palette, and per-page DOM duplication unsolved.

## What this ADR does not decide

- Adding a frontend bundler, transpiler, or third-party JS/CSS dependency to
  `toolchain.lock`.
- Changing `v5webd` HTTP endpoints, authentication, TLS behavior, or control-plane
  JSON schemas.
- Replacing `traffic.js`'s box-and-border chart with `<canvas>` or an external
  charting library.
- Adding, removing, or renaming any of the 16 gateway routes.
