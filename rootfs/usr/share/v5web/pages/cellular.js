/* Cellular: the modem's own document, and what the modem says it camps on.
 *
 * The card is the v5.control.v1 domain "modem"; the document is
 * /data/v5/etc/modem.json (v5.modem.v1). v5modemd is the only process that
 * speaks AT/MIPC, so it is also the only judge: it validates the document,
 * applies it, reads every value back and starts the re-attach a RAT or SA/NSA
 * change needs. The read-back below the form is that answer - the page never
 * reports "saved" as if it were "in force".
 *
 * Band lock and cell lock are mutually exclusive on this modem (the vendor's
 * own constraint), so the box refuses a document that asks for both; the page
 * lets the operator pick one and says so.
 */
import { h, pageHeader, box, badge, kv, errCard } from "../ui.js";
import { region, text } from "../view.js";
import { t, word, ageAgo, errText } from "../i18n/index.js";

const DOMAIN = "modem";

function pairsOf(obj) {
  const out = [];
  for (const key of Object.keys(obj || {})) {
    const v = obj[key];
    if (v === null || v === undefined) continue;
    out.push([key, typeof v === "object" ? JSON.stringify(v) : String(v)]);
  }
  return out;
}

export default {
  mount(ctx) {
    let loaded = false;
    let baseSig = "";
    let dirty = false;
    let busy = false;
    let cells = [];

    const mode = h("select", {},
      h("option", { value: "auto" }, t("cell.modeAuto")),
      h("option", { value: "5g_only" }, t("cell.mode5g")),
      h("option", { value: "4g_only" }, t("cell.mode4g")));
    const nr = h("select", {},
      h("option", { value: "sa_nsa" }, t("cell.nrBoth")),
      h("option", { value: "sa" }, t("cell.nrSa")),
      h("option", { value: "nsa" }, t("cell.nrNsa")));
    const bandOn = h("input", { type: "checkbox" });
    const lte = h("input", { size: "14", spellcheck: "false", placeholder: "1,3,8" });
    const nrb = h("input", { size: "14", spellcheck: "false", placeholder: "41,79" });
    const cellOn = h("input", { type: "checkbox" });
    const rat = h("select", {}, h("option", { value: "nr" }, "5G"), h("option", { value: "lte" }, "4G"));
    const arfcn = h("input", { size: "9", spellcheck: "false" });
    const pci = h("input", { size: "5", spellcheck: "false" });

    const msg = text("");
    const liveLine = text("");
    const whyLine = text("");
    const liveBox = h("div", {});
    const cellList = h("div", {});

    for (const f of [mode, nr, bandOn, lte, nrb, cellOn, rat, arfcn, pci]) {
      f.addEventListener("input", markDirty);
      f.addEventListener("change", markDirty);
    }

    function markDirty() {
      if (dirty) return;
      dirty = true;
      msg.set(t("ctl.dirty"));
    }

    function sigOf(data) {
      return JSON.stringify(data || null);
    }

    function renderCells() {
      cellList.replaceChildren();
      if (!cells.length) {
        cellList.append(h("p", { class: "muted small", text: t("cell.noCells") }));
        return;
      }
      const body = h("tbody", {});
      cells.forEach((c, i) => {
        const row = h("tr", {},
          h("td", { text: c.rat === "lte" ? "4G" : "5G" }),
          h("td", { class: "mono", text: String(c.arfcn) }),
          h("td", { class: "mono", text: String(c.pci) }),
          h("td", {}, h("button", {
            type: "button", class: "mini ghost", text: t("cell.remove"),
            onclick: () => {
              cells.splice(i, 1);
              markDirty();
              renderCells();
            },
          })));
        body.append(row);
      });
      cellList.append(h("table", {},
        h("thead", {}, h("tr", {},
          h("th", { text: t("cell.rat") }), h("th", { text: "ARFCN" }),
          h("th", { text: "PCI" }), h("th", {}))),
        body));
    }

    function adopt(view) {
      const data = (view && view.data) || {};
      const band = data.band_lock || {};
      const cell = data.cell_lock || {};
      mode.value = data.network_mode || "auto";
      nr.value = data.nr_mode || "sa_nsa";
      bandOn.checked = band.enabled === true;
      lte.value = String(band.lte === undefined ? "" : band.lte);
      nrb.value = String(band.nr === undefined ? "" : band.nr);
      cellOn.checked = cell.enabled === true;
      cells = Array.isArray(cell.cells) ? cell.cells.map((c) => ({
        rat: c.rat === "lte" ? "lte" : "nr", arfcn: Number(c.arfcn), pci: Number(c.pci),
      })) : [];
      renderCells();
      baseSig = sigOf(data);
      dirty = false;
      loaded = true;
    }

    function paintLive(live) {
      if (!live) {
        liveLine.set(t("cell.liveNone"));
        liveBox.replaceChildren();
        return;
      }
      liveLine.set(t("cell.liveLine", {
        act: live.act === undefined || live.act === null ? "-" : String(live.act),
        erat: live.erat === undefined || live.erat === null ? "-" : String(live.erat),
        endc: live.endc === undefined || live.endc === null ? "-" : String(live.endc),
        locked: live.cell_locked === undefined || live.cell_locked === null
          ? "-" : (live.cell_locked ? t("common.yes") : t("common.no")),
      }));
      /* "document" in this answer means "the path I was asked to parse", and the
       * page asks with no path (the card itself is the document). Showing it
       * as false next to a document that exists is a contradiction, so it is
       * dropped here rather than renamed in a daemon field the page owns. */
      const pairs = pairsOf(live).filter(([k]) => k !== "document" && k !== "ok");
      liveBox.replaceChildren(kv(pairs));
    }

    function accept(out) {
      const body = out.data || {};
      if (out.status === 200) {
        dirty = false;
        if (body.applied === false || body.unchanged === true) {
          msg.set(t("ctl.unchanged"));
        } else {
          const changed = Array.isArray(body.changed) && body.changed.length
            ? body.changed.join(", ") : t("common.none");
          const again = body.verify && body.verify.reattach === true;
          msg.set(again ? t("cell.appliedReattach", { changed }) : t("ctl.applied", { changed }));
        }
        paintLive(body.verify && body.verify.readback);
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
      if (bandOn.checked && cellOn.checked) {
        msg.set(t("cell.exclusive"));
        return;
      }
      const data = {
        network_mode: mode.value,
        nr_mode: nr.value,
        band_lock: { enabled: bandOn.checked, lte: lte.value.trim(), nr: nrb.value.trim() },
        cell_lock: { enabled: cellOn.checked, cells: cellOn.checked ? cells : [] },
      };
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

    const live = region((c) => {
      const st = c.__cellLive;
      if (!st) return h("p", { class: "muted small", text: t("cell.liveNone") });
      return kv(pairsOf(st));
    });

    const root = h("div", {},
      pageHeader(t("cell.title"), t("cell.intro")),
      box(null, {},
        h("div", { class: "row" },
          h("label", { text: t("cell.mode") }), mode,
          h("label", { text: t("cell.nrMode") }), nr),
        h("p", { class: "muted small" }, t("cell.nrNote")),
        h("h3", { text: t("cell.bandTitle") }),
        h("div", { class: "row" },
          h("label", {}, bandOn, " ", t("cell.bandOn")),
          h("label", { text: "4G" }), lte,
          h("label", { text: "5G" }), nrb),
        h("p", { class: "muted small" }, t("cell.bandNote")),
        h("h3", { text: t("cell.cellTitle") }),
        h("div", { class: "row" },
          h("label", {}, cellOn, " ", t("cell.cellOn")),
          rat, arfcn, pci,
          h("button", {
            type: "button", class: "ghost", text: t("cell.add"),
            onclick: () => {
              const a = Number(arfcn.value);
              const p = Number(pci.value);
              if (!Number.isFinite(a) || !Number.isFinite(p)) { msg.set(t("cell.needNumbers")); return; }
              if (cells.some((c) => c.rat === rat.value && c.arfcn === a && c.pci === p)) {
                msg.set(t("cell.dup")); return;
              }
              cells.push({ rat: rat.value, arfcn: a, pci: p });
              cellOn.checked = true;
              markDirty();
              renderCells();
            },
          })),
        cellList,
        h("p", { class: "muted small" }, t("cell.cellNote")),
        h("div", { class: "row" },
          h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: save }),
          h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: reset })),
        h("p", { class: "small muted" }, msg.node),
        h("p", { class: "small muted" }, whyLine.node)),
      box(t("cell.liveTitle"), {},
        h("p", { class: "small muted" }, liveLine.node),
        live.node));
    return {
      root,
      async update(c) {
        const view = await c.api.controlView(DOMAIN);
        if (view.status === 200 && view.data) {
          c.__cellLive = view.data.live;
          paintLive(view.data.live);
          live.update(c, JSON.stringify(view.data.live || null));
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
