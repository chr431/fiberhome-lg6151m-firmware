/* WiFi: the access point's own document, and the proof that it took effect.
 *
 * The box owns /data/v5/etc/wifi.json (v5.control.v1, domain "wifi"); the page
 * posts the document it read and the answer carries the SSIDs the box read back
 * from the running AP - that read-back is the proof, not this page's optimism.
 *
 * A passphrase is write-only: the GET never returns it, the field is never
 * prefilled, and an empty field means "leave it as it is". Guest is a section
 * of this page, not a sixth navigation entry.
 */
import { h, pageHeader, box, flash, kv } from "../ui.js";
import { text } from "../view.js";
import { t, ageAgo, errText } from "../i18n/index.js";

const DOMAIN = "wifi";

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

/* An age is spelled from a duration; an absolute stamp is turned into one, the
 * way the units table reads a "since" (system.js). Both spellings are in the
 * documents this box publishes, so the page accepts both. */
function ageOf(ms) {
  if (typeof ms !== "number") return -1;
  return ms > 1e11 ? Date.now() - ms : ms;
}

export default {
  mount(ctx) {
    let loaded = false;
    let baseSig = "";
    let dirty = false;
    let busy = false;

    const ssid = h("input", { size: "18", spellcheck: "false" });
    const pass = h("input", {
      type: "password", size: "18", autocomplete: "new-password",
      placeholder: t("wifi.unchanged"),
    });
    const security = h("select", {},
      h("option", { value: "wpa2" }, "wpa2"),
      h("option", { value: "wpa3" }, "wpa3"));
    const two = h("input", { type: "checkbox" });
    const five = h("input", { type: "checkbox" });
    /* The radio's own topology (ADR-0032): a band on or off, its channel and
     * width, and whether the two links form one MLD. The daemon owns the
     * allowed values; these lists only spare an obvious typo. */
    const ch2 = h("select", {}, ...[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13]
      .map((n) => h("option", { value: String(n) }, String(n))));
    const w2 = h("select", {}, h("option", { value: "20" }, "20 MHz"),
      h("option", { value: "40" }, "40 MHz"));
    const ch5 = h("select", {}, ...[36, 40, 44, 48, 149, 153, 157, 161]
      .map((n) => h("option", { value: String(n) }, String(n))));
    const w5 = h("select", {}, h("option", { value: "20" }, "20 MHz"),
      h("option", { value: "40" }, "40 MHz"), h("option", { value: "80" }, "80 MHz"),
      h("option", { value: "160" }, "160 MHz"));
    const mlo = h("input", { type: "checkbox" });
    const guestOn = h("input", { type: "checkbox" });
    const guestSsid = h("input", { size: "18", spellcheck: "false" });
    const guestPass = h("input", {
      type: "password", size: "18", autocomplete: "new-password",
      placeholder: t("wifi.unchanged"),
    });

    const pskLine = text("");
    const liveLine = text("");
    const whyLine = text("");
    const msg = text("");
    const liveBox = h("div", {});
    const proofBox = h("div", {});

    for (const field of [ssid, pass, security, two, five, guestOn, guestSsid, guestPass,
      ch2, w2, ch5, w5, mlo]) {
      field.addEventListener("input", markDirty);
      field.addEventListener("change", markDirty);
    }

    function markDirty() {
      if (dirty) return;
      dirty = true;
      msg.set(t("ctl.dirty"));
    }

    function sigOf(data) {
      return JSON.stringify(data || null);
    }

    function paintProof(box, label, pairs, empty) {
      box.replaceChildren();
      if (!pairs.length) {
        box.append(h("p", { class: "muted small", text: empty }));
        return;
      }
      box.append(h("p", { class: "muted small", text: label }), kv(pairs));
    }

    function adopt(view) {
      const data = (view && view.data) || {};
      const bands = data.bands || {};
      const guest = data.guest || {};
      ssid.value = String(data.ssid === undefined || data.ssid === null ? "" : data.ssid);
      security.value = data.security === "wpa3" ? "wpa3" : "wpa2";
      const b2 = bands["2g"] || {};
      const b5 = bands["5g"] || {};
      two.checked = b2.enabled !== false;
      five.checked = b5.enabled !== false;
      ch2.value = String(b2.channel === undefined ? 6 : b2.channel);
      w2.value = String(b2.width === undefined ? 20 : b2.width);
      ch5.value = String(b5.channel === undefined ? 36 : b5.channel);
      w5.value = String(b5.width === undefined ? 160 : b5.width);
      mlo.checked = !(data.mlo && data.mlo.enabled === false);
      guestOn.checked = guest.enabled === true;
      guestSsid.value = String(guest.ssid === undefined || guest.ssid === null ? "" : guest.ssid);
      pass.value = "";
      guestPass.value = "";
      baseSig = sigOf(data);
      dirty = false;
      loaded = true;
    }

    function paintLive(live, data) {
      const l = live || {};
      const d = data || {};
      const g = d.guest || {};
      const mainSet = l.psk_set !== undefined ? l.psk_set : d.psk_set;
      const guestSet = l.guest_psk_set !== undefined ? l.guest_psk_set : g.psk_set;
      pskLine.set(t("wifi.pskLine", {
        main: t(mainSet ? "wifi.pskSet" : "wifi.pskUnset"),
        guest: t(guestSet ? "wifi.pskSet" : "wifi.pskUnset"),
      }));
      if (!live) {
        liveLine.set(t("wifi.liveNone"));
        paintProof(liveBox, t("wifi.liveSsids"), [], t("wifi.liveNone"));
        return;
      }
      liveLine.set(typeof live.started_ms === "number"
        ? t("wifi.liveLine", { age: ageAgo(ageOf(live.started_ms)) })
        : "");
      paintProof(liveBox, t("wifi.liveSsids"), pairsOf(live.ssids), t("wifi.liveNone"));
    }

    /* One answer, three shapes: applied, unchanged, or the box's own refusal.
     * A 502 is the revert with its reason - never "saved". */
    function accept(out) {
      const body = out.data || {};
      if (out.status === 200) {
        dirty = false;
        pass.value = "";
        guestPass.value = "";
        if (body.applied === false || body.unchanged === true) {
          msg.set(t("ctl.unchanged"));
        } else {
          const changed = Array.isArray(body.changed) && body.changed.length
            ? body.changed.join(", ") : t("common.none");
          msg.set(t("ctl.applied", { changed }));
        }
        /* No forced remount: the next poll adopts the document, and a remount
         * here would throw the box's own answer - and the read-back - away. */
        paintProof(proofBox, t("ctl.verify"), pairsOf(body.verify && body.verify.ssids),
          t("ctl.noVerify"));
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
      const data = {
        ssid: ssid.value.trim(),
        security: security.value === "wpa3" ? "wpa3" : "wpa2",
        bands: {
          "2g": { enabled: two.checked, channel: Number(ch2.value), width: Number(w2.value) },
          "5g": { enabled: five.checked, channel: Number(ch5.value), width: Number(w5.value) },
        },
        mlo: { enabled: mlo.checked },
        guest: { enabled: guestOn.checked, ssid: guestSsid.value.trim() },
      };
      if (!data.ssid) {
        msg.set(t("wifi.needSsid"));
        return;
      }
      /* Write-only: an empty field is "unchanged", never "erase the secret". */
      if (pass.value) data.passphrase = pass.value;
      if (guestPass.value) data.guest_passphrase = guestPass.value;
      busy = true;
      msg.set(t("ctl.saving"));
      const out = await ctx.api.controlSave(DOMAIN, data, ctx.csrf);
      busy = false;
      accept(out);
    }

    async function reset() {
      if (busy) return;
      busy = true;
      msg.set(t("ctl.resetting"));
      const out = await ctx.api.controlReset(DOMAIN, ctx.csrf);
      busy = false;
      accept(out);
    }

    const root = h("div", {},
      pageHeader(t("wifi.title"), t("wifi.intro")),
      box(null, {},
        h("div", { class: "row" },
          h("label", { text: t("wifi.ssid") }), ssid,
          h("label", { text: t("wifi.passphrase") }), pass),
        h("div", { class: "row" },
          h("label", { text: t("wifi.security") }), security,
          h("label", {}, two, " ", t("wifi.band2g")),
          h("label", { text: t("wifi.channel") }), ch2,
          h("label", { text: t("wifi.width") }), w2),
        h("div", { class: "row" },
          h("label", {}, five, " ", t("wifi.band5g")),
          h("label", { text: t("wifi.channel") }), ch5,
          h("label", { text: t("wifi.width") }), w5,
          h("label", {}, mlo, " ", t("wifi.mlo"))),
        h("p", { class: "small muted" }, pskLine.node),
        h("h3", { text: t("wifi.guestTitle") }),
        h("div", { class: "row" },
          h("label", {}, guestOn, " ", t("wifi.guestEnabled")),
          h("label", { text: t("wifi.guestSsid") }), guestSsid,
          h("label", { text: t("wifi.guestPass") }), guestPass),
        h("div", { class: "row" },
          h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: save }),
          h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: reset })),
        flash("warn", null, t("wifi.warn")),
        h("p", { class: "small muted" }, msg.node),
        h("p", { class: "small muted" }, liveLine.node),
        h("p", { class: "small muted" }, whyLine.node),
        liveBox,
        proofBox));

    return {
      root,
      async update(c) {
        const view = await c.api.controlView(DOMAIN);
        if (view.status === 200 && view.data) {
          paintLive(view.data.live, view.data.data);
          whyLine.set(view.data.why ? t("ctl.why", { why: view.data.why }) : "");
          if (!dirty && (!loaded || sigOf(view.data.data) !== baseSig)) adopt(view.data);
          return;
        }
        const why = (view.data && view.data.error && view.data.error.message) || view.status;
        msg.set(t("ctl.unreadable", { why }));
      },
    };
  },
};
