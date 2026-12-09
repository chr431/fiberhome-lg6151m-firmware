/* LAN: the address pool this box hands out, and who holds one.
 *
 * The pool card is the v5.control.v1 domain "dhcp", whose data is the whole
 * v5.dhcp.v1 document: the page posts that document back with only this pool's
 * four fields moved. Everything below the card is read-only - the pools as the
 * daemon rendered them, the leases, the bridges. */
import { h, pageHeader, box, tableWrap, details, kv } from "../ui.js";
import { tableRegion, text } from "../view.js";
import { t, ageAgo, date, errText } from "../i18n/index.js";

/* The box's read-back as label/value pairs. One level is flattened because a
 * verifier reports a small object of scalars; anything deeper is shown as JSON
 * rather than guessed at. Kept local: a helper module under pages/ would be a
 * dead asset (webcheck) and ui.js is not this round's file. */
function pairsOf(obj) {
  const out = [];
  for (const key of Object.keys(obj || {})) {
    const v = obj[key];
    if (v === null || v === undefined) continue;
    if (typeof v !== "object") {
      out.push([key, String(v)]);
      continue;
    }
    for (const sub of Object.keys(v)) {
      const sv = v[sub];
      if (sv === null || sv === undefined) continue;
      out.push([key + "." + sub, typeof sv === "object" ? JSON.stringify(sv) : String(sv)]);
    }
  }
  return out;
}

const cache = { at: 0, net: null, dhcp: null };

async function load(ctx) {
  const now = Date.now();
  if (now - cache.at < 2000 && cache.net && cache.dhcp) return cache;
  const [net, dhcp] = await Promise.all([ctx.api.net(), ctx.api.dhcp()]);
  cache.at = now;
  cache.net = net;
  cache.dhcp = dhcp;
  return cache;
}

function linksOf(net, wantModem) {
  const links = (net && net.data && net.data.state && net.data.state.links) || [];
  return links.filter((l) => /^ccmni/.test(String(l.name)) === wantModem);
}

function linkItems(net, wantModem) {
  return linksOf(net, wantModem).map((l) => ({
    key: l.name,
    sig: [l.up, l.operstate, l.master, l.mtu].join("|"),
    cells: [l.name, l.kind || "", l.up ? t("common.yes") : t("common.no"), String(l.mtu),
      l.operstate || "", l.master || "-", l.mac || ""],
  }));
}

function addrItems(net) {
  const addrs = (net && net.data && net.data.state && net.data.state.addresses) || [];
  return addrs.map((a) => ({
    key: a.interface + "/" + a.address,
    sig: String(a.prefix),
    cells: [a.interface, a.address, String(a.prefix)],
  }));
}

function poolItems(dhcp) {
  const pools = (dhcp && dhcp.data && dhcp.data.model && dhcp.data.model.pools) || [];
  return pools.map((p) => ({
    key: p.name || String(p.interface),
    sig: [p.network, p.prefix, p.range_start, p.range_end, p.lease_time, p.gateway].join("|"),
    cells: [p.name || "-", p.interface || "-", (p.network || "") + "/" + (p.prefix || ""),
      (p.range_start || "-") + " - " + (p.range_end || "-"), p.lease_time || "", p.gateway || ""],
  }));
}

function leaseItems(dhcp) {
  const leases = (dhcp && dhcp.data && dhcp.data.leases) || [];
  return leases.map((l) => ({
    key: l.ip + "/" + l.mac,
    sig: [l.host, l.expiry].join("|"),
    cells: [l.ip, l.mac, l.host || "-", date(l.expiry)],
  }));
}

export default {
  mount(ctx) {
    const pool = text();

    /* The pool card. The document is adopted only while nothing here is dirty,
     * and a save posts the loaded document with this pool's fields moved. */
    const DOMAIN = "dhcp";
    let doc = null;
    let loaded = false;
    let baseSig = "";
    let dirty = false;
    let busy = false;

    const poolOn = h("input", { type: "checkbox" });
    const poolStart = h("input", { size: "16", placeholder: "192.168.9.100" });
    const poolEnd = h("input", { size: "16", placeholder: "192.168.9.199" });
    const poolLease = h("input", { size: "8", placeholder: "12h" });
    const poolMsg = text("");
    const poolWhy = text("");
    const poolProof = h("div", {});

    for (const field of [poolOn, poolStart, poolEnd, poolLease]) {
      field.addEventListener("input", markDirty);
      field.addEventListener("change", markDirty);
    }

    function markDirty() {
      if (dirty) return;
      dirty = true;
      poolMsg.set(t("ctl.dirty"));
    }

    function sigOf(data) {
      return JSON.stringify(data || null);
    }

    /* The pool this card edits: the one named "lan", else the first the
     * document has. The rest of the document is posted back untouched. */
    function poolOf(docIn) {
      const pools = docIn && Array.isArray(docIn.pools) ? docIn.pools : [];
      return pools.find((p) => p && p.name === "lan") || pools[0] || null;
    }

    function paintProof(verify) {
      poolProof.replaceChildren();
      const pairs = pairsOf(verify);
      if (!pairs.length) {
        poolProof.append(h("p", { class: "muted small", text: t("ctl.noVerify") }));
        return;
      }
      poolProof.append(h("p", { class: "muted small", text: t("ctl.verify") }), kv(pairs));
    }

    function adopt(view) {
      doc = view.data || null;
      const p = poolOf(doc);
      baseSig = sigOf(doc);
      dirty = false;
      loaded = true;
      if (!p) {
        poolMsg.set(t("lan.poolNone"));
        return;
      }
      poolOn.checked = p.enabled !== false;
      poolStart.value = String(p.range_start === undefined || p.range_start === null ? "" : p.range_start);
      poolEnd.value = String(p.range_end === undefined || p.range_end === null ? "" : p.range_end);
      poolLease.value = String(p.lease_time === undefined || p.lease_time === null ? "" : p.lease_time);
      poolMsg.set(t("lan.poolInForce", {
        start: poolStart.value || "-",
        end: poolEnd.value || "-",
      }));
    }

    /* One answer, three shapes: applied, unchanged, or the box's own refusal.
     * A 502 is the revert with its reason - never "saved". */
    function accept(out) {
      const body = out.data || {};
      if (out.status === 200) {
        dirty = false;
        if (body.applied === false || body.unchanged === true) {
          poolMsg.set(t("ctl.unchanged"));
        } else {
          const changed = Array.isArray(body.changed) && body.changed.length
            ? body.changed.join(", ") : t("common.none");
          poolMsg.set(t("ctl.applied", { changed }));
        }
        /* No forced remount: the next poll adopts the document, and a remount
         * here would throw the box's own answer - and the read-back - away. */
        paintProof(body.verify);
        return;
      }
      if (body.ok === false && body.reverted) {
        poolMsg.set(t("ctl.reverted", { reason: body.reason || t("common.noDetail") }));
        return;
      }
      const err = body.error || {};
      poolMsg.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    async function savePool() {
      if (busy) return;
      if (!doc) {
        poolMsg.set(t("lan.poolNone"));
        return;
      }
      const start = poolStart.value.trim();
      const end = poolEnd.value.trim();
      if (!start || !end) {
        poolMsg.set(t("lan.needRange"));
        return;
      }
      const next = JSON.parse(JSON.stringify(doc));
      const p = poolOf(next);
      if (!p) {
        poolMsg.set(t("lan.poolNone"));
        return;
      }
      p.enabled = poolOn.checked;
      p.range_start = start;
      p.range_end = end;
      const lease = poolLease.value.trim();
      if (lease) p.lease_time = lease;
      busy = true;
      poolMsg.set(t("ctl.saving"));
      const out = await ctx.api.controlSave(DOMAIN, next, ctx.csrf);
      busy = false;
      accept(out);
    }

    async function resetPool() {
      if (busy) return;
      busy = true;
      poolMsg.set(t("ctl.resetting"));
      const out = await ctx.api.controlReset(DOMAIN, ctx.csrf);
      busy = false;
      accept(out);
    }

    const control = box(t("lan.poolTitle"), {},
      h("p", { class: "muted small" }, t("lan.poolIntro")),
      h("div", { class: "row" },
        h("label", {}, poolOn, " ", t("lan.poolEnabled")),
        h("label", { text: t("lan.poolStart") }), poolStart,
        h("label", { text: t("lan.poolEnd") }), poolEnd,
        h("label", { text: t("lan.poolLease") }), poolLease,
        h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: savePool }),
        h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: resetPool })),
      h("p", { class: "small muted" }, poolMsg.node),
      h("p", { class: "small muted" }, poolWhy.node),
      poolProof);

    /* Type-C USB LAN switch: v5.control.v1 domain "usb" (lan_bridge: true|false). */
    const USB_DOMAIN = "usb";
    let usbLoaded = false;
    let usbBaseSig = "";
    let usbDirty = false;
    let usbBusy = false;

    const usbOn = h("input", { type: "checkbox" });
    const usbMsg = text("");
    const usbWhy = text("");
    const usbProof = h("div", {});

    usbOn.addEventListener("change", () => {
      if (usbDirty) return;
      usbDirty = true;
      usbMsg.set(t("ctl.dirty"));
    });

    function paintUsbProof(verify) {
      usbProof.replaceChildren();
      const pairs = pairsOf(verify);
      if (!pairs.length) {
        usbProof.append(h("p", { class: "muted small", text: t("ctl.noVerify") }));
        return;
      }
      usbProof.append(h("p", { class: "muted small", text: t("ctl.verify") }), kv(pairs));
    }

    function adoptUsb(view) {
      const u = view.data || {};
      usbBaseSig = sigOf(u);
      usbDirty = false;
      usbLoaded = true;
      usbOn.checked = u.lan_bridge !== false;
      usbMsg.set(usbOn.checked ? t("lan.usbModeLan") : t("lan.usbModeOob"));
    }

    function acceptUsb(out) {
      const body = out.data || {};
      if (out.status === 200) {
        usbDirty = false;
        if (body.applied === false || body.unchanged === true) {
          usbMsg.set(t("ctl.unchanged"));
        } else {
          const changed = Array.isArray(body.changed) && body.changed.length
            ? body.changed.join(", ") : t("common.none");
          usbMsg.set(t("ctl.applied", { changed }));
        }
        paintUsbProof(body.verify);
        return;
      }
      if (body.ok === false && body.reverted) {
        usbMsg.set(t("ctl.reverted", { reason: body.reason || t("common.noDetail") }));
        return;
      }
      const err = body.error || {};
      usbMsg.set(errText(err.code === undefined ? out.status : err.code, err.message));
    }

    async function saveUsb() {
      if (usbBusy) return;
      usbBusy = true;
      usbMsg.set(t("ctl.saving"));
      const out = await ctx.api.controlSave(USB_DOMAIN, { lan_bridge: usbOn.checked }, ctx.csrf);
      usbBusy = false;
      acceptUsb(out);
    }

    async function resetUsb() {
      if (usbBusy) return;
      usbBusy = true;
      usbMsg.set(t("ctl.resetting"));
      const out = await ctx.api.controlReset(USB_DOMAIN, ctx.csrf);
      usbBusy = false;
      acceptUsb(out);
    }

    const usbControl = box(t("lan.usbTitle"), {},
      h("p", { class: "muted small" }, t("lan.usbIntro")),
      h("div", { class: "row" },
        h("label", {}, usbOn, " ", t("lan.usbEnabled")),
        h("button", { type: "button", class: "primary", text: t("ctl.save"), onclick: saveUsb }),
        h("button", { type: "button", class: "ghost", text: t("ctl.reset"), onclick: resetUsb })),
      h("p", { class: "small muted" }, usbMsg.node),
      h("p", { class: "small muted" }, usbWhy.node),
      usbProof);

    const leaseTable = tableRegion(
      [t("lan.col.ip"), t("lan.col.mac"), t("lan.col.host"), t("lan.col.expires")],
      (c) => leaseItems(c.__dhcp));
    const pools = tableRegion(
      [t("lan.col.pool"), t("net.col.interface"), t("lan.col.network"), t("lan.col.range"),
        t("lan.col.lease"), t("net.col.gateway")],
      (c) => poolItems(c.__dhcp));
    const linkCols = [t("net.col.name"), t("net.col.kind"), t("net.col.up"), t("net.col.mtu"),
      t("net.col.operstate"), t("net.col.master"), t("net.col.mac")];
    const links = tableRegion(linkCols, (c) => linkItems(c.__net, false));
    const modem = tableRegion(linkCols, (c) => linkItems(c.__net, true));
    const modemLine = text("");
    const addrs = tableRegion(
      [t("net.col.interface"), t("net.col.address"), t("net.col.prefix")],
      (c) => addrItems(c.__net));
    const root = h("div", {},
      pageHeader(t("lan.title"), null),
      control,
      usbControl,
      box(t("lan.title"), {},
        h("p", { class: "muted small" }, pool.node),
        details(t("lan.pools"), tableWrap(pools.node)),
        details(t("lan.leases"), tableWrap(leaseTable.node))),
      box(t("lan.bridges"), {},
        tableWrap(links.node),
        details(t("lan.modem"),
          h("p", { class: "muted small" }, modemLine.node),
          tableWrap(modem.node)),
        h("h3", { text: t("lan.addresses") }),
        tableWrap(addrs.node)));
    return {
      root,
      async update(c) {
        const data = await load(c);
        c.__net = data.net;
        c.__dhcp = data.dhcp;
        const d = data.dhcp && data.dhcp.data ? data.dhcp.data : null;
        const poolsRead = d && d.model ? (d.model.pools || []).length : 0;
        pool.set(t("lan.summary", {
          pools: poolsRead,
          age: ageAgo(d ? d.model_age_ms : -1),
          leases: ((d && d.leases) || []).length,
          file: (d && d.lease_file) || t("lan.noLeaseFile"),
        }));
        pools.update(c);
        leaseTable.update(c);
        links.update(c);
        modem.update(c);
        const modemCount = linksOf(c.__net, true).length;
        modemLine.set(t("lan.modemLine", { n: modemCount }));
        const view = await c.api.controlView(DOMAIN);
        if (view.status === 200 && view.data) {
          poolWhy.set(view.data.why ? t("ctl.why", { why: view.data.why }) : "");
          if (!dirty && (!loaded || sigOf(view.data.data) !== baseSig)) adopt(view.data);
        } else {
          const why = (view.data && view.data.error && view.data.error.message) || view.status;
          poolMsg.set(t("ctl.unreadable", { why }));
        }
        const usbView = await c.api.controlView(USB_DOMAIN);
        if (usbView.status === 200 && usbView.data) {
          usbWhy.set(usbView.data.why ? t("ctl.why", { why: usbView.data.why }) : "");
          if (!usbDirty && (!usbLoaded || sigOf(usbView.data.data) !== usbBaseSig)) adoptUsb(usbView.data);
        } else {
          const why = (usbView.data && usbView.data.error && usbView.data.error.message) || usbView.status;
          usbMsg.set(t("ctl.unreadable", { why }));
        }
        addrs.update(c);
      },
    };
  },
};
