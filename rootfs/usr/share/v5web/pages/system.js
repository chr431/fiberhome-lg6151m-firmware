/* System: the units the supervisor runs, the verbs it accepts, and the two
 * things an operator does to the box as a whole - take its logs away, or
 * restart it.
 *
 * A verb is a request, not a promise: the answer says accepted or refused, and
 * the row's own state is the verdict on the next poll. A scheduled reboot is
 * the exception to that shape: the session ends with it, so the page stops
 * asking and says so instead of painting a box that is no longer there. */
import { h, pageHeader, box, tableWrap, badge } from "../ui.js";
import { tableRegion, text, bindTexts } from "../view.js";
import * as memory from "../state.js";
import { t, age, errText } from "../i18n/index.js";

function sinceAge(ms, nowMs, uptimeMs) {
  if (typeof ms !== "number") return -1;
  if (ms > 1e11) return nowMs - ms;
  if (typeof uptimeMs === "number") return uptimeMs - ms;
  return -1;
}

function isOneshot(u) {
  return Boolean(u && u.oneshot === true);
}

function isOneshotDone(u) {
  return isOneshot(u) && u.state === "stopped" && (u.last_status === 0 || u.last_status === undefined);
}

/* The verb is the server's word; the button and the sentence are ours. Written
 * as three literal lookups so the gate can see every key. */
function verbLabel(verb) {
  if (verb === "restart") return t("system.restart");
  if (verb === "stop") return t("system.stop");
  return t("system.start");
}

export default {
  mount(ctx) {
    const msg = text("");
    let busy = false;

    /* The reboot is asked twice: one click reveals the confirmation, and only
     * the second click sends. After a 202 the page stops asking the box for
     * anything - what it still shows is what it last knew, and the shell's own
     * poll is what reports the box gone. It never pretends the box is fine. */
    let stage = 0;       /* 0 idle, 1 asked, 2 scheduled */
    let frozen = false;  /* a reboot was scheduled: no more fetching here */

    const rebootMsg = text("");
    const askBtn = h("button", { type: "button", class: "ghost danger", text: t("system.rebootAsk") });
    const yesBtn = h("button", { type: "button", class: "primary", text: t("system.rebootConfirm") });
    const noBtn = h("button", { type: "button", class: "ghost", text: t("system.rebootCancel") });
    const rebootRow = h("div", { class: "row" });

    function paintReboot() {
      if (stage === 0) rebootRow.replaceChildren(askBtn);
      else if (stage === 1) rebootRow.replaceChildren(yesBtn, noBtn);
      else rebootRow.replaceChildren(badge("down", t("system.rebooting")));
    }

    askBtn.addEventListener("click", () => {
      stage = 1;
      rebootMsg.set(t("system.rebootSure"));
      paintReboot();
    });

    noBtn.addEventListener("click", () => {
      stage = 0;
      rebootMsg.set("");
      paintReboot();
    });

    yesBtn.addEventListener("click", async () => {
      if (busy || stage === 2) return;
      busy = true;
      rebootMsg.set(t("system.rebootSending"));
      const res = await ctx.api.reboot(ctx.csrf);
      busy = false;
      if (res.status === 202 || (res.status === 200 && res.data && res.data.reboot)) {
        stage = 2;
        frozen = true;
        rebootMsg.set(t("system.rebootScheduled"));
        paintReboot();
        return;
      }
      const err = (res.data && res.data.error) || {};
      rebootMsg.set(t("system.rebootFailed", {
        line: errText(err.code === undefined ? res.status : err.code, err.message),
      }));
      stage = 1;
      paintReboot();
    });

    paintReboot();

    /* Two plain links: the session cookie travels with the request, the box
     * answers the file, and no script is involved. The log file is the one the
     * Logs page is reading - state.js remembers that choice. */
    function logFile() {
      const saved = memory.get("logs.file", "");
      return saved || "v5.log";
    }

    const units = tableRegion(
      [t("system.col.unit"), t("system.col.state"), t("system.col.pid"),
        t("system.col.restarts"), t("system.col.up"), t("system.col.actions")],
      (c) => {
        const services = (c.snap.services && c.snap.services.doc && c.snap.services.doc.services) || {};
        return Object.keys(services).sort().map((name) => {
          const unit = services[name] || {};
          const act = (verb) => async () => {
            msg.set(t("system.acting", { action: verbLabel(verb), unit: name }));
            const res = await ctx.api.action(name, verb, ctx.csrf);
            if (res.status === 200) {
              msg.set(t("system.result", {
                action: verbLabel(verb),
                unit: name,
                verdict: res.data && res.data.accepted ? t("system.accepted") : t("system.refused"),
              }));
              ctx.refresh();
            } else {
              const err = (res.data && res.data.error) || {};
              msg.set(t("system.failed", {
                action: verbLabel(verb),
                unit: name,
                line: errText(err.code || res.status, err.message),
              }));
            }
          };
          const one = isOneshot(unit);
          const done = isOneshotDone(unit);
          const stateBadge = done
            ? badge("ok", t("system.oneshotDone"))
            : (one && unit.state === "stopped")
              ? badge("degraded", t("system.oneshotFailed"))
              : badge(unit.state || "?");
          const actions = one
            ? (unit.state === "running"
                ? h("span", { class: "row" },
                    h("button", { type: "button", class: "ghost danger", onclick: act("stop") }, t("system.stop")))
                : h("span", { class: "row" },
                    h("button", { type: "button", class: "ghost", onclick: act("start") }, t("system.runOnce"))))
            : h("span", { class: "row" },
                h("button", { type: "button", class: "ghost", onclick: act("restart") }, t("system.restart")),
                h("button", { type: "button", class: "ghost danger", onclick: act("stop") }, t("system.stop")),
                h("button", { type: "button", class: "ghost", onclick: act("start") }, t("system.start")));
          return {
            key: name,
            sig: [unit.state, unit.pid, unit.restarts, unit.oneshot, unit.last_status].join("|"),
            cells: [
              name,
              stateBadge,
              unit.pid ? String(unit.pid) : "-",
              String(unit.restarts || 0),
              h("span", { "data-up": name }),
              actions,
            ],
          };
        });
      });

    const root = h("div", {},
      pageHeader(t("system.title"), null),
      box(t("system.title"), {},
        h("p", { class: "small muted" }, msg.node),
        tableWrap(units.node)),
      box(t("system.rebootTitle"), {},
        h("p", { class: "muted small" }, t("system.rebootIntro")),
        rebootRow,
        h("p", { class: "small muted" }, rebootMsg.node)),
      box(t("system.downloads"), {},
        h("p", {},
          h("a", { href: "/api/v1/logs?file=" + encodeURIComponent(logFile()) + "&download=1" },
            t("system.dlLogs", { file: logFile() })),
          h("span", { class: "muted" }, " / "),
          h("a", { href: "/api/v1/facts?download=1" }, t("system.dlFacts")))));

    return {
      root,
      update(c) {
        if (frozen) return;
        units.update(c);
        const services = (c.snap.services && c.snap.services.doc && c.snap.services.doc.services) || {};
        const sup = c.snap.services && c.snap.services.doc ? c.snap.services.doc.super : null;
        const uptime = sup ? sup.uptime_ms : null;
        const now = c.snap.now_ms || 0;
        bindTexts(units.node, "data-up", (name) => {
          const unit = services[name] || {};
          if (unit.state !== "running") return "-";
          return age(sinceAge(unit.since_ms, now, uptime));
        });
      },
    };
  },
};
