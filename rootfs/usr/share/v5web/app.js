/* Boot, auth gate, router, theme mode, 4-group sidebar, and 1-second poll. */
import { api } from "./api.js";
import * as ui from "./ui.js";
import { stats } from "./view.js";
import * as memory from "./state.js";
import * as i18n from "./i18n/index.js";
import home from "./pages/home.js";
import wan from "./pages/wan.js";
import wifi from "./pages/wifi.js";
import cellular from "./pages/cellular.js";
import sms from "./pages/sms.js";
import lan from "./pages/lan.js";
import qos from "./pages/qos.js";
import forwards from "./pages/forwards.js";
import system from "./pages/system.js";
import health from "./pages/health.js";
import traffic from "./pages/traffic.js";
import facts from "./pages/facts.js";
import doc from "./pages/doc.js";
import logs from "./pages/logs.js";
import settings from "./pages/settings.js";
import access from "./pages/access.js";
import about from "./pages/about.js";

const { t, word } = i18n;

const GROUPS = [
  { id: "overview", label: "nav.group.overview" },
  { id: "network", label: "nav.group.network" },
  { id: "system", label: "nav.group.system" },
  { id: "diag", label: "nav.group.diag" },
];

const PAGES = [
  { id: "home", title: "page.home", group: "overview", page: home },
  { id: "traffic", title: "page.traffic", group: "overview", page: traffic },
  { id: "wan", title: "page.wan", group: "network", page: wan },
  { id: "cellular", title: "page.cellular", group: "network", page: cellular },
  { id: "sms", title: "page.sms", group: "network", page: sms },
  { id: "wifi", title: "page.wifi", group: "network", page: wifi },
  { id: "lan", title: "page.lan", group: "network", page: lan },
  { id: "qos", title: "page.qos", group: "network", page: qos },
  { id: "forwards", title: "page.forwards", group: "network", page: forwards },
  { id: "system", title: "page.system", group: "system", page: system },
  { id: "settings", title: "page.settings", group: "system", page: settings },
  { id: "access", title: "page.access", group: "system", page: access },
  { id: "about", title: "page.about", group: "system", page: about },
  { id: "health", title: "page.health", group: "diag", page: health },
  { id: "logs", title: "page.logs", group: "diag", page: logs },
  { id: "facts", title: "page.facts", group: "diag", page: facts },
  { id: "doc", title: "page.doc", group: "diag", page: doc },
];

const ALIAS = { overview: "health" };
const THEME_CYCLE = ["auto", "dark", "light"];

const app = document.getElementById("app");
const shell = document.getElementById("shell");
const sidebar = document.getElementById("sidebar");
const nav = document.getElementById("nav");
const navToggle = document.getElementById("nav-toggle");
const navBackdrop = document.getElementById("nav-backdrop");
const topVer = document.getElementById("top-ver");
const statusEl = document.getElementById("status");
const themePick = document.getElementById("theme-pick");
const langPick = document.getElementById("lang-pick");
const login = document.getElementById("login");
const loginForm = document.getElementById("login-form");
const loginError = document.getElementById("login-error");
const loginTransport = document.getElementById("login-transport");
const passwordInput = document.getElementById("password");
const change = document.getElementById("change");
const changeForm = document.getElementById("change-form");
const changeError = document.getElementById("change-error");
const curInput = document.getElementById("cur");
const newInput = document.getElementById("new");
const againInput = document.getElementById("again");
const footLine = document.getElementById("foot-line");

const badgeState = ui.h("span", { class: "badge" });
const ageState = ui.h("span", { class: "small muted" });
const badgeHealth = ui.h("span", { class: "badge" });
const ageHealth = ui.h("span", { class: "small muted" });
const agesWrap = ui.h("span", { class: "status-ages" }, badgeState, ageState, badgeHealth, ageHealth);
const badgeOverall = ui.h("button", {
  type: "button",
  class: "badge badge-link",
  onclick: () => memory.go("health"),
});

let snap = null;
let csrf = "";
let view = null;
let mounted = "";
let lastBoot = "";
let busy = false;
let pendingForce = false;
let needChange = false;
let paints = 0;
let lastPaint = 0;
let drawerOpen = false;

const colorQuery = typeof window.matchMedia === "function"
  ? window.matchMedia("(prefers-color-scheme: light)")
  : null;

function resolvedTheme(pref) {
  if (pref === "light" || pref === "dark") return pref;
  return colorQuery && colorQuery.matches ? "light" : "dark";
}

function themeLabel(pref) {
  if (pref === "dark") return t("theme.dark");
  if (pref === "light") return t("theme.light");
  return t("theme.auto");
}

function applyTheme() {
  const pref = memory.theme();
  document.documentElement.dataset.colorMode = resolvedTheme(pref);
  if (themePick) themePick.textContent = themeLabel(pref);
}

function setDrawer(open) {
  drawerOpen = Boolean(open);
  sidebar.classList.toggle("open", drawerOpen);
  navBackdrop.classList.toggle("hidden", !drawerOpen);
  navToggle.setAttribute("aria-expanded", drawerOpen ? "true" : "false");
}

function setBadge(el, value, text) {
  const w = String(value || "unknown");
  const cls = el === badgeOverall ? "badge badge-link v-" + w : "badge v-" + w;
  if (el.className !== cls) el.className = cls;
  const next = text === undefined || text === null ? word("state", w) : text;
  if (el.textContent !== next) el.textContent = next;
}

function routeId() {
  const { name } = memory.parseHash();
  const id = ALIAS[name] || name;
  return PAGES.some((p) => p.id === id) ? id : "home";
}

function buildNav() {
  nav.replaceChildren();
  for (const group of GROUPS) {
    const wrap = ui.h("div", { class: "navgroup" },
      ui.h("span", { class: "navlabel", text: t(group.label) }));
    for (const page of PAGES.filter((p) => p.group === group.id)) {
      wrap.append(ui.h("a", {
        href: "#/" + page.id,
        "data-page": page.id,
        onclick: () => setDrawer(false),
      }, t(page.title)));
    }
    nav.append(wrap);
  }
  markActive();
}

function buildLang() {
  const list = i18n.langs();
  const want = list.map((l) => l.code + (l.active ? "*" : "")).join("|");
  if (langPick.dataset.list === want) return;
  langPick.dataset.list = want;
  langPick.replaceChildren(...list.map((l) =>
    ui.h("option", { value: l.code, selected: l.active ? "selected" : null }, l.name)));
  langPick.value = i18n.lang();
}

function markActive() {
  const current = routeId();
  for (const link of nav.querySelectorAll("a[data-page]")) {
    const on = link.dataset.page === current;
    link.classList.toggle("active", on);
    if (on) link.setAttribute("aria-current", "page");
    else link.removeAttribute("aria-current");
  }
}

function makeCtx(id, params) {
  return {
    snap,
    csrf,
    api,
    ui,
    route: id,
    params,
    refresh: () => refresh(true),
    go: (name, next) => memory.go(name, next),
  };
}

async function mountRoute(params) {
  const id = routeId();
  const entry = PAGES.find((p) => p.id === id);
  if (params && params.has("q") && id === "facts") {
    memory.set("facts.filter", params.get("q"));
  }
  if (typeof view === "object" && view && typeof view.destroy === "function") view.destroy();
  const ctx = makeCtx(id, params);
  view = entry.page.mount(ctx);
  mounted = id;
  app.replaceChildren(view.root);
  paints += 1;
  lastPaint = Date.now();
  markActive();
  if (view.update) await view.update(ctx);
  const y = memory.scrollFor(id);
  requestAnimationFrame(() => window.scrollTo(0, y));
}

async function updatePage() {
  if (!view || !view.update) return;
  await view.update(makeCtx(mounted, null));
  lastPaint = Date.now();
}

function pillLine() {
  if (!snap) return;
  const fresh = snap.freshness || {};
  setBadge(badgeState, fresh.state === "ok" ? "fresh" : fresh.state || "unknown");
  ageState.textContent = t("pill.state", { age: i18n.age(snap.state ? snap.state.age_ms : -1) });
  setBadge(badgeHealth, fresh.health === "ok" ? "fresh" : fresh.health || "unknown");
  ageHealth.textContent = t("pill.health", { age: i18n.age(snap.health ? snap.health.age_ms : -1) });
  const overall = snap.health && snap.health.doc ? snap.health.doc.overall : "unknown";
  setBadge(badgeOverall, overall, t("pill.overall", { state: word("state", overall) }));
  const ver = snap.release && snap.release.version ? String(snap.release.version) : "";
  if (topVer.textContent !== ver) topVer.textContent = ver;
}

function foot() {
  const doc = snap && snap.state ? snap.state.doc : null;
  const facts = doc && doc.facts ? doc.facts : {};
  const slot = facts["system.slot"];
  const from = facts["system.fallback_from"];
  const slotLine = !slot ? "" :
    (from && from !== "none") ? t("foot.slotFallback", { slot, peer: from }) :
    (facts["system.slot_pending"] === "trial") ? t("foot.slotTrial", { slot }) :
    t("foot.slot", { slot });
  footLine.textContent = t("foot.line", {
    version: (snap.release && snap.release.version) ? String(snap.release.version) : "?",
    generation: doc ? doc.generation : "?",
    boot: doc ? String(doc.boot_id || "?").slice(0, 8) : "?",
    sessions: snap.web ? snap.web.sessions : "?",
    slot: slotLine,
  });
}

async function refresh(force) {
  if (busy) {
    /* A forced refresh is the one that hides the login form: never drop it. */
    if (force) pendingForce = true;
    return;
  }
  busy = true;
  const hadSession = snap !== null;
  let res;
  try {
    res = await api.snapshot();
  } finally {
    busy = false;
  }
  if (pendingForce) {
    /* A forced refresh arrived while this one was in flight. It runs first and
     * this answer is dropped: it went out before the session it would judge. */
    pendingForce = false;
    await refresh(true);
    return;
  }
  if (res.status === 401) {
    /* Only a request that went out with a session can report one lost: a poll
     * issued from the login form must not clear a session that landed meanwhile. */
    if (!hadSession && snap !== null) return;
    snap = null;
    showLogin(true);
    return;
  }
  if (res.status === 403) {
    const err = (res.data && res.data.error) || {};
    if (err.code === "password_change_required") {
      snap = null;
      if (!needChange) await beginChange();
      return;
    }
  }
  if (res.status !== 200 || !res.data) {
    setBadge(badgeState, "unknown", t("status.unreachable"));
    return;
  }
  snap = res.data;
  csrf = res.data.csrf || csrf;
  needChange = false;
  change.classList.add("hidden");
  showLogin(false);
  pillLine();
  const doc = snap.state ? snap.state.doc : null;
  const boot = doc ? String(doc.boot_id || "") : "";
  const wantRoute = routeId();
  if (force || boot !== lastBoot || !view || mounted !== wantRoute) {
    lastBoot = boot;
    await mountRoute();
  } else {
    await updatePage();
  }
  foot();
  if (doc && doc.generation !== undefined) {
    api.render(doc.generation, csrf).catch(() => {});
  }
}

function showLogin(on) {
  login.classList.toggle("hidden", !on);
  shell.classList.toggle("hidden", on || needChange);
  navToggle.classList.toggle("hidden", shell.classList.contains("hidden"));
  if (on) {
    setDrawer(false);
    needChange = false;
    change.classList.add("hidden");
    badgeState.textContent = "";
    badgeHealth.textContent = "";
    badgeOverall.textContent = "";
    ageState.textContent = "";
    ageHealth.textContent = "";
    topVer.textContent = "";
    if (view) {
      if (typeof view.destroy === "function") view.destroy();
      view = null;
      mounted = "";
      app.replaceChildren();
    }
    passwordInput.focus();
  }
}

function showChange(on) {
  change.classList.toggle("hidden", !on);
  shell.classList.toggle("hidden", on || !login.classList.contains("hidden"));
  navToggle.classList.toggle("hidden", shell.classList.contains("hidden"));
  if (on) {
    setDrawer(false);
    needChange = true;
    login.classList.add("hidden");
    if (view) {
      if (typeof view.destroy === "function") view.destroy();
      view = null;
      mounted = "";
      app.replaceChildren();
    }
    curInput.focus();
  }
}

async function beginChange() {
  const res = await api.session();
  if (res.status === 200 && res.data) {
    csrf = res.data.csrf || csrf;
    if (!res.data.must_change) {
      needChange = false;
      await refresh(true);
      return;
    }
  }
  showChange(true);
}

themePick.addEventListener("click", () => {
  const cur = memory.theme();
  const next = THEME_CYCLE[(THEME_CYCLE.indexOf(cur) + 1) % THEME_CYCLE.length];
  memory.setTheme(next);
  applyTheme();
});

if (colorQuery && typeof colorQuery.addEventListener === "function") {
  colorQuery.addEventListener("change", () => {
    if (memory.theme() === "auto") applyTheme();
  });
}

navToggle.addEventListener("click", () => setDrawer(!drawerOpen));
navBackdrop.addEventListener("click", () => setDrawer(false));

langPick.addEventListener("change", () => {
  i18n.setLang(langPick.value).catch((err) => {
    console.log("v5web: language switch failed: " + err);
  });
});

i18n.onChange(async () => {
  buildNav();
  buildLang();
  applyTheme();
  if (!snap) return;
  pillLine();
  foot();
  try {
    await mountRoute(memory.parseHash().params);
  } catch (err) {
    console.log("v5web: route failed after a language switch: " + err);
  }
});

loginForm.addEventListener("submit", async (ev) => {
  ev.preventDefault();
  loginError.textContent = "";
  const pw = passwordInput.value;
  if (!pw) return;
  const res = await api.login(pw);
  passwordInput.value = "";
  if (res.status === 200) {
    csrf = (res.data && res.data.csrf) || csrf;
    if (res.data && res.data.must_change) {
      await beginChange();
      return;
    }
    await refresh(true);
  } else {
    const err = (res.data && res.data.error) || {};
    loginError.textContent = ui.errLine(err.code || "login_failed", err.message);
  }
});

changeForm.addEventListener("submit", async (ev) => {
  ev.preventDefault();
  changeError.textContent = "";
  const cur = curInput.value;
  const next = newInput.value;
  if (next !== againInput.value) {
    changeError.textContent = t("change.mismatch");
    return;
  }
  const res = await api.changePassword(cur, next, csrf);
  if (res.status === 204) {
    curInput.value = "";
    newInput.value = "";
    againInput.value = "";
    needChange = false;
    showChange(false);
    await refresh(true);
    return;
  }
  const err = (res.data && res.data.error) || {};
  changeError.textContent = ui.errLine(err.code || "change_failed", err.message);
  if (res.status === 403 && err.code === "wrong_password") {
    curInput.value = "";
    curInput.focus();
  }
});

window.addEventListener("hashchange", () => {
  if (mounted) memory.rememberScroll(mounted, window.scrollY);
  setDrawer(false);
  if (!snap) return;
  const { params } = memory.parseHash();
  mountRoute(params).catch((err) => {
    console.log("v5web: route failed: " + err);
  });
});

document.addEventListener("visibilitychange", () => {
  if (!document.hidden && snap) refresh(false);
});

document.addEventListener("keydown", (ev) => {
  if (ev.key === "Escape" && drawerOpen) {
    setDrawer(false);
    return;
  }
  if (ev.key === "/" && document.activeElement === document.body) {
    const input = document.querySelector("input[data-filter]");
    if (input) {
      ev.preventDefault();
      input.focus();
    }
  }
});

function instrument() {
  const state = memory.snapshot();
  return {
    route: mounted,
    lang: i18n.lang(),
    theme: document.documentElement.dataset.colorMode || "dark",
    missing: i18n.missing(),
    paints,
    painted_ms_ago: lastPaint ? Date.now() - lastPaint : -1,
    regionUpdates: stats.updates,
    regionSkips: stats.skips,
    scrollY: window.scrollY,
    focus: document.activeElement && document.activeElement.id
      ? document.activeElement.id
      : document.activeElement && document.activeElement.tagName || "",
    state,
  };
}

Object.defineProperty(window, "__v5web", {
  value: {
    snapshot: instrument,
    get route() { return mounted; },
    get lang() { return i18n.lang(); },
    get theme() { return document.documentElement.dataset.colorMode || "dark"; },
    get missing() { return i18n.missing(); },
    get paints() { return paints; },
    get regionUpdates() { return stats.updates; },
    get regionSkips() { return stats.skips; },
    get scrollY() { return window.scrollY; },
    get state() { return memory.snapshot(); },
  },
});

async function start() {
  applyTheme();
  await i18n.boot();
  buildNav();
  buildLang();
  applyTheme();
  if (location.protocol === "http:") loginTransport.classList.remove("hidden");
  statusEl.append(agesWrap, badgeOverall);
  await refresh(true);
  setInterval(() => {
    /* The poll keeps a signed-in page fresh. On the login form it would be a
     * 401 a second, and one issued before a sign-in can outlive it. */
    if (!snap || busy || needChange || document.hidden) return;
    refresh(false);
  }, 1000);
  if (new URLSearchParams(location.search).has("selftest")) {
    let n = 0;
    const tick = () => {
      n += 1;
      console.log("v5web selftest " + JSON.stringify(instrument()));
      if (n < 7) setTimeout(tick, 10000);
    };
    setTimeout(tick, 2000);
  }
}

start();
