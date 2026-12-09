/* Health: 54 registered checks with verdict filter, search, and live ticking ages. */
import { h, badge, pageHeader, box, statGrid, statTile, toolbar, segmented, tableWrap, emptyState } from "../ui.js";
import { region, tableRegion, text, bindTexts } from "../view.js";
import * as memory from "../state.js";
import { t, word, age, ageAgo } from "../i18n/index.js";

function sinceAge(ms, nowMs, uptimeMs) {
  if (typeof ms !== "number") return -1;
  if (ms > 1e11) return nowMs - ms;
  if (typeof uptimeMs === "number") return uptimeMs - ms;
  return -1;
}

function isBearerStandby(id, check, facts) {
  if (id !== "bearer.path" || (check && check.value || "unknown") !== "unknown") return false;
  return (facts && facts["modem.path_active"] === "0") ||
    String((check && check.detail) || "").indexOf("standby") === 0;
}

export default {
  mount(ctx) {
    let lastSnap = ctx.snap;

    const line = text("");
    const pills = region((c) => {
      const doc = (c.snap.health && c.snap.health.doc) || {};
      const counts = doc.counts || {};
      return statGrid(
        statTile(word("state", "ok"), counts.ok === undefined ? "?" : counts.ok, null, "ok"),
        statTile(word("state", "degraded"), counts.degraded === undefined ? "?" : counts.degraded, null, "degraded"),
        statTile(word("state", "down"), counts.down === undefined ? "?" : counts.down, null, "down"),
        statTile(word("state", "unknown"), counts.unknown === undefined ? "?" : counts.unknown, null, "unknown")
      );
    });

    const filterInput = h("input", {
      type: "search",
      placeholder: t("health.search"),
      "data-filter": "1",
      value: memory.get("health.q", ""),
      oninput: (ev) => {
        memory.set("health.q", ev.target.value);
        refreshTable();
      },
    });

    const seg = segmented([
      { value: "all", label: t("health.filter.all") },
      { value: "ok", label: word("state", "ok") },
      { value: "degraded", label: word("state", "degraded") },
      { value: "down", label: word("state", "down") },
      { value: "unknown", label: word("state", "unknown") },
    ], memory.get("health.filter", "all"), (val) => {
      memory.set("health.filter", val);
      refreshTable();
    });

    const emptyBox = emptyState(t("health.noMatch"));
    emptyBox.hidden = true;

    function checkItems(c) {
      const doc = (c.snap.health && c.snap.health.doc) || {};
      const facts = (c.snap.state && c.snap.state.doc && c.snap.state.doc.facts) || {};
      const checks = doc.checks || {};
      const want = memory.get("health.filter", "all");
      const needle = String(memory.get("health.q", "")).trim().toLowerCase();
      const items = Object.keys(checks).sort().filter((id) => {
        const check = checks[id] || {};
        if (want !== "all" && (check.value || "unknown") !== want) return false;
        if (needle) {
          const detail = String(check.detail || "").toLowerCase();
          if (id.toLowerCase().indexOf(needle) < 0 && detail.indexOf(needle) < 0) return false;
        }
        return true;
      }).map((id) => {
        const check = checks[id] || {};
        const standby = isBearerStandby(id, check, facts);
        return {
          key: id,
          sig: [check.value, check.sev, check.level, standby].join("|"),
          cells: [
            id,
            standby ? badge("unknown", t("health.standby")) : badge(check.value),
            check.sev || "",
            check.level || "",
            h("span", { "data-since": id }),
            h("span", { "data-detail": id }),
          ],
        };
      });
      emptyBox.hidden = items.length > 0;
      return items;
    }

    function bindTicking(root, snap) {
      const doc = (snap.health && snap.health.doc) || {};
      const facts = (snap.state && snap.state.doc && snap.state.doc.facts) || {};
      const checks = doc.checks || {};
      const now = snap.now_ms || 0;
      const uptime = typeof doc.uptime_ms === "number" ? doc.uptime_ms : null;
      bindTexts(root, "data-since", (id) => age(sinceAge((checks[id] || {}).since_ms, now, uptime)));
      bindTexts(root, "data-detail", (id) => {
        const check = checks[id] || {};
        return isBearerStandby(id, check, facts) ? t("health.bearerStandby") : (check.detail || "");
      });
    }

    const checksTable = tableRegion(
      [t("health.col.check"), t("health.col.value"), t("health.col.sev"),
        t("health.col.level"), t("health.col.since"), t("health.col.detail")],
      checkItems);

    function refreshTable() {
      if (!lastSnap) return;
      checksTable.update({ snap: lastSnap });
      bindTicking(checksTable.node, lastSnap);
    }

    const root = h("div", {},
      pageHeader(t("health.title"), line.node),
      pills.node,
      box(t("health.tableTitle"), {
        flush: true,
        right: toolbar([seg], [filterInput]),
      }, tableWrap(checksTable.node), emptyBox));

    return {
      root,
      update(c) {
        lastSnap = c.snap;
        const hl = c.snap.health || {};
        const doc = hl.doc || {};
        const counts = doc.counts || {};
        const overall = doc.overall || "unknown";
        pills.update(c, [counts.ok, counts.degraded, counts.down, counts.unknown].join("/"));
        line.set(doc.state
          ? t("health.lineGen", {
            overall: word("state", overall),
            age: ageAgo(hl.age_ms),
            generation: doc.state.generation,
            genAge: ageAgo(doc.state.age_ms),
          })
          : t("health.line", { overall: word("state", overall), age: ageAgo(hl.age_ms) }));
        checksTable.update(c);
        bindTicking(checksTable.node, c.snap);
      },
    };
  },
};
