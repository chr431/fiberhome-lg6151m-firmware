/* Facts: every published fact, grouped by its first key segment.
 *
 * The filter belongs to the operator: the input is built once, its value is
 * remembered across a poll, a page switch and a reload, and typing never costs
 * a redraw of anything but the table it filters. */
import { h, pageHeader, box, toolbar, table, tableWrap, emptyState, digest } from "../ui.js";
import { region, text } from "../view.js";
import * as memory from "../state.js";
import { t, ageAgo } from "../i18n/index.js";

export default {
  mount(ctx) {
    let facts = {};
    let ageOf = -1;

    const input = h("input", {
      type: "search",
      placeholder: t("facts.filter"),
      "data-filter": "1",
      value: memory.get("facts.filter", ""),
      oninput: (ev) => {
        memory.set("facts.filter", ev.target.value);
        /* a filter is shareable: the hash carries it, and replaceState keeps
         * typing out of the history (a page change is still a navigation) */
        memory.syncHash("facts", new URLSearchParams({ q: ev.target.value }));
        paint();
      },
    });
    const summary = text("");
    const body = region(() => groups());

    function groups() {
      const needle = String(memory.get("facts.filter", "")).trim().toLowerCase();
      const keys = Object.keys(facts).sort();
      const shown = keys.filter((k) => !needle || k.toLowerCase().includes(needle));
      const buckets = new Map();
      for (const key of shown) {
        const group = key.split(".")[0];
        if (!buckets.has(group)) buckets.set(group, []);
        buckets.get(group).push(key);
      }
      const frag = document.createDocumentFragment();
      for (const [group, list] of [...buckets.entries()].sort()) {
        frag.append(h("h3", { text: group + " (" + list.length + ")" }));
        frag.append(tableWrap(table([t("facts.col.fact"), t("facts.col.value")],
          list.map((k) => [k, String(facts[k])]))));
      }
      if (!shown.length) frag.append(emptyState(t("facts.noMatch")));
      return frag;
    }

    function paint() {
      const needle = String(memory.get("facts.filter", "")).trim().toLowerCase();
      const keys = Object.keys(facts);
      const shown = needle ? keys.filter((k) => k.toLowerCase().includes(needle)).length : keys.length;
      summary.set(t("facts.summary", { shown, total: keys.length, age: ageAgo(ageOf) }));
      body.update(ctx, String(memory.get("facts.filter", "")) + "|" + digest(JSON.stringify(facts)));
    }

    const root = h("div", {},
      pageHeader(t("facts.title"), t("facts.help")),
      box(null, {},
        toolbar([input], [h("span", { class: "muted small" }, summary.node)]),
        body.node));

    return {
      root,
      async update(c) {
        const res = await c.api.facts();
        if (res.status !== 200 || !res.data) {
          summary.set(t("facts.unavailable", {
            why: (res.data && res.data.error && res.data.error.message) || t("common.noDetail"),
          }));
          return;
        }
        facts = res.data.facts || {};
        ageOf = res.data.age_ms;
        paint();
      },
    };
  },
};
