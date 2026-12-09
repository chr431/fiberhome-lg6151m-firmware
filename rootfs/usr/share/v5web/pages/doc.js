/* Documents: one producer document, raw, with its age.
 *
 * The picker is the operator's; the body is the producer's. A document that
 * cannot be read is an error card, never stale prose from the last read. */
import { h, pageHeader, box, toolbar, errCard } from "../ui.js";
import { text } from "../view.js";
import * as memory from "../state.js";
import { t, ageAgo } from "../i18n/index.js";

const SOURCES = [
  ["netd", "STATUS"], ["netd", "DUMP"], ["super", "STATUS"], ["uplink", "STATUS"],
  ["state", "STATUS"], ["health", "STATUS"],
];

function copyPlainFallback(value) {
  const ta = h("textarea", { class: "copy-tmp", readonly: "readonly" });
  ta.value = value;
  document.body.appendChild(ta);
  ta.select();
  ta.setSelectionRange(0, value.length);
  let ok = false;
  try { ok = document.execCommand("copy"); } catch (_) { ok = false; }
  ta.remove();
  return ok;
}

async function copyText(value) {
  if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
    try {
      await navigator.clipboard.writeText(value);
      return true;
    } catch (_) {
      /* Fall back to textarea selection on plain-HTTP origins. */
    }
  }
  return copyPlainFallback(value);
}

export default {
  mount(ctx) {
    let lastCtx = ctx;
    let doc = null;
    let reqSeq = 0;
    let mode = "";
    let lastText = "";
    let lastErrSig = "";
    let copyUntil = 0;

    const saved = Number(memory.get("doc.pick", 1)) || 0;
    let pick = saved >= 0 && saved < SOURCES.length ? saved : 1;

    const copyStatus = text("");
    const meta = text("");
    const bodyHost = h("div", {});
    const preEl = h("pre", {});

    function clearCopyStatus() {
      copyUntil = 0;
      copyStatus.set("");
    }

    const copyBtn = h("button", {
      type: "button",
      class: "ghost",
      disabled: "disabled",
      text: t("doc.copy"),
      onclick: async () => {
        if (!lastText) return;
        const ok = await copyText(lastText);
        copyUntil = Date.now() + 2000;
        copyStatus.set(t(ok ? "doc.copied" : "doc.copyFailed"));
      },
    });

    const select = h("select", {
      onchange: (ev) => {
        pick = Number(ev.target.value) || 0;
        memory.set("doc.pick", pick);
        doc = null;
        clearCopyStatus();
        preEl.scrollTop = 0;
        preEl.scrollLeft = 0;
        paint();
        reload(lastCtx);
      },
    }, ...SOURCES.map(([src, verb], i) => h("option", { value: String(i), selected: i === pick ? "selected" : null }, src + " " + verb)));

    async function reload(c) {
      const seq = ++reqSeq;
      const [src, verb] = SOURCES[pick];
      const res = await c.api.doc(src, verb);
      if (seq !== reqSeq) return;
      doc = res;
      paint();
    }

    function paint() {
      const [src, verb] = SOURCES[pick];
      if (copyUntil && Date.now() >= copyUntil) clearCopyStatus();
      if (!doc) {
        lastText = "";
        copyBtn.disabled = true;
        if (mode !== "empty") {
          bodyHost.replaceChildren(h("p", { class: "muted", text: t("common.notRead") }));
          mode = "empty";
          lastErrSig = "";
        }
      } else if (doc.status !== 200) {
        lastText = "";
        copyBtn.disabled = true;
        const errSig = String(doc.status) + "|" + JSON.stringify(doc.data || null);
        if (mode !== "error" || errSig !== lastErrSig) {
          bodyHost.replaceChildren(errCard(doc, t("doc.title")));
          mode = "error";
          lastErrSig = errSig;
        }
      } else {
        const formatted = JSON.stringify(doc.data.doc, null, 2);
        copyBtn.disabled = false;
        if (mode !== "ok") {
          bodyHost.replaceChildren(preEl);
          mode = "ok";
          lastErrSig = "";
        }
        if (formatted !== lastText) {
          const sx = preEl.scrollLeft;
          const sy = preEl.scrollTop;
          preEl.textContent = formatted;
          preEl.scrollLeft = sx;
          preEl.scrollTop = sy;
          lastText = formatted;
        }
      }
      meta.set(doc && doc.status === 200
        ? t("doc.meta", { src, verb, age: ageAgo(doc.data.age_ms) })
        : t("doc.metaBare", { src, verb }));
    }

    const root = h("div", {},
      pageHeader(t("doc.title"), null),
      box(null, {},
        toolbar(
          [select, copyBtn, h("span", { class: "muted small" }, copyStatus.node)],
          [h("span", { class: "muted small" }, meta.node)]),
        bodyHost));

    return {
      root,
      async update(c) {
        lastCtx = c;
        await reload(c);
      },
      destroy() {
        clearCopyStatus();
      },
    };
  },
};
