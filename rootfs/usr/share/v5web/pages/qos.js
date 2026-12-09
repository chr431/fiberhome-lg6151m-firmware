/* QoS: one limit for the whole path, or a rate per port.
 *
 * The control card is the v5.control.v1 domain "qos". The document is v5.qos.v1;
 * v5qos - the owner - judges it, applies one pass with tc and prints the
 * kernel's own verdict, so "saved" and "in force" are one answer. The table
 * below is that verdict, read from /run/v5/qos.json: a fact value is bounded to
 * 192 bytes and a per-device answer is not, so the daemon writes the whole
 * answer as a file and the state plane keeps only net.qos_ok.
 *
 * The form is built once and a poll never rebuilds it - a half-typed limit is
 * the operator's. The mode decides which keys exist: the document refuses
 * lan_devices in aggregate and uplink/stage in per-device, so switching mode
 * drops the other shape's keys rather than posting a document that half-means
 * two things.
 */
import { h, pageHeader, box, tableWrap, badge, table } from "../ui.js";
import { region, text } from "../view.js";
import { t, word, ageAgo, errText } from "../i18n/index.js";

const DOMAIN = "qos";
const MAX_KBIT = 100000000;

/* A comma list is a list. A duplicate or a bad name is the parser's refusal to
 * make, not this page's silent fix. */
function names(value) {
  return String(value || "").split(",").map((s) => s.trim()).filter(Boolean);
}

function kbit(value) {
  const n = Number(value);
  return Number.isFinite(n) && n >= 0 ? Math.round(n) : NaN;
}

function roleWord(role) {
  if (role === "wan") return t("qos.role.wan");
  if (role === "stage") return t("qos.role.stage");
  return t("qos.role.lan");
}

function modeWord(mode) {
  return mode === "per-device" ? t("qos.word.perDevice") : t("qos.word.aggregate");
}

/* One verdict document, as the box printed it. Used twice: under the form for
 * this write's read-back, and on the read-only card for the daemon's last pass.
 * A plain table, not a table region: the caller is a region already. */
function verdictBody(state) {
  if (!state) return h("p", { class: "muted small", text: t("qos.noVerdict") });
  const rows = (state.devices || []).map((d) => [
    d.dev || "?",
    roleWord(d.role),
    badge(d.ok ? "ok" : "down", word("state", d.state)),
    d.want_kbit === undefined ? "-" : String(d.want_kbit),
    d.have_kbit === undefined || d.have_kbit < 0 ? "-" : String(d.have_kbit),
    d.mirror ? t("common.yes") : t("common.no"),
  ]);
  const doc = state.config ? t("qos.document", { path: state.config }) : "";
  return h("div", {},
    h("div", { class: "row" },
      badge(state.ok ? "ok" : "degraded",
        t(state.ok ? "qos.converged" : "qos.notConverged")),
      h("span", { class: "muted small" }, modeWord(state.mode) + " | " + doc)),
    table([t("qos.col.device"), t("qos.col.role"), t("qos.col.state"),
      t("qos.col.want"), t("qos.col.have"), t("qos.col.mirror")], rows));
}

export default {
  mount(ctx) {
    let base = null;
    let baseSig = "";
    let dirty = false;
    let loaded = false;
    let busy = false;
    let live = null;
    let proofState = null;

    const msg = text("");
    const why = text("");
    const lastLine = text("");
    const liveLine = text("");
    const stageLine = text(t("qos.stageValue", { stage: "ifb0" }));

    const enabled = h("input", { type: "checkbox" });
    const mode = h("select", {},
      h("option", { value: "aggregate" }, t("qos.mode.aggregate")),
      h("option", { value: "per-device" }, t("qos.mode.perDevice")));
    const uplink = h("select", {});
    const wan = h("input", { size: "24", spellcheck: "false" });
    const lan = h("input", { size: "24", spellcheck: "false" });
    const upload = h("input", { type: "number", min: "0", max: String(MAX_KBIT), step: "1", size: "8" });
    const download = h("input", { type: "number", min: "0", max: String(MAX_KBIT), step: "1", size: "8" });

    const aggregateRow = h("div", { class: "row" },
      h("label", { text: t("qos.uplink") }), uplink,
      h("span", { class: "muted small" }, stageLine.node));
    const perDeviceRow = h("div", { class: "row" },
      h("label", { text: t("qos.lanDevices") }), lan);
    const proof = region(() => verdictBody(proofState));
    const verdict = region(() => verdictBody(live));

    function shape() {
      const agg = mode.value === "aggregate";
      aggregateRow.hidden = !agg;
      perDeviceRow.hidden = agg;
    }

    /* The uplink may be "auto" or one of the devices the document names as the
     * path; the list is the document's, so a path the box cannot carry is not
     * offered as a choice. A value already in the document stays selectable. */
    function fillUplinks(want) {
      const list = ["auto"].concat(names(wan.value));
      const current = String(want === undefined || want === null ? uplink.value : want);
      if (current && current !== "auto" && list.indexOf(current) < 0) list.push(current);
      uplink.replaceChildren(...list.map((name) => h("option", { value: name },
        name === "auto" ? t("qos.uplinkAuto") : name)));
      uplink.value = list.indexOf(current) >= 0 ? current : "auto";
    }

    function markDirty() {
      if (dirty) return;
      dirty = true;
      msg.set(t("ctl.dirty"));
    }

    enabled.addEventListener("change", markDirty);
    upload.addEventListener("input", markDirty);
    download.addEventListener("input", markDirty);
    wan.addEventListener("input", () => { fillUplinks(); markDirty(); });
    lan.addEventListener("input", markDirty);
    uplink.addEventListener("change", markDirty);
    mode.addEventListener("change", () => { shape(); markDirty(); });

    function adopt(view) {
      const data = (view && view.data) || {};
      base = data;
      baseSig = JSON.stringify(data);
      enabled.checked = data.enabled === true;
      mode.value = data.mode === "per-device" ? "per-device" : "aggregate";
      upload.value = String(kbit(data.upload_kbit) || 0);
      download.value = String(kbit(data.download_kbit) || 0);
      wan.value = (Array.isArray(data.wan_devices) ? data.wan_devices : []).join(", ");
      lan.value = (Array.isArray(data.lan_devices) ? data.lan_devices : []).join(", ");
      fillUplinks(data.uplink || "auto");
      stageLine.set(t("qos.stageValue", { stage: data.stage || "ifb0" }));
      shape();
      dirty = false;
      loaded = true;
    }

    function showResult(out) {
      const body = out.data || {};
      if (out.status === 200) {
        dirty = false;
        if (body.applied === false || body.unchanged === true) {
          msg.set(t("ctl.unchanged"));
        } else {
          const changed = Array.isArray(body.changed) && body.changed.length
            ? body.changed.join(", ") : t("common.none");
          msg.set(t("ctl.applied", { changed }));
        }
        proofState = body.verify || null;
        proof.update(ctx, "proof:" + JSON.stringify(proofState));
        return;
      }
      if (body.ok === false && body.reverted) {
        msg.set(t("ctl.reverted", { reason: body.reason || t("common.noDetail") }));
        return;
      }
      const err = body.error || {};
      msg.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    async function save() {
      if (busy) return;
      if (!base) {
        msg.set(t("qos.noBase"));
        return;
      }
      const up = kbit(upload.value);
      const down = kbit(download.value);
      if (!Number.isFinite(up) || !Number.isFinite(down) || up > MAX_KBIT || down > MAX_KBIT) {
        msg.set(t("qos.needRate"));
        return;
      }
      /* Merge into the document the box sent: the keys this page does not edit
       * (aqm, burst_ms, the note) are the document's, not ours to drop. */
      const doc = Object.assign({}, base);
      doc.schema = "v5.qos.v1";
      doc.enabled = enabled.checked;
      doc.mode = mode.value;
      doc.upload_kbit = up;
      doc.download_kbit = down;
      doc.wan_devices = names(wan.value);
      if (doc.mode === "aggregate") {
        delete doc.lan_devices;
        doc.uplink = uplink.value || "auto";
        doc.stage = base.stage || "ifb0";
      } else {
        delete doc.uplink;
        delete doc.stage;
        doc.lan_devices = names(lan.value);
      }
      busy = true;
      msg.set(t("ctl.saving"));
      const out = await ctx.api.controlSave(DOMAIN, doc, ctx.csrf);
      busy = false;
      if (out.status === 200 && out.data && out.data.applied === true) {
        base = doc;
        baseSig = JSON.stringify(doc);
      }
      showResult(out);
    }

    async function reset() {
      if (busy) return;
      busy = true;
      msg.set(t("ctl.resetting"));
      const out = await ctx.api.controlReset(DOMAIN, ctx.csrf);
      busy = false;
      showResult(out);
    }

    const control = box(null, {},
      h("div", { class: "row" },
        h("label", {}, enabled, " ", t("qos.enabled")),
        h("label", { text: t("qos.mode") }), mode,
        h("label", { text: t("qos.upload") }), upload,
        h("label", { text: t("qos.download") }), download),
      h("div", { class: "row" },
        h("label", { text: t("qos.wanDevices") }), wan),
      aggregateRow,
      perDeviceRow,
      h("div", { class: "row" },
        h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: save }),
        h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: reset })),
      h("p", { class: "muted small" }, t("qos.kbitNote")),
      h("p", { class: "small muted" }, liveLine.node),
      h("p", { class: "small muted" }, lastLine.node),
      h("p", { class: "small muted" }, why.node),
      h("p", { class: "small muted" }, msg.node),
      proof.node);

    const root = h("div", {},
      pageHeader(t("qos.title"), t("qos.intro")),
      control,
      box(t("qos.liveTitle"), {},
        h("p", { class: "muted small" }, t("qos.liveIntro")),
        tableWrap(verdict.node)));

    function paintLast(last) {
      if (!last) {
        lastLine.set(t("qos.lastNone"));
        return;
      }
      const ts = Number(last.ts_ms);
      const when = Number.isFinite(ts) && ts > 0
        ? new Date(ts).toISOString().replace("T", " ").slice(0, 19) + " UTC" : "-";
      lastLine.set(t("qos.lastLine", {
        when: when, changed: last.changed || "-", result: last.result || "?",
      }));
    }

    function paintLive(view) {
      live = (view.live && view.live.state) || null;
      const age = view.live ? view.live.state_age_ms : -1;
      if (!live) {
        liveLine.set(t("qos.noVerdict"));
      } else {
        liveLine.set(t("qos.liveLine", {
          mode: modeWord(live.mode),
          path: live.uplink || "-",
          age: ageAgo(age),
        }));
      }
      verdict.update(ctx, "live:" + JSON.stringify(live));
    }

    return {
      root,
      async update(c) {
        const res = await c.api.controlView(DOMAIN);
        if (res.status !== 200 || !res.data) {
          const e = (res.data && res.data.error) || {};
          msg.set(t("ctl.unreadable", { why: e.message || String(res.status) }));
          return;
        }
        const view = res.data;
        paintLive(view);
        paintLast(view.last);
        why.set(view.why ? t("ctl.why", { why: view.why }) : "");
        const doc = view.data;
        if (!doc) {
          msg.set(t("qos.broken", {
            why: (view.live && view.live.document_error) || t("common.noDetail"),
          }));
          return;
        }
        if (!dirty && (!loaded || JSON.stringify(doc) !== baseSig)) adopt(view);
      },
    };
  },
};
