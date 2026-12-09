/* Regions: the unit of "only redraw what moved".
 *
 * A region is a box with a signature. The poll hands it the snapshot; when the
 * signature is the same string the box is not touched at all - no DOM
 * replacement, no scroll jump, no lost focus. A table region keeps its rows and
 * reconciles them by key, so a changed row is a changed row and not a new page.
 */

export const stats = { updates: 0, skips: 0 };

function findKey(node, key) {
  for (const el of node.querySelectorAll("[data-key]")) {
    if (el.dataset.key === key) return el;
  }
  return null;
}

function focused(node) {
  const el = document.activeElement;
  if (!el || !node.contains(el) || !el.dataset || !el.dataset.key) return null;
  return {
    key: el.dataset.key,
    start: typeof el.selectionStart === "number" ? el.selectionStart : null,
    end: typeof el.selectionEnd === "number" ? el.selectionEnd : null,
  };
}

function restore(node, saved) {
  if (!saved) return;
  const el = findKey(node, saved.key);
  if (!el) return;
  el.focus();
  if (saved.start !== null && typeof el.setSelectionRange === "function") {
    try {
      el.setSelectionRange(saved.start, saved.end);
    } catch (err) {
      /* not a text input */
    }
  }
}

export function region(draw) {
  const node = document.createElement("div");
  node.className = "region";
  let sig = null;
  let drawn = false;
  return {
    node,
    update(ctx, nextSig) {
      if (drawn && sig === nextSig) {
        stats.skips += 1;
        return false;
      }
      const where = focused(node);
      sig = nextSig;
      drawn = true;
      stats.updates += 1;
      node.replaceChildren(draw(ctx));
      restore(node, where);
      return true;
    },
  };
}

/* A text handle: the age badges tick every second, and a ticking age is never a
 * reason to rebuild a table. */
export function text(initial) {
  const node = document.createElement("span");
  if (initial !== undefined && initial !== null) node.textContent = String(initial);
  return {
    node,
    set(value) {
      const next = String(value === undefined || value === null ? "" : value);
      if (node.textContent !== next) node.textContent = next;
    },
  };
}

/* Cells that tick are bound, not rebuilt: an age in a table cell changes every
 * second, and a second is not a reason to rebuild the row. */
export function bindTexts(root, attr, textOf) {
  for (const el of root.querySelectorAll("[" + attr + "]")) {
    const next = String(textOf(el.getAttribute(attr)) || "");
    if (el.textContent !== next) el.textContent = next;
  }
}

/* Keyed reconciliation. Items are {key, sig, cells}; unchanged rows keep their
 * <tr>, changed ones are rebuilt, and the order follows the data. Returns the
 * number of rows created or replaced. */
export function rows(tbody, items, build) {
  const existing = new Map();
  for (const tr of Array.from(tbody.children)) existing.set(tr.dataset.key, tr);
  let prev = null;
  let changed = 0;
  for (const item of items) {
    let tr = existing.get(item.key);
    if (tr && tr.dataset.sig === item.sig) {
      existing.delete(item.key);
    } else {
      const fresh = build(item);
      fresh.dataset.key = item.key;
      fresh.dataset.sig = item.sig;
      if (tr) tr.replaceWith(fresh);
      tr = fresh;
      changed += 1;
      existing.delete(item.key);
    }
    if (prev === null) {
      if (tbody.firstChild !== tr) tbody.prepend(tr);
    } else if (prev.nextSibling !== tr) {
      tbody.insertBefore(tr, prev.nextSibling);
    }
    prev = tr;
  }
  for (const tr of existing.values()) {
    tr.remove();
    changed += 1;
  }
  return changed;
}

/* A table that keeps its skeleton: headers once, rows by key. */
export function tableRegion(headers, rowsOf) {
  const thead = document.createElement("thead");
  const headRow = document.createElement("tr");
  for (const title of headers) {
    const th = document.createElement("th");
    th.textContent = title;
    headRow.append(th);
  }
  thead.append(headRow);
  const tbody = document.createElement("tbody");
  const table = document.createElement("table");
  table.append(thead, tbody);
  let first = true;
  return {
    node: table,
    update(ctx) {
      const items = rowsOf(ctx) || [];
      const changed = rows(tbody, items, (item) => {
        const tr = document.createElement("tr");
        for (const cell of item.cells) {
          const td = document.createElement("td");
          if (cell && cell.nodeType) td.append(cell);
          else td.textContent = cell === null || cell === undefined ? "" : String(cell);
          tr.append(td);
        }
        return tr;
      });
      if (first) {
        first = false;
        stats.updates += 1;
      } else if (changed > 0) {
        stats.updates += 1;
      } else {
        stats.skips += 1;
      }
    },
  };
}
