/* Uplink: the wired link - its address and its login - then what the box
 * decided with it.
 *
 * The first card is the v5.control.v1 domain "uplink": one document, the
 * link's (ADR-0054), with two halves, saved in one POST. A change of the
 * address is applied as a trial the operator confirms (ADR-0055): the page
 * says what is at stake before it sends, then shows the trial and counts its
 * window down from the shell's own poll, with keep and undo. Everything under
 * the egress plan is read-only: the path and the routes are the box's own
 * answer, and this page does not compute one. */
import { h, details, pageHeader, box, tableWrap } from "../ui.js";
import { tableRegion, text } from "../view.js";
import { t, word, ageAgo, date, errText, lang } from "../i18n/index.js";

/* ---- the link (ADR-0054): one document, two halves ------------------------- */
const LINK = "uplink";
const ADDRESS_MODES = ["none", "dhcp", "static"];
/* The manifest's field types this page can edit. One it has never heard of is
 * shown as it is and left alone, as an unknown fact is. */
const FIELD_TYPES = ["string", "password", "integer", "boolean", "enum"];

/* The same JSON value, whatever order the keys came in: the form's document
 * and the box's are compared by this, never by their text. */
function sameJson(a, b) {
  if (a === b) return true;
  if (a === null || b === null || typeof a !== "object" || typeof b !== "object") return false;
  if (Array.isArray(a) !== Array.isArray(b)) return false;
  const ka = Object.keys(a).sort();
  const kb = Object.keys(b).sort();
  return ka.length === kb.length && ka.every((k, i) => k === kb[i] && sameJson(a[k], b[k]));
}

/* The view body's link: body.data.links.wan. */
function wanOf(body) {
  const d = body && body.data && body.data.links ? body.data.links.wan : null;
  return d && typeof d === "object" ? d : null;
}

/* The address's mode in the page's words; a mode this page does not know is
 * shown as the box sent it. */
function modeText(mode) {
  const m = mode ? mode : "none";
  return ADDRESS_MODES.indexOf(m) >= 0 ? word("addr", m) : String(m);
}

/* An address half, in a sentence: the mode, and what static adds. */
function addressText(a) {
  const mode = a && a.mode ? a.mode : "none";
  if (mode !== "static") return modeText(mode);
  return modeText(mode) + " " + a.address + "/" + String(a.prefix) +
    (a.gateway ? " " + t("wan.addr.via") + " " + a.gateway : "");
}

/* The listing's package for a plugin login, by id. */
function packageOf(listing, id) {
  const list = listing && Array.isArray(listing.plugins) ? listing.plugins : [];
  return list.find((p) => p && p.id === id) || null;
}

/* The halves a write moved, in the page's words. The ledger keeps them as the
 * engine's JSON items (`"address","login"`), an answer as a list; a write that
 * failed before it moved anything is a dash. */
function halvesText(changed) {
  const list = Array.isArray(changed) ? changed
    : String(changed === undefined || changed === null ? "" : changed)
      .split(",").map((x) => x.trim().replace(/^"+|"+$/g, "")).filter((x) => x && x !== "-");
  const names = list.map((half) => (half === "address" ? t("wan.link.address")
    : half === "login" ? t("wan.link.login") : half));
  return names.length ? names.join(", ") : t("common.none");
}

/* A field's label in the page's language: the manifest's own words, never
 * markup. A Chinese page shows label.zh when there is one (the plugin design,
 * section 2). */
function labelOf(field) {
  const l = field.label;
  if (l && typeof l === "object") return l[lang()] || l[lang().split("-")[0]] || l.en || field.key;
  return field.key;
}

function fieldSig(field, settings, secret) {
  return JSON.stringify([field, settings === undefined ? null : settings, secret]);
}

export function buildLinkCard(ctx) {
  /* The form is built once and a poll never rebuilds it; the document is
   * adopted only while nothing here is dirty, because a half-typed address is
   * the operator's, not the poll's. */
  let base = null;            /* the document in force, as the view gives it */
  let dflt = null;            /* the image default's link: what a reset returns to */
  let listing = null;         /* the owner's listing of its packages */
  let secrets = {};           /* which password files are set */
  let listed = null;          /* the listing's signature: rebuilt only when it moves */
  let shown = null;           /* the plugin whose fields are on the screen */
  let trial = null;           /* the view's trial, while its record stands */
  let ending = false;         /* the trial is on its way out, from what this page saw */
  let readopt = false;        /* the document in force is not the one the form was built from */
  let dirty = false;          /* edited here and not saved */
  let loginDirty = false;     /* ... in the login half */
  let busy = false;
  let armed = null;           /* "save" or "reset": the stake was said; the next click sends */

  const aMode = h("select", {});
  const aAddr = h("input", { type: "text", size: "15", spellcheck: "false" });
  const aPrefix = h("input", { type: "number", min: "8", max: "30", step: "1", size: "3" });
  const aGateway = h("input", { type: "text", size: "15", spellcheck: "false" });
  const aDns = h("input", { type: "text", size: "30", spellcheck: "false" });
  const aMtu = h("input", { type: "number", min: "576", max: "9000", step: "1", size: "5" });
  /* The cadence, empty, is the owner's own default: the page does not know
   * that number, and sends nothing for it rather than copying one. */
  const cadence = h("input", { type: "number", min: "30", max: "3600", step: "1", size: "6",
    placeholder: t("wan.cadence.default") });
  const login = h("select", {});
  const fields = h("div", { class: "fields" });
  const liveLine = text("");
  const lastLine = text("");
  const whyLine = text("");
  const ctlMsg = text("");
  const stake = text("");
  const trialLine = text("");
  const keepBtn = h("button", { type: "button", class: "primary", text: t("wan.trial.keep"), onclick: () => answer(true) });
  const undoBtn = h("button", { type: "button", class: "ghost", text: t("wan.trial.undo"), onclick: () => answer(false) });
  const trialBox = h("div", { class: "flash flash-warn", hidden: "hidden" },
    h("div", { class: "flash-main" },
      h("p", { class: "flash-body" }, trialLine.node)),
    h("div", { class: "row" }, keepBtn, undoBtn));

  const saveBtn = h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: save });
  const staticBox = h("span", { class: "row" });
  const advanced = details(t("wan.link.advanced"),
    h("div", { class: "row" },
      h("label", { text: t("wan.addr.dns") }), aDns,
      h("label", { text: t("wan.addr.mtu") }), aMtu));
  const form = h("fieldset", {},
    h("div", { class: "row" },
      h("label", { text: t("wan.link.address") }), aMode, staticBox),
    advanced,
    h("div", { class: "row" },
      h("label", { text: t("wan.link.login") }), login,
      h("label", { text: t("wan.link.cadence") }), cadence),
    fields,
    h("div", { class: "row" },
      saveBtn,
      h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: reset })));

  let inputs = [];            /* [key, type, control, the value the box holds] in the manifest's order */

  function markDirty(loginHalf) {
    if (loginHalf) loginDirty = true;
    if (!dirty) {
      dirty = true;
      armed = null;
      stake.set("");
      saveBtn.textContent = t("ctl.save");
      ctlMsg.set(t("ctl.dirty"));
    }
  }

  for (const el of [aMode, aAddr, aPrefix, aGateway, aDns, aMtu]) {
    el.addEventListener("input", () => markDirty(false));
    el.addEventListener("change", () => markDirty(false));
  }
  for (const el of [cadence, login]) {
    el.addEventListener("input", () => markDirty(true));
    el.addEventListener("change", () => markDirty(true));
  }
  aMode.addEventListener("change", paintMode);
  login.addEventListener("change", () => {
    paintFields(true);
    paintCadence();
  });

  /* Static's three facts, and the closed advanced box, only for static. */
  function paintMode() {
    const on = aMode.value === "static";
    staticBox.replaceChildren();
    if (on) {
      staticBox.append(
        aAddr, h("span", { text: "/" }), aPrefix,
        h("label", { text: t("wan.addr.gateway") }), aGateway);
    }
    advanced.hidden = !on;
  }

  /* The cadence is a listed package's: none and a package this page cannot
   * show have none to edit. */
  function paintCadence() {
    const pkg = packageOf(listing, login.value);
    cadence.disabled = !(pkg && pkg.ok);
  }

  /* The login choice: none, then every package the owner lists. One the owner
   * refuses is listed, greyed, with its reason. */
  function paintLogin(view) {
    const l = view.plugins === undefined ? null : view.plugins;
    const list = l && Array.isArray(l.plugins) ? l.plugins : [];
    const chosen = base && base.login.mode === "plugin" ? base.login.plugin : null;
    const listedOk = chosen !== null && list.some((p) => p && p.id === chosen && p.ok);
    const sig = JSON.stringify([l ? !!l.more : null, chosen !== null && !listedOk ? chosen : null,
      list.map((p) => [p.id, p.ok, p.name, p.version, p.reason])]);
    if (sig === listed) return;
    const keep = login.value;
    listed = sig;
    listing = l;
    login.replaceChildren(h("option", { value: "none" }, t("wan.login.none")));
    for (const p of list) {
      login.append(h("option", { value: p.id, disabled: p.ok ? null : "disabled" },
        p.name + (p.version && p.version !== "-" ? " " + p.version : "") +
          (p.ok ? "" : " (" + t("wan.login.refused", { reason: p.reason || "?" }) + ")")));
    }
    /* A package the document names and the owner does not list: kept as the
     * box sent it, so choosing another is the operator's act, not a poll's. */
    if (chosen !== null && !listedOk) {
      login.append(h("option", { value: chosen }, chosen));
    }
    if (l && l.more) login.append(h("option", { value: "", disabled: "disabled" }, t("wan.login.more")));
    login.value = keep;
  }

  /* The chosen package's fields, in the manifest's order. Rebuilt when the
   * package changes, or - with nothing dirty - when what they hold has moved. */
  function paintFields(force) {
    const which = login.value;
    const settings = which && base && base.login.mode === "plugin" && base.login.plugin === which
      ? base.login.settings || {} : {};
    const pkg = packageOf(listing, which);
    const list = pkg && pkg.ok && Array.isArray(pkg.fields) ? pkg.fields : [];
    const isSet = secrets[which] || {};
    const sig = JSON.stringify([which, list.map((f) => fieldSig(f, settings[f.key], isSet[f.key]))]);
    if (!force && sig === shown) return;
    shown = sig;
    fields.replaceChildren();
    inputs = [];
    for (const f of list) {
      if (!f || typeof f.key !== "string") continue;
      const value = settings[f.key];
      const known = FIELD_TYPES.indexOf(f.type) >= 0;
      let control;
      let note = null;
      if (!known) {
        control = h("input", { type: "text", readonly: "readonly", value: value === undefined ? "" : String(value) });
        note = h("span", { class: "muted small" }, t("wan.field.unknown", { type: String(f.type) }));
      } else if (f.type === "string") {
        control = h("input", { type: "text", maxlength: "256", spellcheck: "false",
          value: value === undefined ? (f.default === undefined ? "" : String(f.default)) : String(value) });
      } else if (f.type === "password") {
        /* Never filled in: an empty box leaves the secret's file as it is. */
        control = h("input", { type: "password", maxlength: "256", autocomplete: "new-password", value: "" });
        note = h("span", { class: "muted small" }, t(isSet[f.key] ? "wan.pwd.set" : "wan.pwd.unset"));
      } else if (f.type === "integer") {
        control = h("input", { type: "number", step: "1", min: f.min, max: f.max,
          value: value === undefined ? (f.default === undefined ? "" : String(f.default)) : String(value) });
      } else if (f.type === "boolean") {
        control = h("input", { type: "checkbox",
          checked: value === undefined ? !!f.default : value === true });
      } else {
        control = h("select", {}, ...(Array.isArray(f.values) ? f.values : []).map((v) =>
          h("option", { value: String(v), selected: String(value === undefined ? f.default : value) === String(v) ? "selected" : null }, String(v))));
      }
      control.addEventListener("input", () => markDirty(true));
      control.addEventListener("change", () => markDirty(true));
      inputs.push([f.key, f.type, control, value]);
      fields.append(h("div", { class: "row" },
        h("label", {}, labelOf(f), f.required ? h("b", { text: " *" }) : null, " ", control),
        note));
    }
  }

  /* The document in force, into the form. */
  function adopt(view) {
    const d = wanOf(view) || {};
    base = { enable: d.enable !== false, address: d.address || { mode: "none" }, login: d.login || { mode: "none" } };
    const dw = view.defaults && view.defaults.links ? view.defaults.links.wan : null;
    dflt = dw && typeof dw === "object"
      ? { enable: dw.enable !== false, address: dw.address || { mode: "none" }, login: dw.login || { mode: "none" } }
      : { enable: true, address: { mode: "none" }, login: { mode: "none" } };
    secrets = view.secrets || {};
    paintLogin(view);
    const a = base.address;
    aMode.replaceChildren(...ADDRESS_MODES.map((m) => h("option", { value: m }, modeText(m))));
    if (a.mode && ADDRESS_MODES.indexOf(a.mode) < 0) {
      /* A mode this page does not know: shown as the box sent it, kept unless
       * the operator chooses one of the three. */
      aMode.append(h("option", { value: a.mode, disabled: "disabled" }, String(a.mode)));
    }
    aMode.value = a.mode || "none";
    aAddr.value = a.address === undefined ? "" : String(a.address);
    aPrefix.value = a.prefix === undefined ? "" : String(a.prefix);
    aGateway.value = a.gateway === undefined ? "" : String(a.gateway);
    aDns.value = Array.isArray(a.dns) ? a.dns.join(" ") : "";
    aMtu.value = a.mtu === undefined ? "" : String(a.mtu);
    cadence.value = base.login.interval_s === undefined ? "" : String(base.login.interval_s);
    login.value = base.login.mode === "plugin" ? base.login.plugin : "none";
    loginDirty = false;
    paintMode();
    paintCadence();
    paintFields(true);
    dirty = false;
    armed = null;
    stake.set("");
    saveBtn.textContent = t("ctl.save");
  }

  /* What the form says, as the document's link. The login half is carried as
   * it is unless it was edited here - a package's settings this page cannot
   * show whole are the plugin's, never rewritten by a save of the address. The
   * address's metric is carried too, and only with an address: a link with
   * none carries no route. */
  function readForm() {
    const pa = base.address, pl = base.login;
    const address = {};
    if (aMode.value === "static") {
      address.mode = "static";
      address.address = aAddr.value.trim();
      address.prefix = Number(aPrefix.value);
      address.gateway = aGateway.value.trim();
      const dns = aDns.value.split(/[\s,]+/).filter(Boolean);
      if (dns.length) address.dns = dns;
      if (aMtu.value) address.mtu = Number(aMtu.value);
    } else {
      address.mode = aMode.value;
    }
    if (address.mode !== "none" && pa.metric !== undefined) address.metric = pa.metric;
    let loginDoc = pl;
    const pkg = packageOf(listing, login.value);
    if (loginDirty && login.value === "none") {
      loginDoc = { mode: "none" };
    } else if (loginDirty && pkg && pkg.ok) {
      const settings = {};
      for (const [key, type, control, was] of inputs) {
        if (FIELD_TYPES.indexOf(type) < 0) {
          if (was !== undefined) settings[key] = was;
        } else if (type === "password") {
          if (control.value) settings[key] = control.value;
        } else if (type === "integer") {
          if (control.value !== "") settings[key] = Math.round(Number(control.value));
        } else if (type === "boolean") {
          settings[key] = control.checked;
        } else if (!(type === "string" && control.value === "")) {
          settings[key] = control.value;
        }
      }
      loginDoc = { mode: "plugin", plugin: login.value, settings };
      if (cadence.value) loginDoc.interval_s = Math.round(Number(cadence.value));
    }
    return { enable: base.enable, address, login: loginDoc };
  }

  function validate(doc) {
    if (doc.address.mode === "static") {
      const a = doc.address;
      if (!a.address || !/^[0-9.]+$/.test(a.address)) return t("wan.needAddress");
      if (!(Number.isInteger(a.prefix) && a.prefix >= 8 && a.prefix <= 30)) return t("wan.needPrefix");
      if (!a.gateway || !/^[0-9.]+$/.test(a.gateway)) return t("wan.needGateway");
      if (a.dns && a.dns.length > 3) return t("wan.needDns");
      if (a.mtu !== undefined && !(Number.isInteger(a.mtu) && a.mtu >= 576 && a.mtu <= 9000)) return t("wan.needMtu");
    }
    if (doc.login.interval_s !== undefined &&
        !(Number.isInteger(doc.login.interval_s) && doc.login.interval_s >= 30 && doc.login.interval_s <= 3600)) {
      return t("wan.needCadence");
    }
    return "";
  }

  function paintLive(live) {
    if (!live) {
      liveLine.set(t("wan.liveNone"));
      return;
    }
    liveLine.set(t("wan.liveLine", {
      state: word("login", live.state || "unknown"),
      reason: live.reason || "-",
      age: ageAgo(live.state_age_ms),
      plan: live.plan === true ? t("common.yes") : live.plan === false ? t("common.no") : "-",
      tls: live.tls ? word("tls", live.tls) : "-",
    }));
  }

  function paintLast(last) {
    if (!last) {
      lastLine.set(t("wan.lastNone"));
      return;
    }
    const when = date(last.ts_ms ? Math.round(Number(last.ts_ms) / 1000) : 0);
    const params = {
      changed: halvesText(last.changed),
      result: last.result || "?",
      when: when || "-",
    };
    lastLine.set(last.reverted ? t("wan.lastLineReverted", params) : t("wan.lastLine", params));
  }

  /* The box's answer, in the box's words: a 400 carries the checker's own
   * sentence, and a 502 is the revert with its reason - never "saved". */
  function showResult(out) {
    const body = out.data || {};
    if (out.status === 200) {
      dirty = false;
      if (body.tentative === true) {
        trial = { changed: body.changed || [], confirm_by_s: body.confirm_by_s || 0, on_trial: null, previous: null };
        ctlMsg.set(t("wan.trial.opened"));
      } else if (body.applied === false || body.unchanged === true) {
        ctlMsg.set(t("ctl.unchanged"));
      } else {
        ctlMsg.set(t("ctl.applied", { changed: halvesText(body.changed) }));
      }
      /* No forced remount: the next poll adopts the document, and a remount
       * here would throw the box's own answer away. */
      return;
    }
    if (body.ok === false && body.reverted) {
      ctlMsg.set(t("ctl.reverted", { reason: body.reason || t("common.noDetail") }));
      return;
    }
    const err = body.error || {};
    ctlMsg.set(errText(err.code === undefined ? out.status : err.code, err.message));
  }

  async function save() {
    if (busy || trial) return;
    const doc = readForm();
    const fault = validate(doc);
    if (fault) {
      ctlMsg.set(fault);
      return;
    }
    /* What is at stake, said before the request: the address half is a trial,
     * and whoever reaches the box through this uplink loses that path until
     * it is confirmed (ADR-0055). One click says it; the next sends. */
    const moves = base ? !sameJson(doc.address, base.address) : false;
    if (moves && armed !== "save") {
      armed = "save";
      stake.set(t("wan.trial.stake"));
      saveBtn.textContent = t("wan.trial.arm");
      return;
    }
    armed = null;
    stake.set("");
    saveBtn.textContent = t("ctl.save");
    busy = true;
    ctlMsg.set(t("ctl.saving"));
    const out = await ctx.api.controlSave(LINK, { links: { wan: doc } }, ctx.csrf);
    busy = false;
    /* What is in force from now on is what was sent - the box's own form of
     * it arrives with the next poll. Until then the form is the operator's,
     * and a half carried "as it is" must be the one just saved, never the one
     * before it. */
    if (out.status === 200) base = doc;
    showResult(out);
  }

  async function reset() {
    if (busy || trial) return;
    /* The image default moves the address too: restoring it is the same trial. */
    if (base && !sameJson(base.address, dflt.address) && armed !== "reset") {
      armed = "reset";
      stake.set(t("wan.trial.stakeReset"));
      return;
    }
    armed = null;
    stake.set("");
    busy = true;
    ctlMsg.set(t("ctl.resetting"));
    const out = await ctx.api.controlReset(LINK, ctx.csrf);
    busy = false;
    if (out.status === 200) base = { enable: dflt.enable, address: dflt.address, login: dflt.login };
    showResult(out);
  }

  /* Keep the trial, or undo it now. Kept: the next poll shows the form again
   * and the message stays until the operator edits. Undone: the view says the
   * record is gone, and then the previous settings are what is in force. */
  async function answer(keep) {
    if (busy) return;
    busy = true;
    const out = await ctx.api.controlConfirm(LINK, keep, ctx.csrf);
    busy = false;
    const body = out.data || {};
    if (out.status === 200 && body.kept === true) {
      trial = null;
      ending = false;
      ctlMsg.set(t("wan.trial.kept"));
    } else if (out.status === 202) {
      ending = true;
      if (!trial) trial = { changed: [], confirm_by_s: 0, on_trial: null, previous: null };
      trial.confirm_by_s = 0;
      ctlMsg.set(t("wan.trial.undoing"));
    } else {
      const err = body.error || {};
      ctlMsg.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }
  }

  /* A trial, while its record stands: the two addresses and the window, from
   * the view; the count itself is the view's, read again at every poll. A
   * record whose window is over is an undo on its way. */
  function paintTrial(view) {
    const tr = view && view.trial ? view.trial : null;
    if (!tr) {
      if (trial && ending) {
        ctlMsg.set(t("wan.trial.undone"));
        /* The form still holds what was tried, not what is in force again. */
        readopt = true;
      }
      trial = null;
      ending = false;
      trialBox.hidden = true;
      form.disabled = false;
      return;
    }
    trial = tr;
    trialBox.hidden = false;
    form.disabled = true;
    if (!(Number(tr.confirm_by_s) > 0)) {
      ending = true;
      trialLine.set(t("wan.trial.undoing"));
      return;
    }
    const n = Number(tr.confirm_by_s);
    const movesAddress = !Array.isArray(tr.changed) || tr.changed.indexOf("address") >= 0;
    trialLine.set(movesAddress
      ? t("wan.trial.on", { n, on: addressText(tr.on_trial), back: addressText(tr.previous) })
      : t("wan.trial.onLogin", { n }));
  }

  const node = box(t("wan.link.title"), {},
    h("p", { class: "muted small" }, t("wan.link.intro")),
    trialBox,
    form,
    h("p", { class: "small warn" }, stake.node),
    h("p", { class: "small muted" }, liveLine.node),
    h("p", { class: "small muted" }, lastLine.node),
    h("p", { class: "small muted" }, whyLine.node),
    h("p", { class: "small muted" }, ctlMsg.node),
    h("p", { class: "muted small" }, t("wan.link.install")));

  return {
    node,
    async update(view) {
      if (view.status === 200 && view.data) {
        paintLive(view.data.live);
        paintLast(view.data.last);
        whyLine.set(view.data.why ? t("ctl.why", { why: view.data.why }) : "");
        paintLogin(view.data);
        /* The document in force, while nothing here is the operator's and no
         * trial stands. On the first poll that is the trial's own document: a
         * page opened inside a trial shows it, disabled, with what a keep or
         * an undo means beside it. */
        if (!dirty && !trial) {
          const d = wanOf(view.data);
          if (d && (readopt || !base || !sameJson(d, { enable: base.enable, address: base.address, login: base.login }))) {
            adopt(view.data);
            readopt = false;
          }
        }
        paintTrial(view.data);
      } else {
        const why = (view.data && view.data.error && view.data.error.message) || view.status;
        ctlMsg.set(t("ctl.unreadable", { why }));
      }
    },
  };
}

/* ---- what the box decided: read-only --------------------------------------- */
function addressItems(net) {
  const addrs = (net && net.data && net.data.state && net.data.state.addresses) || [];
  return addrs.map((a) => ({
    key: a.interface + "/" + a.address,
    sig: [a.address, a.prefix].join("/"),
    cells: [a.interface, a.address, String(a.prefix)],
  }));
}

function routeItems(net) {
  const routes = (net && net.data && net.data.state && net.data.state.routes) || [];
  return routes.slice(0, 30).map((r) => ({
    key: [r.table, r.dst, r.gateway, r.dev].join("|"),
    sig: [r.dst, r.gateway, r.dev, r.metric].join("|"),
    cells: [r.table, r.dst, r.gateway || "-", r.dev || "-", String(r.metric === undefined ? "" : r.metric)],
  }));
}

/* The link's two settings, for the Home page's list: the address's mode and
 * the login's name, in the page's words. */
export function linkSettings(view) {
  const body = view && view.status === 200 ? view.data : null;
  const d = wanOf(body);
  if (!d) return null;
  const a = d.address || { mode: "none" };
  const l = d.login || { mode: "none" };
  let who = t("wan.login.none");
  if (l.mode === "plugin") {
    const pkg = packageOf(body.plugins, l.plugin);
    who = pkg ? pkg.name : (l.plugin || "?");
  }
  return [modeText(a.mode), who];
}

export default {
  mount(ctx) {
    const facts = text();
    const link = buildLinkCard(ctx);

    /* ---- the egress plan (ADR-0032): five modes over the two exits ------- *
     * The card is the v5.control.v1 domain "wan". The document is one key=value
     * file that the boot script and v5netd both read; the applier hands the
     * wired default back to S36wan when a mode change needs it, pokes the
     * daemon and waits for the mode the daemon reports. */
    const EGRESS = "wan";
    const eMode = h("select", {},
      h("option", { value: "cellular_only" }, t("wan.mode.cellOnly")),
      h("option", { value: "cellular_preferred" }, t("wan.mode.cellPref")),
      h("option", { value: "ethernet_only" }, t("wan.mode.ethOnly")),
      h("option", { value: "ethernet_preferred" }, t("wan.mode.ethPref")),
      h("option", { value: "split" }, t("wan.mode.split")));
    const eWeight = h("input", { type: "number", min: "5", max: "95", step: "5", size: "4" });
    const eMsg = text("");
    const eLive = text("");
    const eWhy = text("");
    let eLoaded = false;
    let eBase = "";
    let eDirty = false;
    let eBusy = false;

    function eMark() {
      if (eDirty) return;
      eDirty = true;
      eMsg.set(t("ctl.dirty"));
    }
    eMode.addEventListener("change", eMark);
    eWeight.addEventListener("input", eMark);
    eWeight.addEventListener("change", eMark);

    function eSig(data) {
      return JSON.stringify(data || null);
    }

    function eAdopt(data) {
      const d = data || {};
      eMode.value = d.mode || "cellular_preferred";
      eWeight.value = String(d.weight === undefined ? 50 : d.weight);
      eBase = eSig(d);
      eDirty = false;
      eLoaded = true;
    }

    function ePaintLive(live) {
      if (!live) {
        eLive.set(t("wan.egressNone"));
        return;
      }
      const eg = live.egress || {};
      eLive.set(t("wan.egressLine", {
        path: live.path || "-",
        mode: eg.mode || "-",
        split: eg.split ? t("common.yes") : t("common.no"),
        weight: eg.weight === undefined ? "-" : String(eg.weight),
        converged: live.converged ? t("common.yes") : t("common.no"),
      }));
    }

    function eAccept(out) {
      const body = out.data || {};
      if (out.status === 200) {
        eDirty = false;
        if (body.applied === false || body.unchanged === true) {
          eMsg.set(t("ctl.unchanged"));
        } else {
          const changed = Array.isArray(body.changed) && body.changed.length
            ? body.changed.join(", ") : t("common.none");
          eMsg.set(t("ctl.applied", { changed }));
        }
        const v = body.verify || {};
        if (v.ok === true) {
          eMsg.set(t("wan.egressApplied", {
            mode: v.mode || "?", wire: v.wire_default ? t("common.yes") : t("common.no"),
          }));
        }
        return;
      }
      if (body.ok === false && body.reverted) {
        eMsg.set(t("ctl.reverted", { reason: body.reason || t("common.noDetail") }));
        return;
      }
      const err = body.error || {};
      eMsg.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    async function eSave() {
      if (eBusy) return;
      const weight = Number(eWeight.value);
      if (eMode.value === "split" && !(weight >= 5 && weight <= 95)) {
        eMsg.set(t("wan.egressWeight"));
        return;
      }
      eBusy = true;
      eMsg.set(t("ctl.saving"));
      const out = await ctx.api.controlSave(EGRESS, {
        mode: eMode.value,
        weight: Number.isFinite(weight) ? Math.round(weight) : 50,
      }, ctx.csrf);
      eBusy = false;
      eAccept(out);
    }

    async function eReset() {
      if (eBusy) return;
      eBusy = true;
      eMsg.set(t("ctl.resetting"));
      const out = await ctx.api.controlReset(EGRESS, ctx.csrf);
      eBusy = false;
      eAccept(out);
    }

    const egress = box(t("wan.egressTitle"), {},
      h("p", { class: "muted small" }, t("wan.egressIntro")),
      h("div", { class: "row" },
        h("label", { text: t("wan.egressMode") }), eMode,
        h("label", { text: t("wan.egressShare") }), eWeight,
        h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: eSave }),
        h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: eReset })),
      h("p", { class: "small muted" }, eLive.node),
      h("p", { class: "small muted" }, eWhy.node),
      h("p", { class: "small muted" }, eMsg.node));

    const addresses = tableRegion(
      [t("net.col.interface"), t("net.col.address"), t("net.col.prefix")],
      (c) => addressItems(c.__net));
    const routes = tableRegion(
      [t("net.col.table"), t("net.col.destination"), t("net.col.gateway"),
        t("net.col.device"), t("net.col.metric")],
      (c) => routeItems(c.__net));
    const root = h("div", {},
      pageHeader(t("wan.title"), facts.node),
      link.node,
      egress,
      box(t("wan.linksTitle"), {},
        tableWrap(addresses.node),
        h("h3", { text: t("wan.routes") }),
        tableWrap(routes.node)));
    return {
      root,
      async update(c) {
        const net = await c.api.net();
        c.__net = net;
        const status = net && net.data ? net.data.status || {} : {};
        const doc = c.snap.state && c.snap.state.doc ? c.snap.state.doc : null;
        const f = (doc && doc.facts) || {};
        facts.set(t("wan.line", {
          path: f["network.path"] === undefined ? word("state", "unknown") : f["network.path"],
          converged: status.converged === true ? t("common.yes") : t("common.no"),
          probe: word("probe", status.probe
            ? (status.probe.ok === true ? "ok" : status.probe.ok === false ? "lost" : "reported")
            : "na"),
          generation: status.generation || 0,
          age: ageAgo(c.snap.state ? c.snap.state.age_ms : -1),
        }));
        await link.update(await c.api.controlView(LINK));
        const ev = await c.api.controlView(EGRESS);
        if (ev.status === 200 && ev.data) {
          ePaintLive(ev.data.live);
          eWhy.set(ev.data.why ? t("ctl.why", { why: ev.data.why }) : "");
          if (!eDirty && (!eLoaded || eSig(ev.data.data) !== eBase)) eAdopt(ev.data.data);
        } else {
          const why = (ev.data && ev.data.error && ev.data.error.message) || ev.status;
          eMsg.set(t("ctl.unreadable", { why }));
        }
        addresses.update(c);
        routes.update(c);
      },
    };
  },
};
