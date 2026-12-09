/* The locale layer: one file per language, one line to register it.
 *
 * A catalog is a flat map of key -> string and nothing else: no code, no
 * plural rules the page cannot see. Adding a language is therefore two edits -
 * copy i18n/en.js, translate the values, add one line to LANGS below - and
 * `tools/check/webcheck.py` refuses a half-done job: a key in one catalog and
 * not another, a t() key nobody defines, CJK outside the catalog it belongs in,
 * a registered file that does not exist, a catalog file nobody registered.
 *
 * Why this shape: the box is a router on a LAN, the bundle is served by the box
 * and there is no build step, so a language must be a file the box already
 * holds. A dynamic import() is the whole loader.
 *
 * The server stays English. JSON message fields, log lines, fact keys and state
 * keys are a machine contract (docs/reference/gui-plane.md section 5), so this
 * layer translates labels and maps an error *code* to a sentence; a device fact
 * is never translated, and a status word the catalog has never heard of is
 * shown exactly as the box sent it.
 */

import * as store from "../state.js";

/* Register a language here. The code is the file name under i18n/ and the value
 * of <html lang>; the name is what the picker shows, in that language. The
 * Chinese name is escaped because webcheck allows CJK only in the catalog that
 * holds it - a rule that keeps a stray character out of every other file. */
export const LANGS = [
  { code: "en", name: "English", load: () => import("./en.js") },
  { code: "zh-Hans", name: "\u7b80\u4f53\u4e2d\u6587", load: () => import("./zh-Hans.js") },
];

const FALLBACK = "en";

let active = "";
let cat = Object.create(null);      /* the chosen catalog */
let ref = Object.create(null);      /* en, always loaded: the floor of the chain */
const misses = new Set();
const listeners = [];

function lookup(key) {
  if (cat[key] !== undefined) return cat[key];
  if (ref[key] !== undefined) return ref[key];
  return undefined;
}

export function has(key) {
  return cat[key] !== undefined || ref[key] !== undefined;
}

/* t(key, params). A missing key is a raw identifier on the screen and one entry
 * in the miss list - noisy on purpose, because a silent empty string hides the
 * defect that the gate exists to catch. */
export function t(key, params) {
  const base = String(key);
  let k = base;
  /* A count of one may inflect: catalogs that inflect declare "<key>_one".
   * Chinese declares none, so it is not asked for one. */
  if (params && Number(params.n) === 1 && has(base + "_one")) k = base + "_one";
  let s = lookup(k);
  if (s === undefined) {
    if (misses.size < 200) misses.add(k);
    s = lookup(base);
  }
  if (s === undefined) return base;
  if (!params) return s;
  return s.replace(/\{(\w+)\}/g, (whole, name) =>
    params[name] === undefined ? whole : String(params[name]));
}

/* A word from the box's own vocabulary - a health value, a unit state, a
 * freshness word. Translated when the catalog knows it, otherwise shown as the
 * box sent it: a status this layer has never heard of is not something to hide,
 * and inventing a label for it would be a second opinion about a device fact. */
export function word(group, value) {
  const raw = String(value === undefined || value === null || value === "" ? "unknown" : value);
  const s = lookup(group + "." + raw);
  return s === undefined ? raw : s;
}

export function num(value) {
  const n = Number(value);
  if (!Number.isFinite(n)) return value === undefined || value === null ? "" : String(value);
  try {
    return new Intl.NumberFormat(lang()).format(n);
  } catch (err) {
    return String(n);
  }
}

/* UTC, and said so: a device timestamp rendered in the browser's zone is a
 * different fact from the one the box wrote, and this page's job is to report
 * the box's. */
export function date(epoch_s) {
  const ms = Number(epoch_s) * 1000;
  if (!Number.isFinite(ms) || ms === 0) return "";
  try {
    const s = new Intl.DateTimeFormat(lang(), {
      timeZone: "UTC", year: "numeric", month: "2-digit", day: "2-digit",
      hour: "2-digit", minute: "2-digit", second: "2-digit", hourCycle: "h23",
    }).format(new Date(ms));
    return s + " UTC";
  } catch (err) {
    return new Date(ms).toISOString().replace("T", " ").slice(0, 19) + " UTC";
  }
}

/* A duration: "12.3 s", "3 min". A column of these is a length of time, and
 * several languages want the noun without a preposition. */
export function age(ms) {
  if (ms === null || ms === undefined || ms < 0) return t("age.unknown");
  if (ms < 1000) return t("age.now");
  if (ms < 60000) return t("age.seconds", { n: (ms / 1000).toFixed(1) });
  if (ms < 3600000) return t("age.minutes", { n: Math.round(ms / 60000) });
  return t("age.hours", { n: (ms / 3600000).toFixed(1) });
}

/* A point in the past: "12.3 s ago", "just now". The suffix is the language's
 * business, which is why it is a second call and not a concatenation - Chinese
 * writes the marker after the duration and English adds a word, and neither is
 * "now ago". */
export function ageAgo(ms) {
  if (ms === null || ms === undefined || ms < 0) return t("age.unknown");
  if (ms < 1000) return t("age.agoNow");
  return t("age.ago", { age: age(ms) });
}

/* An error is a code and the server's English sentence. The catalog may own the
 * sentence; when it does not, the server's own words are still what the
 * operator reads - never nothing. */
export function errText(code, message) {
  const c = code === undefined || code === null || code === "" ? "error" : String(code);
  const s = lookup("err." + c);
  return c + ": " + (s !== undefined ? s : message || t("err.noDetail"));
}

/* ---- negotiation ---------------------------------------------------- */

function fold(tag) {
  return String(tag === undefined || tag === null ? "" : tag).trim().toLowerCase().replace(/_/g, "-");
}

function match(tag) {
  const want = fold(tag);
  if (!want) return "";
  for (const l of LANGS) {
    if (fold(l.code) === want) return l.code;
  }
  const primary = want.split("-")[0];
  const hits = LANGS.filter((l) => fold(l.code).split("-")[0] === primary);
  if (hits.length === 1) return hits[0].code;
  /* A bare language with several scripts takes the simplified catalog: the
   * audience this image is built for, and stated rather than guessed per tag. */
  const hans = hits.find((l) => fold(l.code) === "zh-hans");
  if (hans) return hans.code;
  return hits.length ? hits[0].code : "";
}

/* ?lang= (a support hook and the drill's lever) -> the stored choice -> what
 * the browser advertises -> English. */
function negotiate() {
  const fromQuery = match(new URLSearchParams(location.search).get("lang"));
  if (fromQuery) return fromQuery;
  const stored = match(store.lang());
  if (stored) return stored;
  const tags = navigator.languages || (navigator.language ? [navigator.language] : []);
  for (const tag of tags) {
    const hit = match(tag);
    if (hit) return hit;
  }
  return FALLBACK;
}

function applyRoot() {
  const root = document.documentElement;
  if (root && root.lang !== active) root.lang = active;
  if (typeof document !== "undefined") document.title = t("app.title");
}

/* Markup from index.html carries its key, not its text: an element with
 * data-i18n is filled from the catalog on boot and on every switch. Child
 * elements are not allowed inside one - textContent would replace them - so a
 * sentence that needs emphasis is two elements. */
export function applyDom(root) {
  if (!root || !root.querySelectorAll) return;
  for (const el of root.querySelectorAll("[data-i18n]")) el.textContent = t(el.dataset.i18n);
  for (const el of root.querySelectorAll("[data-i18n-title]")) el.title = t(el.dataset.i18nTitle);
  for (const el of root.querySelectorAll("[data-i18n-label]")) el.setAttribute("aria-label", t(el.dataset.i18nLabel));
}

/* ---- loading and switching ------------------------------------------ */

export function lang() {
  return active || FALLBACK;
}

export function langs() {
  return LANGS.map((l) => ({ code: l.code, name: l.name, active: l.code === lang() }));
}

async function load(code) {
  const entry = LANGS.find((l) => l.code === code) || LANGS[0];
  if (entry.code === FALLBACK) {
    cat = ref;
    active = FALLBACK;
    return;
  }
  try {
    const mod = await entry.load();
    cat = (mod && mod.strings) || Object.create(null);
    active = entry.code;
  } catch (err) {
    /* A catalog that will not load must not cost the operator the page: the
     * English floor and the key list still render. */
    cat = ref;
    active = FALLBACK;
    if (typeof console !== "undefined") console.log("v5web: locale " + code + " failed: " + err);
  }
}

export async function boot() {
  ref = ((await import("./en.js")).strings) || Object.create(null);
  cat = ref;
  active = FALLBACK;
  const want = negotiate();
  if (want !== FALLBACK) await load(want);
  applyRoot();
  applyDom(document);
  return active;
}

export async function setLang(code) {
  await load(match(code) || FALLBACK);
  store.setLang(active);
  applyRoot();
  applyDom(document);
  for (const fn of listeners) {
    try {
      fn(active);
    } catch (err) {
      if (typeof console !== "undefined") console.log("v5web: language listener failed: " + err);
    }
  }
  return active;
}

export function onChange(fn) {
  listeners.push(fn);
}

/* The drill reads this: a raw key on the screen is the failure mode worth
 * catching, so the layer counts them and shows them on demand. */
export function missing() {
  return Array.from(misses).sort();
}

export function catalogSize() {
  return Object.keys(cat).length;
}
