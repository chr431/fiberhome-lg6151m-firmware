/* Access: the operator SSH keys that may log in as root.
 *
 * A prod image carries no baked key (ADR-0058). The keys live in
 * /data/v5/etc/authorized_keys; the box stages them into dropbear paths at
 * boot and after every save. This page is the one writer: it lists the file,
 * accepts public-key lines, and posts the full list. It never shows or asks
 * for a private key.
 */
import { h, pageHeader, box, tableWrap } from "../ui.js";
import { text } from "../view.js";
import { t, errText } from "../i18n/index.js";

export default {
  mount(ctx) {
    let keys = [];
    let loaded = false;
    let busy = false;

    const status = text("");
    const pathLine = text("");
    const area = h("textarea", {
      rows: "5",
      spellcheck: "false",
      placeholder: t("access.placeholder"),
    });
    const saveBtn = h("button", { type: "button", class: "btn primary", text: t("access.save") });
    const list = h("div", {});

    function paint() {
      list.replaceChildren();
      if (!keys.length) {
        list.append(h("p", { class: "muted", text: t("access.empty") }));
        return;
      }
      const rows = keys.map((key, index) => {
        const remove = h("button", { type: "button", class: "btn small", text: t("access.remove") });
        remove.addEventListener("click", () => save(keys.filter((_, j) => j !== index)));
        return h("tr", {},
          h("td", {}, h("code", { text: key })),
          h("td", {}, remove));
      });
      list.append(tableWrap(h("table", {},
        h("thead", {}, h("tr", {}, h("th", { text: t("access.key") }), h("th", { text: "" }))),
        h("tbody", {}, ...rows))));
    }

    async function load() {
      const res = await ctx.api.sshKeys();
      if (res.status !== 200 || !res.data) {
        status.set(t("access.loadFailed"));
        return;
      }
      keys = (res.data.keys || []).slice();
      pathLine.set(res.data.path || "");
      loaded = true;
      paint();
    }

    async function save(next) {
      if (busy) return;
      busy = true;
      saveBtn.disabled = true;
      status.set(t("access.saving"));
      const res = await ctx.api.sshKeysSave(next, ctx.csrf);
      busy = false;
      saveBtn.disabled = false;
      if (res.status !== 200 || !res.data) {
        const err = (res.data && res.data.error) || {};
        status.set(errText(err.code || "save_failed", err.message));
        return;
      }
      keys = (res.data.keys || []).slice();
      if (res.data.applied === false) {
        status.set(t("access.savedNotApplied"));
      } else {
        status.set(t("access.saved"));
        area.value = "";
      }
      paint();
    }

    function add() {
      const lines = area.value.split(/\r?\n/).map((line) => line.trim()).filter(Boolean);
      if (!lines.length) {
        status.set(t("access.needKey"));
        return;
      }
      save(keys.concat(lines));
    }

    saveBtn.addEventListener("click", add);

    const root = h("div", {},
      pageHeader(t("access.title"), t("access.subtitle")),
      box(t("access.current"), {},
        pathLine.node,
        list),
      box(t("access.addTitle"), {},
        h("p", { class: "muted", text: t("access.private") }),
        area,
        h("div", { class: "row" }, saveBtn),
        h("p", { class: "muted" }, status.node)));

    return {
      root,
      async update() {
        if (!loaded) await load();
      },
    };
  },
};
