/* About: what this box is running, and the incident ledger.
 *
 * The tail of the book: versions, the boot, the certificate's fingerprint (the
 * trust decision a first visit makes), and the rows the health plane wrote when
 * something changed. */
import { h, pageHeader, box, table, tableWrap, emptyState, pre, details } from "../ui.js";
import { region, text } from "../view.js";
import { t } from "../i18n/index.js";

/* api.call() answers {status, data}: the ledger's rows are the body's, not the
 * envelope's. Read through one place so the panel cannot go blank again. */
function rowsOf(res) {
  const rows = res && res.data && res.data.rows;
  return Array.isArray(rows) ? rows : [];
}

export default {
  mount(ctx) {
    let incidents = null;

    const fp = text("");
    const ledger = region(() => {
      const rows = rowsOf(incidents);
      if (!rows.length) return emptyState(t("about.empty"));
      return pre(rows.join("\n"));
    });

    const root = h("div", {},
      pageHeader(t("about.title"), null),
      box(null, {},
        h("p", { class: "muted small" }, fp.node),
        h("p", { class: "muted small" }, t("about.cert"))),
      box(t("about.versions"), { flush: true },
        tableWrap(table([t("about.col.item"), t("common.value")], versions(ctx.snap)))),
      box(t("about.ledger"), {}, ledger.node));

    return {
      root,
      async update(c) {
        const facts = (c.snap.state && c.snap.state.doc && c.snap.state.doc.facts) || {};
        fp.set(t("about.fp", {
          fingerprint: facts["web.tls_fingerprint"] || "?",
          tls: facts["web.tls"] === "1" ? t("common.on") : t("common.off"),
        }));
        incidents = await c.api.incidents(30);
        const rows = rowsOf(incidents);
        ledger.update(c, rows.length ? rows.length + "|" + rows[rows.length - 1] : "none");
      },
    };
  },
};

function versions(snap) {
  const st = (snap && snap.state && snap.state.doc) || {};
  const hl = (snap && snap.health && snap.health.doc) || {};
  const sup = (snap && snap.services && snap.services.doc) || {};
  const rel = (snap && snap.release) || {};
  const unknown = t("common.unknown");
  const fw = rel.version ? (rel.dirty ? rel.version + " (dirty)" : rel.version) : unknown;
  const build = rel.git_sha ? (rel.profile ? rel.git_sha + " (" + rel.profile + ")" : rel.git_sha) : unknown;
  return [
    [t("about.v.firmware"), fw],
    [t("about.v.commit"), build],
    [t("about.v.stateSchema"), st.schema || unknown],
    [t("about.v.healthSchema"), hl.schema || unknown],
    [t("about.v.supervisor"), sup.schema || unknown],
    [t("about.v.bootId"), st.boot_id || "?"],
    [t("about.v.generation"), st.generation === undefined ? "?" : st.generation],
  ];
}
