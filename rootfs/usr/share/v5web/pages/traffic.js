/* Traffic: what the box counted, per bucket, over a week or a month.
 *
 * One stacked bar per bucket - upload over download - over either the uplink
 * egress or the device that used the line. The chart is boxes and borders: no
 * canvas, no SVG namespace, so every label is a node this page places itself,
 * which is what lets a narrow card drop axis labels instead of overlapping
 * them, and lets one bar stand for a group of buckets when a bucket is thinner
 * than three pixels.
 *
 * The scale is chosen from the data (a 1/2/2.5/5 x 10^n step, 4 to 6 ticks, the
 * top tick 5 % above the tallest bar) and re-chosen on every redraw, so neither
 * a resize nor a spike squeezes the axis; the geometry is redrawn from a
 * ResizeObserver on the chart's own container. The table below is the same
 * numbers: a chart is not a fact an operator can copy, and it is the view a
 * screen reader reads.
 *
 * The box answers GET /api/v1/traffic?range=week|month&by=egress|device. A
 * series with nothing behind it stays in the table and leaves the chart: a
 * legend entry with no bar behind it is a lie about the picture.
 *
 * A device series arrives as an address (what the counters keyed) and a label
 * (the name the box knows it by, if any). Where they differ the table shows
 * both: the name is what an operator recognises, the address is what a lease
 * moves an hour from now, and one without the other cannot be checked against
 * the box's own lease table.
 */
import { h, pageHeader, box, toolbar, table, tableWrap } from "../ui.js";
import { text } from "../view.js";
import { t, ageAgo, date, errText } from "../i18n/index.js";

const RANGES = ["week", "month"];
const BYS = ["egress", "device"];
const RANGE_KEY = { week: "traffic.range.week", month: "traffic.range.month" };
const BY_KEY = { egress: "traffic.by.egress", device: "traffic.by.device" };
const UNIT = ["traffic.u.b", "traffic.u.kib", "traffic.u.mib", "traffic.u.gib", "traffic.u.tib"];
const H = 220;             /* plot height in px: a fixed height is the axis's guarantee */
const GAP = 6;             /* the label column to the plot */
const LMIN = 34;           /* narrowest y column: "512 MiB" needs this much */
const LMAX = 72;           /* widest: a chart may not spend more on its axis */
const DAY = 86400;         /* a day, in the epoch seconds the buckets arrive in */
const CAP = { week: 7, month: 6 };  /* x labels at most: never one per bucket */
const REFRESH_MS = 60000;  /* the counters move per hour; a minute is plenty */

/* Binary units, at most three significant digits: "512 MiB", "1.5 GiB". A raw
 * byte count on an axis is a number the eye cannot compare to the next one. */
function bytes(n) {
  const v = Number(n);
  if (!Number.isFinite(v) || v <= 0) return "0 " + t(UNIT[0]);
  let i = 0;
  let s = v;
  while (s >= 1024 && i < UNIT.length - 1) { s /= 1024; i += 1; }
  const digits = s >= 100 ? 0 : s >= 10 ? 1 : 2;
  let out = s.toFixed(digits);
  if (out.indexOf(".") >= 0) out = out.replace(/0+$/, "").replace(/\.$/, "");
  return out + " " + t(UNIT[i]);
}

/* A tick step the eye can hold: 1, 2, 2.5 or 5 times a power of ten, the first
 * one that leaves at most five steps above a top tick 5 % clear of the tallest
 * bar - so the axis carries four to six labels and never a crammed scale. */
function axis(max) {
  const want = Math.max(1, max) * 1.05;
  for (let e = 0; e <= 15; e += 1) {
    for (const m of [1, 2, 2.5, 5]) {
      const step = m * Math.pow(10, e);
      const top = Math.ceil(want / step) * step;
      if (top / step <= 5) return { top, step, ticks: Math.round(top / step) };
    }
  }
  return { top: want, step: want / 5, ticks: 5 };
}

function num0(v) {
  const n = Number(v);
  return Number.isFinite(n) && n > 0 ? n : 0;
}

function sum(list) {
  let s = 0;
  for (const v of list || []) s += num0(v);
  return s;
}

/* "MM-DD", in UTC and unpadded by any locale: a bucket boundary is the box's
 * clock, and two digits either side is what fits under a bar. */
function stamp(sec) {
  const d = new Date(sec * 1000);
  const p = (v) => (v < 10 ? "0" + v : String(v));
  return p(d.getUTCMonth() + 1) + "-" + p(d.getUTCDate());
}

export default {
  mount(ctx) {
    let range = "week";
    let by = "egress";
    let data = null;
    let model = null;
    let width = 0;
    let lastOk = 0;
    let lastTry = 0;
    let busy = false;

    const line = text("");
    const span = text("");
    const totals = text("");
    const caption = text("");
    const note = text("");
    const remark = text("");
    const msg = text("");
    const legend = h("div", { class: "traffic-legend", role: "group", "aria-label": t("traffic.legend") });
    const host = h("div", { class: "traffic-chart", "aria-hidden": "true" });
    const body = h("div", {});

    function paintLine() {
      const parts = { range: t(RANGE_KEY[range]), by: t(BY_KEY[by]) };
      line.set(lastOk
        ? t("traffic.line", { range: parts.range, by: parts.by, age: ageAgo(Date.now() - lastOk) })
        : t("traffic.lineUnknown", parts));
    }

    function seg(dir, px) {
      const el = h("div", { class: "traffic-seg " + (dir === "up" ? "traffic-up" : "traffic-down") });
      el.style.height = px.toFixed(2) + "px";
      return el;
    }

    function key(nameKey, dir, total) {
      return h("span", { class: "traffic-key" },
        h("i", { class: "traffic-sw " + (dir === "up" ? "traffic-up" : "traffic-down") }),
        h("span", { text: t(nameKey) + " " + total }));
    }

    /* Geometry: the one place the width, the scale and the bars meet. Called on
     * new data and on a width change, and it is safe to call with no data. */
    function draw() {
      host.replaceChildren();
      /* The chart is aria-hidden: a state this page has to say in words is said
       * outside it, where the table and the reader both can find it. */
      note.set("");
      if (!width) return;
      const m = model;
      if (!m) { note.set(t("traffic.loading")); caption.set(""); return; }
      if (m.empty) { note.set(t("traffic.empty")); caption.set(""); return; }
      if (m.zero) { note.set(t("traffic.noTraffic")); caption.set(""); return; }

      /* One bar per bucket until a bucket is thinner than three pixels; then a
       * bar is a group and the caption says how many hours it is. The grouping
       * is settled before the axis, because the top tick has to clear the
       * tallest bar and a bar may be several buckets: it is chosen from the
       * narrowest plot this width could give, so the coarse choice is the one
       * both the scale and the drawing use. */
      const per = Math.max(1, Math.floor(Math.max(40, width - LMIN - GAP) / 3));
      const k = Math.max(1, Math.ceil(m.n / per));
      const bars = Math.ceil(m.n / k);
      const bu = new Array(bars).fill(0);
      const bd = new Array(bars).fill(0);
      let peak = 0;
      for (let b = 0; b < bars; b += 1) {
        const stop = Math.min(m.n, (b + 1) * k);
        for (let i = b * k; i < stop; i += 1) { bu[b] += m.up[i]; bd[b] += m.down[i]; }
        if (bu[b] + bd[b] > peak) peak = bu[b] + bd[b];
      }

      const a = axis(peak);
      const labels = [];
      let longest = 1;
      for (let i = 0; i <= a.ticks; i += 1) {
        const s = bytes(i * a.step);
        labels.push(s);
        longest = Math.max(longest, s.length);
      }
      const lw = Math.min(LMAX, Math.max(LMIN, Math.round(6.6 * longest) + 8));
      const pw = Math.max(40, width - lw - GAP);
      const y = (v) => Math.min(H, Math.max(0, (v / a.top) * H));

      const col = h("div", { class: "traffic-y" });
      col.style.width = lw + "px";
      col.style.height = H + "px";
      const plot = h("div", { class: "traffic-plot" });
      plot.style.height = H + "px";
      plot.style.marginLeft = lw + GAP + "px";
      for (let i = 0; i <= a.ticks; i += 1) {
        const top = H - y(i * a.step);
        const grid = h("div", { class: "traffic-grid" });
        grid.style.top = top + "px";
        plot.append(grid);
        const tick = h("div", { class: "traffic-tick", text: labels[i] });
        tick.style.top = Math.max(0, Math.round(top) - 7) + "px";
        col.append(tick);
      }

      const bw = pw / bars;
      for (let b = 0; b < bars; b += 1) {
        const u = bu[b];
        const dn = bd[b];
        if (u + dn <= 0) continue;
        const hd = dn > 0 ? Math.max(1, y(dn)) : 0;
        const hu = u > 0 ? Math.max(1, y(dn + u) - y(dn)) : 0;
        const bar = h("div", { class: "traffic-bar" });
        bar.style.left = (b * bw).toFixed(2) + "px";
        bar.style.width = Math.max(1, bw - (bw > 4 ? 1 : 0)).toFixed(2) + "px";
        bar.style.height = Math.min(H, hd + hu).toFixed(2) + "px";
        if (hd) bar.append(seg("down", hd));
        if (hu) bar.append(seg("up", hu));
        plot.append(bar);
      }

      /* x labels: one per day, thinned to what the width holds, so a month is a
       * handful of dates and never thirty overlapping ones. */
      const row = h("div", { class: "traffic-x" });
      row.style.marginLeft = lw + GAP + "px";
      row.style.width = pw + "px";
      const days = [];
      let prev = null;
      for (let i = 0; i < m.n; i += 1) {
        const d = Math.floor((m.b0 + i * m.bs) / DAY);
        if (d !== prev) { days.push(i); prev = d; }
      }
      const cap = Math.max(2, Math.min(CAP[m.range] || 6, Math.floor(pw / 54)));
      const stride = Math.max(1, Math.ceil(days.length / cap));
      for (let j = 0; j < days.length; j += stride) {
        const at = days[j];
        const lab = h("div", { class: "traffic-day", text: stamp(m.b0 + at * m.bs) });
        lab.style.left = Math.round((at / m.n) * pw) + "px";
        row.append(lab);
      }
      caption.set(t("traffic.axis", { hours: Math.max(1, Math.round((m.bs * k) / 3600)) }));
      host.append(col, plot, row);
    }

    /* New data: the model, then the two views that follow data and not width. */
    /* The series cell: a name, an address, or both. */
    function who(label, id) {
      const name = String(label || id || "");
      const addr = String(id || "");
      if (!addr || addr === name || addr === "other") return name;
      return h("div", { class: "traffic-who" },
        h("span", { class: "traffic-name", text: name }),
        h("span", { class: "traffic-addr", text: addr }));
    }

    function rebuild() {
      const d = data || {};
      const buckets = Array.isArray(d.buckets) ? d.buckets : [];
      const series = Array.isArray(d.series) ? d.series : [];
      const n = buckets.length;
      const bs = num0(d.bucket_s) || 3600;
      const up = new Array(n).fill(0);
      const down = new Array(n).fill(0);
      const rows = [];
      let sumUp = 0;
      let sumDown = 0;
      for (const s of series) {
        const u = sum(s.up);
        const dn = sum(s.down);
        sumUp += u;
        sumDown += dn;
        rows.push([who(s.label, s.id), bytes(u), bytes(dn), bytes(u + dn)]);
        if (u + dn <= 0) continue;
        for (let i = 0; i < n; i += 1) {
          up[i] += num0((s.up || [])[i]);
          down[i] += num0((s.down || [])[i]);
        }
      }
      let live = 0;
      for (let i = 0; i < n; i += 1) live += up[i] + down[i];
      const tot = d.totals || {};
      const tUp = Number.isFinite(Number(tot.up)) ? Number(tot.up) : sumUp;
      const tDown = Number.isFinite(Number(tot.down)) ? Number(tot.down) : sumDown;
      model = { n, bs, b0: num0(buckets[0]), up, down, range,
        empty: !n || !series.length, zero: live <= 0 };

      legend.replaceChildren();
      if (tUp > 0) legend.append(key("traffic.up", "up", bytes(tUp)));
      if (tDown > 0) legend.append(key("traffic.down", "down", bytes(tDown)));
      legend.hidden = !legend.childElementCount;
      body.replaceChildren(...(series.length
        ? [tableWrap(table([t("traffic.col.series"), t("traffic.col.up"), t("traffic.col.down"),
          t("traffic.col.total")], rows))]
        : []));
      totals.set(series.length ? t("traffic.totals", { up: bytes(tUp), down: bytes(tDown) }) : "");
      /* The box's own remark: an unreadable store file, a truncated top-N, a
       * window whose counters reset. Its words, not ours. */
      remark.set(d.note ? t("traffic.note", { note: String(d.note) }) : "");
      const from = Date.parse(d.from);
      const to = Date.parse(d.to);
      span.set(Number.isFinite(from) && Number.isFinite(to)
        ? t("traffic.span", { from: date(from / 1000), to: date(to / 1000), n })
        : "");
      draw();
    }

    async function load(c) {
      if (busy) return;
      busy = true;
      lastTry = Date.now();
      let out;
      try {
        out = await c.api.traffic(range, by);
      } finally {
        busy = false;
      }
      if (!out || out.status !== 200 || !out.data) {
        const err = (out && out.data && out.data.error) || {};
        msg.set(t("traffic.failed", {
          why: errText(err.code === undefined ? (out ? out.status : 0) : err.code, err.message),
        }));
        paintLine();
        return;
      }
      msg.set("");
      data = out.data;
      lastOk = Date.now();
      rebuild();
      paintLine();
    }

    function mark(btns, cur) {
      for (const b of btns) {
        const on = b.dataset.id === cur;
        if (b.classList.contains("on") !== on) b.classList.toggle("on", on);
        b.setAttribute("aria-pressed", on ? "true" : "false");
      }
    }

    /* A toggle changes what is asked for, so what is shown is stale at once:
     * drop it rather than caption the old picture with the new range. */
    function pick(nextRange, nextBy) {
      if (nextRange === range && nextBy === by) return;
      range = nextRange;
      by = nextBy;
      data = null;
      model = null;
      lastOk = 0;
      lastTry = 0;
      msg.set("");
      legend.replaceChildren();
      legend.hidden = true;
      body.replaceChildren();
      totals.set("");
      span.set("");
      remark.set("");
      caption.set("");
      note.set("");
      mark(rangeBtns, range);
      mark(byBtns, by);
      draw();
      paintLine();
      load(ctx);
    }

    const rangeBtns = RANGES.map((id) => h("button", {
      type: "button", class: "chip", "data-id": id, text: t(RANGE_KEY[id]),
      onclick: () => pick(id, by),
    }));
    const byBtns = BYS.map((id) => h("button", {
      type: "button", class: "chip", "data-id": id, text: t(BY_KEY[id]),
      onclick: () => pick(range, id),
    }));
    mark(rangeBtns, range);
    mark(byBtns, by);

    const ro = new ResizeObserver((list) => {
      const w = Math.round(list[0].contentRect.width);
      if (!w || (width && Math.abs(w - width) < 8)) return;
      width = w;
      draw();
    });
    ro.observe(host);

    const root = h("div", {},
      pageHeader(t("traffic.title"), t("traffic.intro")),
      box(null, {},
        toolbar(
          [h("span", { class: "muted small", text: t("traffic.range") }),
            h("div", { class: "segmented", role: "group" }, rangeBtns)],
          [h("span", { class: "muted small", text: t("traffic.by") }),
            h("div", { class: "segmented", role: "group" }, byBtns)]),
        h("p", { class: "muted small" }, caption.node),
        legend,
        host,
        h("p", { class: "muted small" }, note.node),
        h("p", { class: "small" }, totals.node),
        body,
        h("p", { class: "small muted" }, span.node),
        h("p", { class: "small muted" }, remark.node),
        h("p", { class: "small muted" }, line.node),
        h("p", { class: "error" }, msg.node)));

    return {
      root,
      async update(c) {
        paintLine();
        if (busy || (lastTry && Date.now() - lastTry < REFRESH_MS)) return;
        await load(c);
      },
      destroy() {
        ro.disconnect();
      },
    };
  },
};
