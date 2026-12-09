/* Forwards: the one page that writes something.
 *
 * The document is the operator's overlay (v5.portmap.v1). The box judges it
 * with v5nft and applies it in the same call, so "saved" and "in force" are one
 * answer - and a refusal is shown with the validator's own words rather than a
 * second opinion from this page.
 *
 * A half-typed row is the operator's, not the poll's: the form is built once,
 * the one-second poll never rebuilds it, and a draft is dropped only when it is
 * saved or when its base document changed underneath it.
 *
 * The DMZ travels inside the same document (v5.portmap.v1 "dmz"), so one POST
 * carries the forwards and the exposure together; the copy says plainly that
 * this venue cannot prove inbound reachability, and the ruleset is the proof.
 */
import { h, pageHeader, box, tableWrap, badge, kv } from "../ui.js";
import { region, text } from "../view.js";
import * as memory from "../state.js";
import { t, ageAgo, errText } from "../i18n/index.js";

function rowOf(r) {
  return {
    proto: r.proto === "udp" ? "udp" : "tcp",
    listen_port: Number(r.listen_port) || 0,
    to_host: String(r.to_host === undefined ? "" : r.to_host),
    to_port: Number(r.to_port) || Number(r.listen_port) || 0,
    enabled: r.enabled !== false,
    name: typeof r.name === "string" ? r.name : "",
  };
}

/* The DMZ travels inside the same document. An overlay written before the
 * switch spells it {host} and had it on whenever a host was set, so that is the
 * reading: an explicit "enabled" wins, otherwise a host means on. */
function dmzOf(d) {
  if (!d || typeof d !== "object") return { enabled: false, to_host: "" };
  const host = String(d.to_host === undefined || d.to_host === null
    ? (d.host === undefined || d.host === null ? "" : d.host) : d.to_host);
  return {
    enabled: d.enabled === undefined ? Boolean(host) : d.enabled === true,
    to_host: host,
  };
}

function sigOf(doc) {
  return JSON.stringify({ forwards: (doc && doc.forwards) || [], dmz: dmzOf(doc && doc.dmz) });
}

/* The box's read-back as label/value pairs. One level is flattened because a
 * verifier reports a small object of scalars; anything deeper is shown as JSON
 * rather than guessed at. Kept local: a helper module under pages/ would be a
 * dead asset (webcheck) and ui.js is not this round's file. */
function pairsOf(obj) {
  const out = [];
  for (const key of Object.keys(obj || {})) {
    const v = obj[key];
    if (v === null || v === undefined) continue;
    if (typeof v !== "object") {
      out.push([key, String(v)]);
      continue;
    }
    for (const sub of Object.keys(v)) {
      const sv = v[sub];
      if (sv === null || sv === undefined) continue;
      out.push([key + "." + sub, typeof sv === "object" ? JSON.stringify(sv) : String(sv)]);
    }
  }
  return out;
}

export default {
  mount(ctx) {
    let applied = null;
    let loaded = false;
    let appliedSig = "";
    let overlayAge = -1;
    let overlayPresent = false;
    let rows = [];
    let dirty = false;
    let rev = 0;
    let busy = false;

    const status = text(t("forwards.loading"));
    const overlayLine = text("");
    const proof = h("div", {});

    const proto = h("select", {},
      h("option", { value: "tcp" }, "tcp"),
      h("option", { value: "udp" }, "udp"));
    const listen = h("input", { type: "number", min: "1", max: "65535", placeholder: t("forwards.listen"), size: "6" });
    const host = h("input", { placeholder: "192.168.9.50", size: "14" });
    const toPort = h("input", { type: "number", min: "1", max: "65535", placeholder: t("forwards.same"), size: "6" });
    const dmzOn = h("input", { type: "checkbox" });
    const dmzHost = h("input", { size: "14", placeholder: "192.168.9.50" });

    function overlay(state, ageMs) {
      overlayLine.set(t("forwards.overlay", {
        state: state ? t("common.present") : t("common.absent"),
        age: ageAgo(ageMs),
      }));
    }

    /* The read-back is the proof: this venue cannot knock on the WAN address,
     * so what the box says it put in force is what the operator gets. */
    function paintProof(verify) {
      proof.replaceChildren();
      const pairs = pairsOf(verify);
      if (!pairs.length) {
        proof.append(h("p", { class: "muted small", text: t("ctl.noVerify") }));
        return;
      }
      proof.append(h("p", { class: "muted small", text: t("ctl.verify") }), kv(pairs));
    }

    function dmzNow() {
      return { enabled: dmzOn.checked, to_host: dmzHost.value.trim() };
    }

    function persist() {
      memory.set("forwards.draft", rows);
      memory.set("forwards.base", appliedSig);
      memory.set("forwards.dmz", dmzNow());
    }

    /* A DMZ edit is a draft change too, but the table does not move, so it is
     * not redrawn for a keystroke. */
    function noteDraft() {
      dirty = true;
      persist();
      status.set(t("forwards.dirty", { action: t("forwards.dmzEdited"), n: rows.length }));
    }

    dmzOn.addEventListener("change", noteDraft);
    dmzHost.addEventListener("input", noteDraft);

    function markDirty(action) {
      dirty = true;
      rev += 1;
      persist();
      table.update(ctx, rev + ":" + sigOf({ forwards: rows }));
      status.set(t("forwards.dirty", { action: t(action), n: rows.length }));
    }

    function add() {
      const row = rowOf({
        proto: proto.value,
        listen_port: listen.value,
        to_host: host.value.trim(),
        to_port: toPort.value || listen.value,
        enabled: true,
      });
      if (!row.listen_port || !row.to_host) {
        status.set(t("forwards.needFields"));
        return;
      }
      rows.push(row);
      listen.value = "";
      host.value = "";
      toPort.value = "";
      markDirty("forwards.added");
    }

    function editorTable() {
      const thead = h("thead", {}, h("tr", {},
        ...["forwards.col.proto", "forwards.col.listen", "forwards.col.host",
          "forwards.col.toPort", "forwards.col.state", ""].map((k) => h("th", { text: k ? t(k) : "" }))));
      const body = h("tbody", {});
      if (!rows.length) {
        body.append(h("tr", {}, h("td", { colspan: "6", class: "muted" },
          t("forwards.empty"))));
      }
      rows.forEach((r, i) => {
        body.append(h("tr", {},
          h("td", { text: r.proto }),
          h("td", { text: String(r.listen_port) }),
          h("td", { text: r.to_host }),
          h("td", { text: String(r.to_port) }),
          h("td", {}, badge(r.enabled ? "ok" : "unknown",
            t(r.enabled ? "common.on" : "common.off"))),
          h("td", {}, h("span", { class: "row" },
            h("button", {
              type: "button", class: "ghost",
              text: t(r.enabled ? "forwards.disable" : "forwards.enable"),
              onclick: () => {
                rows[i].enabled = !r.enabled;
                markDirty(r.enabled ? "forwards.disabled" : "forwards.enabled");
              },
            }),
            h("button", {
              type: "button", class: "ghost", text: t("forwards.remove"),
              onclick: () => { rows.splice(i, 1); markDirty("forwards.removed"); },
            })))));
      });
      return h("table", {}, thead, body);
    }

    const table = region(() => editorTable());

    async function save() {
      if (busy) return;
      busy = true;
      status.set(t("forwards.saving"));
      const out = await ctx.api.forwardsSave(
        { schema: "v5.portmap.v1", forwards: rows, dmz: dmzNow() }, ctx.csrf);
      busy = false;
      if (out.status === 200) {
        memory.drop("forwards.draft");
        memory.drop("forwards.base");
        memory.drop("forwards.dmz");
        dirty = false;
        rev += 1;
        applied = { forwards: rows, dmz: dmzNow() };
        loaded = true;
        appliedSig = sigOf(applied);
        status.set(t("forwards.applied"));
        paintProof(out.data && out.data.verify);
        /* No forced remount: the next poll adopts the document, and a remount
         * here would throw the box's answer - and the read-back - away. */
        return;
      }
      if (out.data && out.data.ok === false && out.data.reverted) {
        status.set(t("ctl.reverted", { reason: out.data.reason || t("common.noDetail") }));
        return;
      }
      const err = (out.data && out.data.error) || {};
      status.set(errText(err.code || "refused", err.message));
    }

    const form = h("div", { class: "row" },
      h("label", { text: t("forwards.add") }), proto, listen, host, toPort,
      h("button", { type: "button", text: t("forwards.addRow"), onclick: add }),
      h("button", { type: "button", class: "primary", text: t("forwards.save"), onclick: save }));

    const root = h("div", {},
      pageHeader(t("forwards.title"), t("forwards.note")),
      box(null, {},
        h("p", { class: "muted small" }, overlayLine.node),
        form,
        tableWrap(table.node),
        h("h3", { text: t("forwards.dmzTitle") }),
        h("div", { class: "row" },
          h("label", {}, dmzOn, " ", t("forwards.dmzEnabled")),
          h("label", { text: t("forwards.dmzHost") }), dmzHost),
        h("p", { class: "small muted" }, status.node),
        proof));

    function adopt(doc, res) {
      applied = doc;
      loaded = true;
      appliedSig = sigOf(doc);
      overlayAge = res.age_ms;
      overlayPresent = res.present;
      rows = ((doc && doc.forwards) || []).map(rowOf);
      const base = dmzOf(doc && doc.dmz);
      dmzOn.checked = base.enabled;
      dmzHost.value = base.to_host;
      dirty = false;
      rev += 1;
      overlay(overlayPresent, overlayAge);
      status.set(t("forwards.inForce", { n: rows.length }));
      table.update(ctx, rev + ":" + sigOf({ forwards: rows }));
    }

    return {
      root,
      async update(c) {
        if (dirty) {
          /* the operator is editing: the poll must not overwrite the draft */
          overlayLine.set(t("forwards.overlayDraft"));
          return;
        }
        const res = await c.api.forwards();
        if (res.status !== 200 || !res.data) {
          status.set(t("forwards.unreadable", {
            why: (res.data && res.data.error && res.data.error.message) || t("common.noDetail"),
          }));
          return;
        }
        if (loaded && sigOf(res.data.doc) === appliedSig) {
          overlayAge = res.data.age_ms;
          overlay(res.data.present, overlayAge);
          return;
        }
        adopt(res.data.doc, res.data);
        const draft = memory.get("forwards.draft", null);
        const base = memory.get("forwards.base", "");
        if (Array.isArray(draft) && base === appliedSig) {
          rows = draft.map(rowOf);
          const draftDmz = dmzOf(memory.get("forwards.dmz", null));
          dmzOn.checked = draftDmz.enabled;
          dmzHost.value = draftDmz.to_host;
          dirty = true;
          rev += 1;
          status.set(t("forwards.restored", { n: rows.length }));
          table.update(c, rev + ":" + sigOf({ forwards: rows }));
        }
      },
    };
  },
};
