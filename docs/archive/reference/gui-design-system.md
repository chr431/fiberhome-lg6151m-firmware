# The gateway GUI design system: Primer shell, tokens, primitives and migration plan (design)
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/gui-design-system.md`; see [what `docs/archive/` means](../README.md).

> **Status: implemented on `feat/gui-primer-redesign` (2026-12-06) for `5.0.0-alpha.45`.** The
> architectural decision is [ADR-0057](../adr/0057-gui-primer-design-system.md).
> The HTTP, auth, CSP, and endpoint contract stay owned by
> [gui-plane.md](../../reference/gui-plane.md); the bundle gate is
> [webcheck.py](../../../tools/check/webcheck.py) (measured bundle size: 269,639 B
> across 26 files under the 384 KiB budget).

## 1. Goals and preserved invariants

This design replaces the ad-hoc layout and dark-only stylesheet in
`rootfs/usr/share/v5web/` with a disciplined **GitHub Primer** token layer,
a 4-group sidebar shell, and reusable `ui.js` primitives, while leaving every
`v5webd` backend and security contract intact:

- **Zero external dependencies:** no CDN, no icon font, no `@import`, no Node
  build step. All files under `rootfs/usr/share/v5web/` remain plain UTF-8 ES
  modules, HTML, CSS, and inline SVG.
- **Strict XSS and CSP compliance:** `textContent`-only DOM assembly in `ui.js`
  and pages; zero `innerHTML`, `outerHTML`, `insertAdjacentHTML`, `eval`, or
  inline `<script>`/`style=`.
- **Zero-flash in-place updates:** every route keeps `mount(ctx) -> {root, update(ctx)}`
  and updates through `view.js` (`region`, `tableRegion`, `text`, `bindTexts`)
  so 1 s polling never resets scroll, focus, or unsaved drafts.
- **Single storage owner & full i18n parity:** `state.js` owns hash routing,
  `sessionStorage`, and `localStorage` (`v5web.lang.v1` + `v5web.theme.v1`);
  every visible label lives in `i18n/en.js` and `i18n/zh-Hans.js` with exact
  key and placeholder parity enforced by `webcheck.py`.

## 2. Shell and information architecture

### 2.1 Top utility bar (48px)

`<header class="top">` becomes a fixed-height (`48px`) single-row utility bar
without navigation links. Left to right:

| zone | items | behaviour |
|---|---|---|
| Left | Mobile drawer button (`< 768px` only), SVG brand mark, brand title, compact firmware version pill (`release.version` from `/etc/v5-release`) | Drawer button toggles sidebar overlay and sets `aria-expanded` |
| Right | Overall verdict `Label` (`health.overall` + ok/total count), compact bus freshness (`state`/`health` age), active slot/fallback indicator (`system.slot` / `system.trial` / `system.fallback_from`), theme cycle button (`auto`/`dark`/`light`), language `<select>` | Clicking the overall verdict navigates to `#/health`; ticking ages update via `ui.js` / `view.js` text handles without re-rendering the header |

### 2.2 Four-group sidebar (`240px`)

All 16 existing routes remain intact and are organized into 4 semantic groups
with zero single-item groups:

| group (`i18n` key) | routes (16 total) | rationale |
|---|---|---|
| **Overview** (`nav.group.overview`) | `home`, `traffic` | Operational landing summary plus live traffic overview |
| **Network** (`nav.group.network`) | `wan`, `cellular`, `sms`, `wifi`, `lan`, `qos`, `forwards` | Every WAN/LAN/radio/egress configuration plane |
| **System** (`nav.group.system`) | `system`, `settings`, `about` | Supervised units, config/backup view, password & release info |
| **Diagnostics** (`nav.group.diag`) | `health`, `logs`, `facts`, `doc` | Read-only 54-check ledger, sink tails, state bus facts, raw producer docs |

`#/overview` remains aliased to `#/health`. Each active item uses Primer's
`ActionList` pattern: `6px` rounded highlight (`--bg-muted`) paired with a `3px`
left accent indicator (`--accent-emphasis`).

### 2.3 Responsive breakpoints and auth screens

- **`>= 960px`:** persistent `240px` left sidebar + fluid main workspace (`max-width: 1120px`, `24px` padding).
- **`768px` – `959px`:** `208px` compact sidebar + `16px` workspace padding.
- **`< 768px`:** sidebar hides off-canvas; tapping the top-bar menu opens a slide-over drawer with a dimmed backdrop, closing automatically on route selection or `Escape`.
- **`#login` and `#change`:** centered Primer `Box` (`max-width: 420px`) with a `Flash` warning banner when `web.transport=http` (cleartext notice per [ADR-0039](../adr/0039-gui-cleartext-plane.md)).

## 3. Primer semantic tokens and theme mechanics

### 3.1 Color, spacing, and radius tokens

All colors live in `style.css` scoped to `html[data-color-mode="dark"]` and
`html[data-color-mode="light"]`. Pages never hardcode hex values.

| token | role | dark (`primer dark_dimmed/default`) | light (`primer light`) |
|---|---|---|---|
| `--bg-canvas` | page canvas | `#0d1117` | `#ffffff` |
| `--bg-default` | primary `Box` / sidebar surface | `#161b22` | `#f6f8fa` |
| `--bg-subtle` | table header, inset strip, hover | `#21262d` | `#eaeef2` |
| `--bg-topbar` | 48px utility bar | `#010409` | `#f6f8fa` |
| `--border-default` | card, input, button borders | `#30363d` | `#d0d7de` |
| `--border-muted` | row dividers inside a `Box` | `#21262d` | `#d8dee4` |
| `--fg-default` | primary text | `#e6edf3` | `#1f2328` |
| `--fg-muted` | secondary labels, metadata | `#8b949e` | `#656d76` |
| `--accent-fg` | links, focus ring, active accent | `#2f81f7` | `#0969da` |
| `--accent-emphasis` | primary CTA fill | `#1f6feb` | `#0969da` |
| `--accent-subtle` | active pill / chip fill | `rgba(56,139,253,0.15)` | `#ddf4ff` |
| `--ok-fg` / `--ok-bg` | `ok` / `fresh` verdict | `#3fb950` / `rgba(46,160,67,0.15)` | `#1a7f37` / `#dafbe1` |
| `--warn-fg` / `--warn-bg` | `degraded` / `stale` / trial | `#d29922` / `rgba(187,128,9,0.15)` | `#9a6700` / `#fff8c5` |
| `--down-fg` / `--down-bg` | `down` / error | `#f85149` / `rgba(248,81,73,0.15)` | `#cf222e` / `#ffebe9` |
| `--unknown-fg` / `--unknown-bg` | `unknown` verdict | `#8b949e` / `rgba(110,118,129,0.15)` | `#57606a` / `#eaeef2` |

Spacing and geometry: `--space-1: 4px`, `--space-2: 8px`, `--space-3: 12px`,
`--space-4: 16px`, `--space-5: 20px`, `--space-6: 24px`; `--radius-sm: 4px`,
`--radius-md: 6px`, `--radius-pill: 999px`. Minimum readable text size is
`12px`; numeric cells and timestamps use `font-variant-numeric: tabular-nums`.
Every status indicator pairs color with a dot/mark and a translated word from
`i18n` so meaning never depends on color alone.

### 3.2 Theme preference (`state.js`)

`state.js` adds `theme()` and `setTheme(mode)` backed by `localStorage` key
`v5web.theme.v1` (values: `"auto"` | `"dark"` | `"light"`, default `"auto"`).
Before the first route mounts, `app.js` resolves `"auto"` via
`window.matchMedia("(prefers-color-scheme: light)").matches ? "light" : "dark"`
and writes `document.documentElement.dataset.colorMode`. Changes to the media
query update the attribute when `"auto"` is active.

## 4. Standardized `ui.js` component primitives

Pages compose primitives exported by [ui.js](../../../rootfs/usr/share/v5web/ui.js)
instead of writing local wrapper DOM or custom CSS classes. Every builder takes
plain text or `Node` children and writes text exclusively via `textContent`.

| primitive | signature | Primer mapping & behaviour |
|---|---|---|
| `pageHeader` | `pageHeader(title, subtitle, ...actions)` | Consistent top title, muted description, right-aligned action slots |
| `box` | `box(title, opts, ...kids)` | Primer `Box`: optional `.box-header` (title + right badge/action slot) and `.box-body` or `.box-rows` |
| `statGrid` / `statTile` | `statGrid(...tiles)` / `statTile(label, value, meta, tone)` | Responsive 1/2/4-column KPI strip (`tabular-nums`, status dot, compact subtitle) |
| `label` | `label(tone, text)` | Primer `Label` pill (`ok`/`degraded`/`down`/`unknown`/`accent`/`neutral`) with dot + text |
| `flash` | `flash(tone, title, body, ...actions)` | Primer `Flash` notice banner (`info`/`warn`/`danger`/`ok`) used for ADR-0055 60s trials, cleartext notice, and validation errors |
| `toolbar` | `toolbar(leftKids, rightKids)` | Unified filter chip + search input + action bar above tables and logs |
| `fieldRow` | `fieldRow(labelText, inputEl, hint)` | Standardized stacked/aligned label + control + muted helper text with `<label for=...>` |
| `segmented` | `segmented(options, value, onChange)` | Primer `SegmentedControl` for 2–4 mutually exclusive modes (`dhcp`/`static`/`none`, log sinks, traffic windows) |
| `button` | `button(variant, text, onClick, opts)` | Variants: `primary`, `default`, `danger`, `invisible`; supports `disabled` and busy state |
| `tableWrap` | `tableWrap(tableNode)` | Horizontal scroll wrapper (`overflow-x: auto`) around `grid()` / `tableRegion()` so wide tables never blow out mobile layout |
| `emptyState` | `emptyState(title, detail)` | Primer `Blankslate` for empty SMS inbox, zero search matches, or absent forwards |

Existing helpers (`h`, `badge`, `pill`, `kv`, `grid`, `table`, `details`, `pre`,
`digest`, `errLine`, `errCard`) remain exported for backward compatibility during
staged migration. Interactive `region()`/`tableRegion()` controls must still
carry stable `data-key` attributes so `view.js` restores focus and cursor
positions across 1 s polls.

### 4.1 Single-file `style.css` section layout

Because `webcheck.py` forbids `@import`, `style.css` stays one file organized
into six explicit sections:
`1. Primer Tokens (dark & light)` -> `2. Reset & Base Typography` ->
`3. App Shell (48px topbar, 240px sidebar, drawer, login)` ->
`4. Primer Primitives (Box, Label, Flash, StatGrid, Toolbar, Segmented, Buttons)` ->
`5. Forms & Tables (fieldRow, tableWrap, details, pre)` ->
`6. Bespoke Views (traffic box-and-border chart)`.

## 5. Page-by-page migration specification

| route | current pain point | target Primer composition |
|---|---|---|
| `home.js` | Dense 7-row plain table + single verdict line | `pageHeader` + 4-card `statGrid` (Default Path, Health 54, WiFi 7 & Guest, Slot/Thermals) + `box` control summary table with action links |
| `wan.js` | 32.7 KB hand-built cards, mixed chip/form rows | `pageHeader` + `flash` for ADR-0055 60s trial countdown + 2-column `box` layout (`segmented` address mode + `fieldRow` inputs; ADR-0054 confined Lua plugin card) + closed `details` routes |
| `cellular.js` | Stacked raw forms and unaligned signal tables | `pageHeader` + `statGrid` (Registration, RSRP/SNR, Band/RAT) + `box` modem policy form (`fieldRow`) + `details` AT/serving-cell tables |
| `sms.js` | Custom `.sms-form`, cramped inbox rows | `pageHeader` + 2-pane `box` layout (compose `fieldRow` + `tableWrap` inbox with `emptyState` & per-row `danger` delete) |
| `wifi.js` | Mixed band blocks and custom inline grids | `pageHeader` + `statGrid` (MLO `ap-mld0`, 2.4G/5G, Guest BSS, clients) + separate `box` per radio/SSID with `fieldRow` |
| `lan.js` | Flat bridge/pool/leases tables | `pageHeader` + `box` LAN & DHCPv4/v6 form (`fieldRow`) + `tableWrap` active leases with search `toolbar` |
| `qos.js` | Long custom shaping/port-limit form | `pageHeader` + `flash` live tc verdict + `box` shaping mode (`segmented`) & limits (`fieldRow`) + `tableWrap` per-port rules |
| `forwards.js` | Dense rule rows + DMZ inline controls | `pageHeader` + `toolbar` (Add rule / Apply / Reset) + `tableWrap` forwards list (`emptyState` when empty) + `box` DMZ |
| `system.js` | Plain service table with raw restart buttons | `pageHeader` + `statGrid` (running/total, slot, uptime) + `tableWrap` supervised units (`label` state + `button` verbs) |
| `health.js` | Plain counts + unfiltered 54-row table | `pageHeader` + 4-value `statGrid` (`ok`/`degraded`/`down`/`unknown`) + `toolbar` (verdict `segmented` filter + search) + `tableWrap` 54 rows + snapshot/intake `details` |
| `traffic.js` | Hardcoded chart bar colors (`#4d8fd0`, `#1b3a5a`) | `pageHeader` + `toolbar` (window/interface `segmented`) + chart `box` using CSS semantic tokens for both dark & light modes + `tableWrap` series table |
| `logs.js` | Single `<select>` + `<pre>` without sink hints | `pageHeader` + `toolbar` (`segmented` quick tabs for `critical.log` / `important.log` / `messages.log` / `incidents.tsv` per ADR-0056 + tail lines picker) + `pre` viewer |
| `facts.js` | Raw filter box + full fact table | `pageHeader` + `toolbar` (prefix filter + count `label`) + `tableWrap` key/value bus map |
| `doc.js` | Bare selector + `<pre>` | `pageHeader` + `toolbar` (document selector + age `label`) + `pre` JSON viewer |
| `settings.js` | Dense declared-vs-measured table | `pageHeader` + `flash` clarifying owning control links + `toolbar` filter + `tableWrap` ladder rows |
| `about.js` | Long stacked cards (version, TLS, ledger) | `pageHeader` + `box` (`kv` build/slot/TLS fingerprint) + `box` password change (`fieldRow`) + `tableWrap` incident ledger tail |

## 6. Bundle budget, `webcheck.py`, and verification contract

- **Budget increase:** `tools/check/webcheck.py` raises `TOTAL_MAX` from
  `262,144 B` (`256 KiB`) to `393,216 B` (`384 KiB`) in PR 1 of the
  implementation (`FILE_MAX` stays `128 KiB`). Expected bundle size after all
  5 PRs is ~280–310 KiB uncompressed (the expanded `style.css` ~13–15 KB,
  `ui.js` ~7–8 KB, and sidebar/theme `i18n` keys ~+2–3 KB are partially offset
  by deduplicating repetitive DOM builders across `wan.js`, `qos.js`, `lan.js`,
  `wifi.js`, and `cellular.js`).
- **Mechanical gates preserved and extended:** all existing `webcheck.py` rules
  stay enforced (`textContent`-only, zero external URLs, zero inline scripts or
  `style=`, `mount()`/`update()`, single `setInterval`, `state.js`-only storage,
  `en`/`zh-Hans` parity). PR 1 also adds a `webcheck.py` test confirming
  `data-color-mode` and `state.js`-owned `theme()` pass cleanly, and guards
  against hardcoded hex color literals slipping into `pages/*.js`.
- **Host & device verification:** every PR must pass `python3 tools/test/v5t.py loop`
  and `make check` (`test_webcheck`, `test_web_fixture`, `test_v5webd`). Final
  acceptance in PR 5 deploys the built image to the box and records visual and
  functional checks across desktop (`1440px`, `1280px`) and mobile (`375px`)
  viewports, `dark` and `light` modes, `en` and `zh-Hans`, `window.__v5web`
  zero-flash poll counters, ADR-0055 trial countdown, and ADR-0056
  `critical.log` viewing in `_local/evidence/`.

## 7. Staged implementation plan (`5.0.0-alpha.45`)

| PR | scope | done when |
|---|---|---|
| **PR 1: Shell, tokens, `ui.js`, budget** | `webcheck.py` (`384 KiB`), `index.html`, `style.css`, `state.js` (`theme`), `app.js` (48px topbar + 4-group sidebar + mobile drawer), `ui.js` primitives, new shell/nav `i18n` keys | `v5t loop` & `test_webcheck` pass; all 16 existing pages render inside the new shell in both dark & light modes |
| **PR 2: `home.js` + `wan.js`** | Refactor Overview (`statGrid` + summary `box`) and WAN/Uplink (`flash` trial banner, `segmented`, `fieldRow`, Lua plugin `box`); remove dead local CSS | `test_web_fixture` & `test_v5webd` pass; ADR-0054/0055 interactive flows verified |
| **PR 3: Network control pages** | Refactor `lan.js`, `wifi.js`, `cellular.js`, `sms.js`, `qos.js`, `forwards.js` onto `ui.js` primitives and `tableWrap` | `webcheck` & `v5t loop` green; zero per-page form/alert hacks left |
| **PR 4: System & Diagnostics pages** | Refactor `system.js`, `health.js`, `logs.js` (ADR-0056 quick sink tabs), `traffic.js` (Primer chart tokens), `facts.js`, `doc.js`, `settings.js`, `about.js` | `webcheck` & `v5t gate` green; zero hardcoded hex colors outside `style.css` |
| **PR 5: Sync docs & device verify** | Update [gui-plane.md](../../reference/gui-plane.md) (§8.1 4-group table & `384 KiB` budget) and [project-state.md](../../reference/project-state.md); build & deploy `alpha.45.dev.*` to box; verify responsive/dark/light/bilingual/`__v5web` | Clean deploy audit, `make check` green, evidence saved under `_local/evidence/` |
