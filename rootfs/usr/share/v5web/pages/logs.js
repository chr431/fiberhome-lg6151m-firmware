/* Logs: bounded tail of whitelisted files with ADR-0056 priority sink tabs. */
import { h, pre, digest, pageHeader, box, toolbar, segmented } from "../ui.js";
import { region, text } from "../view.js";
import * as memory from "../state.js";
import { t, ageAgo } from "../i18n/index.js";

const COUNTS = [60, 200, 500];
const PRIORITY_SINKS = ["critical.log", "important.log", "messages.log", "incidents.tsv"];

export default {
  mount(ctx) {
    let lastCtx = ctx;
    let files = [];
    let tail = null;
    let tabSig = "";
    let reqSeq = 0;

    const fileSel = h("select", {
      onchange: (ev) => {
        memory.set("logs.file", ev.target.value);
        paint();
        reload(lastCtx);
      },
    });
    const countSel = h("select", {
      onchange: (ev) => {
        memory.set("logs.count", Number(ev.target.value) || 60);
        paint();
        reload(lastCtx);
      },
    }, ...COUNTS.map((n) => h("option", {
      value: String(n),
      selected: Number(memory.get("logs.count", 60)) === n ? "selected" : null,
    }, t("logs.lines", { n }))));

    const quickTabs = h("div", { class: "row" });
    const meta = text("");
    const body = region(() => {
      if (!tail) return h("p", { class: "muted", text: t("common.notRead") });
      const lines = (tail.data && tail.data.lines) || [];
      if (!lines.length) {
        return h("p", { class: "muted", text: (tail.data && tail.data.error && tail.data.error.message) || t("logs.noLines") });
      }
      return pre(lines.join("\n"));
    });

    function picked() {
      const saved = memory.get("logs.file", "");
      if (saved && (!files.length || files.includes(saved))) return saved;
      if (files.includes("critical.log")) return "critical.log";
      if (files.includes("v5.log")) return "v5.log";
      return files[0] || saved || "";
    }

    function fillFiles() {
      const want = files.join("|");
      const current = picked();
      if (fileSel.dataset.files !== want) {
        fileSel.dataset.files = want;
        fileSel.replaceChildren(...files.map((f) => h("option", { value: f, selected: f === current ? "selected" : null }, f)));
      }
      fileSel.value = current;
      const quick = PRIORITY_SINKS.filter((name) => files.includes(name));
      quickTabs.hidden = !quick.length;
      const nextTabSig = quick.join("|") + "::" + current;
      if (nextTabSig !== tabSig) {
        tabSig = nextTabSig;
        quickTabs.replaceChildren(...(quick.length
          ? [segmented(quick.map((name) => ({ value: name, label: name })), current, (name) => {
              memory.set("logs.file", name);
              paint();
              reload(lastCtx);
            })]
          : []));
      }
    }

    function paint() {
      fillFiles();
      const file = picked();
      const count = Number(memory.get("logs.count", 60)) || 60;
      body.update(ctx, file + "|" + count + "|" + (tail ? digest(JSON.stringify(tail.data && tail.data.lines || [])) : "none"));
      meta.set(tail && tail.data
        ? t("logs.meta", {
          n: files.length, file, count, age: ageAgo(tail.data.age_ms),
        })
        : t("logs.metaBare", { n: files.length, file, count }));
    }

    async function reload(c) {
      const seq = ++reqSeq;
      const list = await c.api.logs("", 0);
      if (seq !== reqSeq) return;
      if (list.status === 200 && list.data) {
        const next = list.data.files || [];
        if (next.join("|") !== files.join("|")) files = next;
      }
      const file = picked();
      const count = Number(memory.get("logs.count", 60)) || 60;
      const res = file ? await c.api.logs(file, count) : null;
      if (seq !== reqSeq) return;
      tail = res;
      paint();
    }

    const root = h("div", {},
      pageHeader(t("logs.title"), meta.node),
      box(t("logs.viewer"), {
        right: toolbar([quickTabs], [fileSel, countSel]),
      }, body.node));

    return {
      root,
      async update(c) {
        lastCtx = c;
        await reload(c);
      },
    };
  },
};
