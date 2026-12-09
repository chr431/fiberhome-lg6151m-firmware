/* SMS: read, send and delete SIM/modem text messages through v5modemd.
 *
 * The inbox is loaded once on mount and then refreshed on demand (or after
 * send/delete) rather than on every 1 s poll, so the page never hammers the
 * modem's AT channel.
 */
import { h, pageHeader, box, toolbar, badge } from "../ui.js";
import { region, text } from "../view.js";
import { t, errText } from "../i18n/index.js";

/* What the daemon makes of the text. GSM 7-bit carries it only when every
 * character is in that alphabet: it has no capital letters, no [ ] or `,
 * and counts \ ^ { | } ~ as two; anything else goes as UCS2, two octets a
 * character (a double quote too, which the fallback text form cannot
 * carry). One message is 160 septets or 70 characters: this modem refuses
 * a concatenated one. The count is a guide here; the daemon decides. */
function analyzeText(s) {
  let ucs2 = false;
  let septets = 0;
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    const capital = c >= 0x41 && c <= 0x5a;
    const absent = c === 0x5b || c === 0x5d || c === 0x60;
    const escaped = c === 0x5c || c === 0x5e || (c >= 0x7b && c <= 0x7e);
    if (c < 0x20 || c >= 0x7f || c === 0x22 || capital || absent) {
      ucs2 = true;
      break;
    }
    septets += escaped ? 2 : 1;
  }
  return ucs2
    ? { mode: "UCS2", count: s.length, max: 70 }
    : { mode: "GSM7", count: septets, max: 160 };
}

export default {
  mount(ctx) {
    let loaded = false;
    let busyList = false;
    let busySend = false;
    let busyDel = false;
    let lastCsrf = ctx.csrf || "";
    let lastApi = ctx.api;

    const toInput = h("input", {
      type: "text",
      size: "22",
      maxlength: "24",
      spellcheck: "false",
      placeholder: t("sms.toPlaceholder"),
    });
    const textInput = h("textarea", {
      rows: "3",
      placeholder: t("sms.textPlaceholder"),
    });
    const counterLine = text("");
    const sendStatus = text("");
    const storageLine = text(t("sms.notLoaded"));
    const inboxStatus = text("");
    const inboxBox = h("div", {});

    function updateCounter() {
      const info = analyzeText(textInput.value);
      counterLine.set(t("sms.counter", {
        mode: info.mode,
        count: String(info.count),
        max: String(info.max),
      }));
    }
    textInput.addEventListener("input", updateCounter);
    updateCounter();

    function renderInbox(data) {
      inboxBox.replaceChildren();
      const msgs = Array.isArray(data && data.messages) ? data.messages : [];
      storageLine.set(t("sms.storage", {
        storage: (data && data.storage) || "SM",
        used: String((data && data.used) !== undefined ? data.used : msgs.length),
        total: String((data && data.total) !== undefined ? data.total : "-"),
      }));
      if (!msgs.length) {
        inboxBox.append(h("p", { class: "muted small", text: t("sms.empty") }));
        return;
      }
      const tbody = h("tbody", {});
      for (const m of msgs) {
        const indices = Array.isArray(m.indices) && m.indices.length ? m.indices : [m.idx];
        const row = h("tr", {},
          h("td", { class: "mono nowrap", text: m.from || "-" }),
          h("td", { class: "small muted nowrap", text: m.time || "-" }),
          h("td", { class: "sms-body", text: m.text || "" }),
          h("td", { class: "nowrap" },
            h("div", { class: "row" },
              h("button", {
                type: "button",
                class: "ghost",
                text: t("sms.reply"),
                onclick: () => {
                  toInput.value = m.from || "";
                  textInput.focus();
                },
              }),
              h("button", {
                type: "button",
                class: "ghost danger",
                text: t("sms.delete"),
                onclick: () => delMsg(indices),
              }))));
        tbody.append(row);
      }
      inboxBox.append(h("table", {},
        h("thead", {}, h("tr", {},
          h("th", { text: t("sms.colFrom") }),
          h("th", { text: t("sms.colTime") }),
          h("th", { text: t("sms.colText") }),
          h("th", { text: t("sms.colActions") }))),
        tbody));
    }

    async function refresh() {
      if (busyList) return;
      busyList = true;
      inboxStatus.set(t("sms.loading"));
      const out = await lastApi.smsList();
      busyList = false;
      if (out.status === 200 && out.data && out.data.ok) {
        inboxStatus.set("");
        renderInbox(out.data);
        return;
      }
      const err = (out.data && out.data.error) || {};
      inboxStatus.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    async function send() {
      if (busySend) return;
      const to = toInput.value.trim();
      const body = textInput.value;
      if (!/^\+?[0-9]{3,20}$/.test(to)) {
        sendStatus.set(t("sms.badNum"));
        return;
      }
      if (!body.length) {
        sendStatus.set(t("sms.emptyText"));
        return;
      }
      const info = analyzeText(body);
      if (info.count > info.max) {
        sendStatus.set(t("sms.tooLong", { mode: info.mode, max: String(info.max) }));
        return;
      }
      busySend = true;
      sendStatus.set(t("sms.sending"));
      const out = await lastApi.smsSend(to, body, lastCsrf);
      busySend = false;
      if (out.status === 200 && out.data && out.data.ok) {
        sendStatus.set(t("sms.sent", { enc: out.data.encoding || info.mode }));
        textInput.value = "";
        updateCounter();
        return;
      }
      const err = (out.data && out.data.error) || {};
      sendStatus.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    async function delMsg(indices) {
      if (busyDel) return;
      busyDel = true;
      inboxStatus.set(t("sms.deleting"));
      const out = await lastApi.smsDelete(indices, lastCsrf);
      busyDel = false;
      if (out.status === 200 && out.data && out.data.ok) {
        inboxStatus.set(t("sms.deleted"));
        await refresh();
        return;
      }
      const err = (out.data && out.data.error) || {};
      inboxStatus.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    const simBar = region((c) => {
      const facts = (c.snap && c.snap.state && c.snap.state.doc && c.snap.state.doc.facts) || {};
      const sim = facts["modem.sim"] || "unknown";
      const reg = facts["modem.reg"] || "unknown";
      const simState = sim === "ready" ? "ok" : (sim === "absent" || sim === "locked" ? "down" : "unknown");
      const regState = reg === "home" || reg === "roaming" ? "ok" : "unknown";
      return h("div", { class: "row" },
        badge(simState, t("sms.simBadge", { value: sim })),
        badge(regState, t("sms.regBadge", { value: reg })));
    }, (c) => {
      const facts = (c.snap && c.snap.state && c.snap.state.doc && c.snap.state.doc.facts) || {};
      return `${facts["modem.sim"] || ""}|${facts["modem.reg"] || ""}`;
    });

    const root = h("div", {},
      pageHeader(t("sms.sendTitle"), t("sms.intro")),
      box(null, {},
        simBar.node,
        h("div", { class: "sms-form" },
          h("div", { class: "row" },
            h("label", { text: t("sms.toLabel") }),
            toInput),
          h("label", { class: "small muted", text: t("sms.textLabel") }),
          textInput,
          h("div", { class: "row" },
            h("button", { type: "button", class: "primary", text: t("sms.sendBtn"), onclick: send }),
            h("span", { class: "small muted" }, counterLine.node))),
        h("p", { class: "small muted" }, sendStatus.node)),
      box(t("sms.inboxTitle"), {},
        toolbar(
          [h("button", { type: "button", class: "ghost", text: t("sms.refresh"), onclick: refresh })],
          [h("span", { class: "small muted" }, storageLine.node)]),
        h("p", { class: "small muted" }, inboxStatus.node),
        inboxBox));

    return {
      root,
      update(c) {
        lastCsrf = c.csrf || lastCsrf;
        lastApi = c.api || lastApi;
        simBar.update(c);
        if (!loaded) {
          loaded = true;
          refresh();
        }
      },
    };
  },
};
