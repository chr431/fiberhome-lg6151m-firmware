/* Home: control surface overview and live stat tiles. */
import { h, badge, pageHeader, box, statGrid, statTile, tableWrap } from "../ui.js";
import { region, tableRegion } from "../view.js";
import { t, word, num } from "../i18n/index.js";
import { linkSettings } from "./wan.js";

function unitHealthy(u) {
  return Boolean(u && (u.state === "running" ||
    (u.oneshot === true && u.state === "stopped" && (u.last_status === 0 || u.last_status === undefined))));
}

const cache = { at: 0, dhcp: null, forwards: null, qos: null, uplink: null };

async function load(ctx) {
  const now = Date.now();
  if (now - cache.at < 3000 && cache.dhcp && cache.forwards && cache.qos && cache.uplink) return cache;
  const [dhcp, forwards, qos, uplink] = await Promise.all([
    ctx.api.dhcp(), ctx.api.forwards(), ctx.api.controlView("qos"), ctx.api.controlView("uplink"),
  ]);
  cache.at = now;
  cache.dhcp = dhcp;
  cache.forwards = forwards;
  cache.qos = qos;
  cache.uplink = uplink;
  return cache;
}

function poolOf(body) {
  const model = body ? body.model : null;
  const pools = (model && model.pools) || [];
  if (!pools.length) return null;
  const p = pools[0];
  return (p.range_start || "?") + " - " + (p.range_end || "?") + " / " + (p.lease_time || "?");
}

function controlItems(ctx, data) {
  const facts = (ctx.snap.state && ctx.snap.state.doc && ctx.snap.state.doc.facts) || {};
  const d = data.dhcp && data.dhcp.data ? data.dhcp.data : null;
  const f = data.forwards && data.forwards.data ? data.forwards.data : null;
  const rows = [];

  rows.push({
    key: "uplink",
    sig: [facts["network.path"], facts["network.converged"], facts["uplink.wan.state"]].join("|"),
    cells: [
      h("a", { href: "#/wan" }, t("home.uplinkPath")),
      String(facts["network.path"] === undefined ? word("state", "unknown") : facts["network.path"]),
      badge(facts["network.converged"] === "true" ? "ok" : "unknown",
        t(facts["network.converged"] === "true" ? "home.converged" : "home.notConverged")),
      facts["uplink.wan.state"]
        ? t("home.loginState", { state: word("state", facts["uplink.wan.state"]) })
        : t("home.noLogin"),
    ],
  });

  const link = linkSettings(data.uplink);
  const onTrial = Boolean(data.uplink && data.uplink.data && data.uplink.data.trial);
  rows.push({
    key: "wired",
    sig: link ? link.join("|") + "|" + onTrial : "unreadable",
    cells: [
      h("a", { href: "#/wan" }, t("home.wiredUplink")),
      link ? link[0] : t("home.modelUnreadable"),
      link ? link[1] : "",
      link && onTrial ? t("home.onTrial") : "",
    ],
  });

  rows.push({
    key: "lan",
    sig: [d ? d.model_age_ms : "none", d ? poolOf(d) : "none"].join("|"),
    cells: [
      h("a", { href: "#/lan" }, t("home.lanAddresses")),
      String(location.host),
      d && d.model ? t("home.pool", { pool: poolOf(d) || t("common.none") }) : t("home.modelUnreadable"),
      t("home.leases", { n: d && d.leases ? d.leases.length : 0 }),
    ],
  });

  const forwardRows = f && f.doc && Array.isArray(f.doc.forwards) ? f.doc.forwards.length : 0;
  const dmz = f && f.doc && f.doc.dmz ? String(f.doc.dmz.host || f.doc.dmz) : "";
  rows.push({
    key: "forwards",
    sig: [forwardRows, f && f.present, dmz].join("|"),
    cells: [
      h("a", { href: "#/forwards" }, t("home.forwards")),
      t("home.forwardRows", { n: forwardRows }),
      f && f.present ? t("home.overlayPresent") : t("home.imageDefault"),
      dmz ? t("home.dmz", { host: dmz }) : t("home.noDmz"),
    ],
  });

  const qv = data.qos && data.qos.data ? data.qos.data : null;
  const qd = qv ? qv.data || {} : {};
  const qs = qv && qv.live ? qv.live.state : null;
  rows.push({
    key: "qos",
    sig: [qd.enabled, qd.mode, qd.upload_kbit, qd.download_kbit,
      qs ? qs.ok : "none", qs ? qs.uplink : ""].join("|"),
    cells: [
      h("a", { href: "#/qos" }, t("home.qos")),
      qd.enabled
        ? t("home.qosLimit", { up: num(qd.upload_kbit || 0), down: num(qd.download_kbit || 0) })
        : t("home.qosOff"),
      qs ? badge(qs.ok ? "ok" : "degraded", t(qs.ok ? "home.qosInForce" : "home.qosNotInForce"))
        : badge("unknown", t("home.qosNoVerdict")),
      qs && qs.uplink ? t("home.qosWhere", { path: qs.uplink }) : t("home.qosNoPath"),
    ],
  });

  const services = (ctx.snap.services && ctx.snap.services.doc && ctx.snap.services.doc.services) || {};
  const names = Object.keys(services);
  const stopped = names.filter((n) => !unitHealthy(services[n]));
  rows.push({
    key: "services",
    sig: [names.length, stopped.join(",")].join("/"),
    cells: [
      h("a", { href: "#/system" }, t("home.services")),
      t("home.running", { up: names.length - stopped.length, total: names.length }),
      stopped.length ? t("home.stopped", { list: stopped.join(", ") }) : t("home.allUp"),
      t("home.unitHint"),
    ],
  });

  const mustChange = facts["web.must_change"] === "1";
  rows.push({
    key: "password",
    sig: mustChange ? "default" : "set",
    cells: [
      h("a", { href: "#/settings" }, t("home.password")),
      t("home.oneAccount"),
      mustChange ? badge("degraded", t("home.passwordDefault")) : badge("ok", t("home.passwordSet")),
      mustChange ? t("home.passwordAsk") : t("home.passwordReset"),
    ],
  });

  return rows;
}

export default {
  mount(ctx) {
    let data = { dhcp: null, forwards: null, qos: null, uplink: null };

    const kpis = region((c) => {
      const facts = (c.snap.state && c.snap.state.doc && c.snap.state.doc.facts) || {};
      const hl = (c.snap.health && c.snap.health.doc) || {};
      const counts = hl.counts || {};
      const checks = hl.checks || {};
      const services = (c.snap.services && c.snap.services.doc && c.snap.services.doc.services) || {};
      const names = Object.keys(services);
      const upCount = names.filter((n) => unitHealthy(services[n])).length;
      const wifiVal = (checks["wifi.ap"] && checks["wifi.ap"].value) || "unknown";
      const overall = hl.overall || "unknown";
      const okCount = counts.ok === undefined ? "?" : counts.ok;
      const totalChecks = ["ok", "degraded", "down", "unknown"].reduce((s, k) => s + (Number(counts[k]) || 0), 0);
      const slot = facts["system.slot"] ? String(facts["system.slot"]).toUpperCase() : "?";
      return statGrid(
        statTile(
          t("home.stat.path"),
          String(facts["network.path"] === undefined ? word("state", "unknown") : facts["network.path"]),
          t(facts["network.converged"] === "true" ? "home.converged" : "home.notConverged"),
          facts["network.converged"] === "true" ? "ok" : "unknown"
        ),
        statTile(
          t("home.stat.health"),
          String(okCount) + " / " + String(totalChecks || "?"),
          t("home.counts", {
            ok: counts.ok === undefined ? "?" : counts.ok,
            degraded: counts.degraded === undefined ? "?" : counts.degraded,
            down: counts.down === undefined ? "?" : counts.down,
            unknown: counts.unknown === undefined ? "?" : counts.unknown,
          }),
          overall
        ),
        statTile(
          t("home.stat.wifi"),
          word("state", wifiVal),
          t("home.stat.wifiMeta"),
          wifiVal
        ),
        statTile(
          t("home.stat.units"),
          String(upCount) + " / " + String(names.length),
          t("home.stat.slot", { slot }),
          upCount === names.length && names.length > 0 ? "ok" : "degraded"
        )
      );
    });

    const verdict = region((c) => {
      const doc = (c.snap.health && c.snap.health.doc) || {};
      return badge(doc.overall || "unknown", t("pill.overall", { state: word("state", doc.overall || "unknown") }));
    });

    const controls = tableRegion(
      [t("home.col.control"), t("home.col.now"), t("home.col.state"), t("home.col.where")],
      (c) => controlItems(c, data));

    const root = h("div", {},
      pageHeader(t("home.title"), t("home.intro", { host: location.host })),
      kpis.node,
      box(t("home.changes"), { flush: true, right: verdict.node }, tableWrap(controls.node)));

    return {
      root,
      async update(c) {
        data = await load(c);
        const facts = (c.snap.state && c.snap.state.doc && c.snap.state.doc.facts) || {};
        const hl = (c.snap.health && c.snap.health.doc) || {};
        const svcs = (c.snap.services && c.snap.services.doc && c.snap.services.doc.services) || {};
        kpis.update(c, JSON.stringify([
          facts["network.path"], facts["network.converged"], facts["system.slot"],
          hl.overall, hl.counts, hl.checks && hl.checks["wifi.ap"] ? hl.checks["wifi.ap"].value : "",
          Object.keys(svcs).map((n) => (svcs[n] || {}).state),
        ]));
        verdict.update(c, String(hl.overall || "unknown"));
        controls.update(c);
      },
    };
  },
};
