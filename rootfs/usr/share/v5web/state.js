/* The operator's own state: choices, drafts, scroll, and the page.
 *
 * Two lifetimes, and no device fact in either. The hash carries the page and a
 * page's shareable filter (a bookmark); sessionStorage carries the rest of this
 * tab - scroll per page, pickers, an unsaved draft. A poll never writes here and
 * a page never reads a device value from here: this file is memory, not truth.
 */

const KEY = "v5web.ui.v1";

function read() {
  try {
    const raw = sessionStorage.getItem(KEY);
    const parsed = raw ? JSON.parse(raw) : null;
    return parsed && typeof parsed === "object" ? parsed : {};
  } catch (err) {
    return {};
  }
}

const cache = read();
let timer = 0;

function flush() {
  timer = 0;
  try {
    sessionStorage.setItem(KEY, JSON.stringify(cache));
  } catch (err) {
    /* private mode or quota: the page keeps working from memory */
  }
}

function save() {
  if (timer) return;
  timer = setTimeout(flush, 150);
}

export function get(key, fallback) {
  return Object.prototype.hasOwnProperty.call(cache, key) ? cache[key] : fallback;
}

export function set(key, value) {
  if (cache[key] === value) return;
  cache[key] = value;
  save();
}

export function drop(key) {
  if (!Object.prototype.hasOwnProperty.call(cache, key)) return;
  delete cache[key];
  save();
}

export function snapshot() {
  const out = {};
  for (const key of Object.keys(cache)) out[key] = cache[key];
  return out;
}

/* ---- the hash: which page, and a page's shareable filter ---- */

export function parseHash() {
  const raw = location.hash.replace(/^#\/?/, "");
  const cut = raw.indexOf("?");
  const name = (cut < 0 ? raw : raw.slice(0, cut)).trim();
  const params = new URLSearchParams(cut < 0 ? "" : raw.slice(cut + 1));
  return { name, params };
}

function hashFor(name, params) {
  const query = params && params.toString() ? "?" + params.toString() : "";
  return "#/" + name + query;
}

/* A filter changing is not a navigation: replace, never push. */
export function syncHash(name, params) {
  const next = hashFor(name, params);
  if (location.hash !== next) {
    history.replaceState(null, "", next);
  }
}

export function go(name, params) {
  location.hash = hashFor(name, params);
}

/* ---- scroll, per page ---- */

export function rememberScroll(page, y) {
  set("scroll." + page, Math.max(0, Math.round(Number(y) || 0)));
}

export function scrollFor(page) {
  return Number(get("scroll." + page, 0)) || 0;
}

window.addEventListener("pagehide", flush);

/* ---- the one choice that outlives the tab: the language ---- */

const LANG_KEY = "v5web.lang.v1";

/* localStorage, not sessionStorage, and not the hash: a reload has to come back
 * in the operator's language, and the choice is a person's, not a session's.
 * It is the only thing this module keeps beyond the tab. */
export function lang() {
  try {
    return localStorage.getItem(LANG_KEY) || "";
  } catch (err) {
    return "";
  }
}

export function setLang(code) {
  try {
    localStorage.setItem(LANG_KEY, String(code));
  } catch (err) {
    /* private mode: the picker still works for this load */
  }
}

/* ---- theme preference: auto | dark | light ------------------------------- */

const THEME_KEY = "v5web.theme.v1";
const THEME_MODES = ["auto", "dark", "light"];

export function theme() {
  try {
    const v = localStorage.getItem(THEME_KEY) || "auto";
    return THEME_MODES.indexOf(v) >= 0 ? v : "auto";
  } catch (err) {
    return "auto";
  }
}

export function setTheme(mode) {
  const next = THEME_MODES.indexOf(mode) >= 0 ? mode : "auto";
  try {
    localStorage.setItem(THEME_KEY, next);
  } catch (err) {
    /* private mode: the toggle still works for this load */
  }
  return next;
}
