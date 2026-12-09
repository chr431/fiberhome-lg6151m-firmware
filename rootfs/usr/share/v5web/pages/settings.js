/* Settings: what is declared, what the user document says, what is in force -
 * and the one form that is not a config key, the admin password.
 *
 * A key becomes writable here when a daemon consumes it, and then the write
 * goes through the control protocol - never a second form
 * (docs/reference/gui-plane.md section 7). The password form below posts to
 * /api/v1/password, the same endpoint the shell's first sign-in uses, so there
 * is one writer for it and this page is only a second door to it. */
import { h, pageHeader, box, flash, tableWrap, badge, digest, errCard } from "../ui.js";
import { region, text } from "../view.js";
import { t, errText } from "../i18n/index.js";

function items(doc) {
  const keys = (doc && doc.keys) || [];
  return keys.map((k) => ({
    key: k.key,
    sig: [k.default, k.user, k.effective, k.source, k.writable, k.why].join("|"),
    cells: [
      k.key,
      k.default === null || k.default === undefined ? "-" : JSON.stringify(k.default),
      k.user === null || k.user === undefined ? "-" : JSON.stringify(k.user),
      JSON.stringify(k.effective),
      k.source,
      k.writable ? badge("ok", t("settings.writable")) : badge("unknown", t("settings.readOnly")),
      k.why || "",
    ],
  }));
}

export default {
  mount(ctx) {
    let doc = null;
    let pwBusy = false;

    const head = text("");

    /* The password form: the shell asks for one before the box serves
     * anything, and this is where it is changed afterwards. Same endpoint, so
     * the daemon keeps the single writer (ADR-0027). */
    const cur = h("input", { type: "password", autocomplete: "current-password", size: "20" });
    const next = h("input", { type: "password", autocomplete: "new-password", size: "20" });
    const again = h("input", { type: "password", autocomplete: "new-password", size: "20" });
    const pwMsg = text("");

    async function changePassword() {
      if (pwBusy) return;
      if (next.value !== again.value) {
        pwMsg.set(t("change.mismatch"));
        return;
      }
      pwBusy = true;
      pwMsg.set(t("settings.passwordSending"));
      const res = await ctx.api.changePassword(cur.value, next.value, ctx.csrf);
      pwBusy = false;
      if (res.status === 204) {
        cur.value = "";
        next.value = "";
        again.value = "";
        pwMsg.set(t("settings.passwordChanged"));
        return;
      }
      const err = (res.data && res.data.error) || {};
      pwMsg.set(errText(err.code || "change_failed", err.message));
      if (res.status === 403 && err.code === "wrong_password") {
        cur.value = "";
        cur.focus();
      }
    }

    const body = region((c) => {
      if (!doc) return h("p", { class: "muted", text: t("common.notRead") });
      if (doc.status !== 200 || !doc.data) return errCard(doc, t("settings.title"));
      const rows = items(doc.data).map((item) => h("tr", {},
        ...item.cells.map((cell) => {
          const td = h("td", {});
          if (cell && cell.nodeType) td.append(cell);
          else td.textContent = cell === null || cell === undefined ? "" : String(cell);
          return td;
        })));
      return tableWrap(h("table", {},
        h("thead", {}, h("tr", {},
          ...["settings.col.key", "settings.col.default", "settings.col.user",
            "settings.col.effective", "settings.col.source", "settings.col.write",
            "settings.col.why"].map((k) => h("th", { text: t(k) })))),
        h("tbody", {}, ...rows)));
    });

    const root = h("div", {},
      pageHeader(t("settings.title"), null),
      box(null, {},
        h("p", { class: "muted small" }, head.node),
        flash("warn", null, t("settings.warn")),
        body.node),
      box(t("settings.passwordTitle"), {},
        h("p", { class: "muted small" }, t("settings.passwordHelp")),
        h("div", { class: "row" },
          h("label", { text: t("change.current") }), cur,
          h("label", { text: t("change.new") }), next,
          h("label", { text: t("change.again") }), again,
          h("button", { type: "button", class: "primary", text: t("change.submit"), onclick: changePassword })),
        h("p", { class: "small muted" }, pwMsg.node)));

    return {
      root,
      async update(c) {
        doc = await c.api.config();
        head.set(doc.status === 200 && doc.data
          ? t("settings.head", {
            version: doc.data.document_version,
            updated: doc.data.updated_at,
            n: (doc.data.keys || []).length,
          })
          : t("settings.unreadable"));
        body.update(c, doc.status === 200 && doc.data ? digest(JSON.stringify(doc.data)) : "error");
      },
    };
  },
};
