/* DOM helpers and Primer primitives. Every device string enters through
 * textContent; the log lines, SSIDs and hostnames this renders are untrusted
 * input, so the page never builds markup from a string. tools/check/webcheck.py
 * enforces that mechanically. */
import { word, errText } from "./i18n/index.js";

export function h(tag, props, ...kids) {
  const el = document.createElement(tag);
  if (props) {
    for (const key of Object.keys(props)) {
      const value = props[key];
      if (value === null || value === undefined || value === false) continue;
      if (key === "class") el.className = String(value);
      else if (key === "text") el.textContent = String(value);
      else if (key.startsWith("on") && typeof value === "function") {
        el.addEventListener(key.slice(2).toLowerCase(), value);
      } else if (key === "value") el.value = String(value);
      else el.setAttribute(key, String(value));
    }
  }
  for (const kid of kids.flat(4)) {
    if (kid === null || kid === undefined || kid === false) continue;
    el.append(kid instanceof Node ? kid : document.createTextNode(String(kid)));
  }
  return el;
}

export function badge(value, labelText) {
  const w = String(value || "unknown");
  return h("span", { class: "badge v-" + w }, labelText || word("state", w));
}

export function pill(value, labelText) {
  return h("div", { class: "pill" }, h("b", { text: String(value) }), h("span", { text: labelText }));
}

export function card(title, ...kids) {
  const body = [h("h2", { text: title })];
  if (title === null) body.length = 0;
  body.push(...kids);
  return h("section", { class: "card" }, ...body);
}

export function pageHeader(title, subtitle, ...actions) {
  const head = h("div", {},
    h("h1", { text: title }),
    subtitle
      ? (subtitle instanceof Node
          ? h("p", { class: "page-sub" }, subtitle)
          : h("p", { class: "page-sub", text: subtitle }))
      : null);
  const actList = actions.flat(2).filter(Boolean);
  return h("header", { class: "page-header" },
    head,
    actList.length ? h("div", { class: "page-actions" }, ...actList) : null);
}

export function box(title, opts, ...kids) {
  const options = opts && typeof opts === "object" && !(opts instanceof Node) ? opts : {};
  const rest = opts && typeof opts === "object" && !(opts instanceof Node) ? kids : [opts, ...kids];
  const header = title !== null && title !== undefined
    ? h("div", { class: "box-header" },
        h("h2", { class: "box-title", text: title }),
        options.right || null)
    : null;
  const bodyClass = "box-body" + (options.flush ? " flush" : "");
  return h("section", { class: "box" }, header, h("div", { class: bodyClass }, ...rest));
}

export function statTile(labelText, value, meta, tone) {
  const cls = "stat-tile" + (tone ? " t-" + tone : "");
  return h("div", { class: cls },
    h("div", { class: "stat-top" },
      h("span", { class: "stat-label", text: labelText }),
      h("span", { class: "stat-dot", "aria-hidden": "true" })),
    h("div", { class: "stat-value", text: String(value === undefined || value === null ? "" : value) }),
    meta ? h("div", { class: "stat-meta", text: String(meta) }) : null);
}

export function statGrid(...tiles) {
  return h("div", { class: "stat-grid" }, ...tiles);
}

export function flash(tone, title, body, ...actions) {
  const cls = "flash flash-" + (tone || "info");
  const textCol = h("div", { class: "flash-main" },
    title ? h("div", { class: "flash-title", text: title }) : null,
    body ? (body instanceof Node ? body : h("p", { class: "flash-body", text: String(body) })) : null);
  const actList = actions.flat(2).filter(Boolean);
  return h("div", { class: cls, role: tone === "danger" ? "alert" : "status" },
    textCol,
    actList.length ? h("div", { class: "row" }, ...actList) : null);
}

export function toolbar(leftKids, rightKids) {
  const left = Array.isArray(leftKids) ? leftKids : (leftKids ? [leftKids] : []);
  const right = Array.isArray(rightKids) ? rightKids : (rightKids ? [rightKids] : []);
  return h("div", { class: "toolbar" },
    left.length ? h("div", { class: "toolbar-group" }, ...left) : null,
    right.length ? h("div", { class: "toolbar-group" }, ...right) : null);
}

export function fieldRow(labelText, inputEl, hint) {
  return h("div", { class: "field-row" },
    h("label", { text: labelText }),
    inputEl,
    hint ? h("span", { class: "field-hint", text: hint }) : null);
}

export function segmented(options, current, onChange) {
  const wrap = h("div", { class: "segmented", role: "group" });
  const btns = [];
  function sync(active) {
    for (const [val, btn] of btns) {
      const on = val === active;
      btn.classList.toggle("on", on);
      btn.setAttribute("aria-pressed", on ? "true" : "false");
    }
  }
  for (const opt of options) {
    const btn = h("button", {
      type: "button",
      class: "chip" + (opt.value === current ? " on" : ""),
      "aria-pressed": opt.value === current ? "true" : "false",
      text: opt.label,
      onclick: () => {
        sync(opt.value);
        if (onChange) onChange(opt.value);
      },
    });
    btns.push([opt.value, btn]);
    wrap.append(btn);
  }
  wrap._sync = sync;
  return wrap;
}

export function tableWrap(node) {
  return h("div", { class: "table-wrap" }, node);
}

export function emptyState(title, detail) {
  return h("div", { class: "empty-state" },
    h("h4", { text: title }),
    detail ? h("p", { text: detail }) : null);
}

export function kv(pairs) {
  const dl = h("dl", { class: "kv" });
  for (const [key, value] of pairs) {
    if (value === undefined) continue;
    dl.append(h("dt", { text: key }), h("dd", {}, value instanceof Node ? value : String(value)));
  }
  return dl;
}

export function grid(headers) {
  const thead = h("thead", {}, h("tr", {}, ...headers.map((t) => h("th", { text: t }))));
  const tbody = h("tbody", {});
  return { table: h("table", {}, thead, tbody), tbody };
}

export function table(headers, rows) {
  const g = grid(headers);
  for (const row of rows) {
    const tr = h("tr", {});
    for (const cell of row) {
      const td = h("td", {});
      if (cell && cell.nodeType) td.append(cell);
      else td.textContent = cell === null || cell === undefined ? "" : String(cell);
      tr.append(td);
    }
    g.tbody.append(tr);
  }
  return g.table;
}

export function details(summary, ...kids) {
  return h("details", {}, h("summary", { text: summary }), ...kids);
}

export function pre(text) {
  return h("pre", { text: String(text === undefined ? "" : text) });
}

export function digest(text) {
  let hval = 2166136261;
  for (let i = 0; i < text.length; i += 1) {
    hval ^= text.charCodeAt(i);
    hval = Math.imul(hval, 16777619);
  }
  return (hval >>> 0).toString(36);
}

export function errLine(code, message) {
  return errText(code, message);
}

export function errCard(res, what) {
  const e = (res && res.data && res.data.error) || {};
  return card(what, h("p", { class: "error", text: errLine(e.code, e.message) }));
}
