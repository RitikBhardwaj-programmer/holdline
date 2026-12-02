// Hand-drawn canvas charts (no chart library). Colours come from the CSS variables.
import type { Sample } from "./model.ts";
import type { LoopState } from "./protocol.ts";

const css = (name: string) => getComputedStyle(document.documentElement).getPropertyValue(name).trim();

/** Sizes the canvas backing store to its CSS box and the device pixel ratio. */
function prep(c: HTMLCanvasElement): { g: CanvasRenderingContext2D; w: number; h: number } | null {
  const r = c.getBoundingClientRect();
  if (r.width < 10 || r.height < 10) return null;
  const dpr = window.devicePixelRatio || 1;
  const W = Math.round(r.width * dpr), H = Math.round(r.height * dpr);
  if (c.width !== W || c.height !== H) { c.width = W; c.height = H; }
  const g = c.getContext("2d")!;
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, r.width, r.height);
  return { g, w: r.width, h: r.height };
}

function niceMax(v: number): number {
  if (v <= 0) return 1;
  const p = 10 ** Math.floor(Math.log10(v));
  for (const m of [1, 2, 2.5, 5, 10]) if (v <= m * p) return m * p;
  return 10 * p;
}

const STATE_VAR: Record<LoopState, string> = { RUNNING: "--ok", DEGRADED_SAFE: "--warn", ALARM: "--alarm", IDLE: "--idle" };

export function drawRateChart(c: HTMLCanvasElement, hist: Sample[], now: number, spanMs: number) {
  const p = prep(c);
  if (!p) return;
  const { g, w, h } = p;
  const L = 56, R = 64, T = 22, B = 34, band = 8;
  const pw = w - L - R, ph = h - T - B - band - 6;
  const font = css("--font-body");
  const muted = css("--muted"), line = css("--line"), trace = css("--trace"), vol = css("--volume");
  const t0 = now - spanMs;
  const x = (at: number) => L + ((at - t0) / spanMs) * pw;

  const rates = hist.map((s) => s.rate / 1000);
  const rMax = niceMax(Math.max(10, ...rates) * 1.1);
  const vols = hist.map((s) => s.delivered / 1e6);
  const vMin = vols.length ? Math.min(...vols) : 0;
  const vMaxRaw = vols.length ? Math.max(...vols) : 1;
  const vSpan = Math.max(0.001, vMaxRaw - vMin);
  const yR = (v: number) => T + ph - (v / rMax) * ph;
  const yV = (v: number) => T + ph - ((v - vMin) / (vSpan * 1.1)) * ph;

  g.font = `12px ${font}`;
  g.lineWidth = 1;
  // grid + left axis (rate)
  for (let i = 0; i <= 4; i++) {
    const v = (rMax * i) / 4, y = yR(v);
    g.strokeStyle = line; g.beginPath(); g.moveTo(L, y + 0.5); g.lineTo(L + pw, y + 0.5); g.stroke();
    g.fillStyle = trace; g.textAlign = "right"; g.textBaseline = "middle";
    g.fillText(v.toFixed(v < 10 ? 1 : 0), L - 8, y);
    const vv = vMin + (vSpan * 1.1 * i) / 4;
    g.fillStyle = vol; g.textAlign = "left";
    g.fillText(vv.toFixed(3), L + pw + 8, y);
  }
  g.textBaseline = "alphabetic";
  g.fillStyle = trace; g.textAlign = "left"; g.fillText("rate mL/h", L, T - 8);
  g.fillStyle = vol; g.textAlign = "right"; g.fillText("delivered mL (since loop start)", L + pw + R - 4, T - 8);
  // time axis
  g.fillStyle = muted; g.textAlign = "center";
  for (let s = 0; s <= spanMs / 1000; s += 10) {
    const xx = x(now - s * 1000);
    g.fillText(s === 0 ? "now" : `-${s}s`, xx, h - 8);
  }
  if (hist.length < 2) {
    g.fillStyle = muted; g.textAlign = "center"; g.font = `14px ${font}`;
    g.fillText("waiting for telemetry", L + pw / 2, T + ph / 2);
    return;
  }
  // state band under the plot: colour plus the text legend, so state is not colour-only
  const by = T + ph + 6;
  for (let i = 0; i < hist.length - 1; i++) {
    const a = Math.max(L, x(hist[i].at)), b = Math.min(L + pw, x(hist[i + 1].at));
    if (b <= a) continue;
    g.fillStyle = css(STATE_VAR[hist[i].state]);
    g.fillRect(a, by, b - a + 0.5, band);
  }
  // delivered volume (thin, secondary)
  g.strokeStyle = vol; g.lineWidth = 1.25; g.setLineDash([4, 3]);
  g.beginPath();
  hist.forEach((s, i) => (i ? g.lineTo(x(s.at), yV(vols[i])) : g.moveTo(x(s.at), yV(vols[i]))));
  g.stroke(); g.setLineDash([]);
  // rate (primary), drawn as steps: the rate is a set value, not a continuous signal
  g.strokeStyle = trace; g.lineWidth = 2.5; g.lineJoin = "round";
  g.beginPath();
  hist.forEach((s, i) => {
    const xx = x(s.at), yy = yR(rates[i]);
    if (i === 0) g.moveTo(xx, yy);
    else { g.lineTo(xx, yR(rates[i - 1])); g.lineTo(xx, yy); }
  });
  g.stroke();
}

/**
 * Histogram with log-scaled counts. bins: the counts; labelAt(i) gives an axis label or "".
 * marks: bin indexes to draw a vertical guide at (for example the period T).
 */
export function drawHist(c: HTMLCanvasElement, bins: number[] | null, labelAt: (i: number) => string,
  colourAt: (i: number) => string, marks: number[] = []) {
  const p = prep(c);
  if (!p) return;
  const { g, w, h } = p;
  const L = 34, R = 6, T = 6, B = 20;
  const pw = w - L - R, ph = h - T - B;
  const font = css("--font-body"), muted = css("--muted"), line = css("--line");
  g.font = `11px ${font}`;
  if (!bins || bins.length === 0) {
    g.fillStyle = muted; g.textAlign = "center"; g.fillText("histogram every 0.5 s", L + pw / 2, T + ph / 2);
    return;
  }
  const max = Math.max(1, ...bins);
  const top = Math.ceil(Math.log10(max + 1));
  const y = (v: number) => T + ph - (Math.log10(v + 1) / Math.max(1, top)) * ph;
  for (let d = 0; d <= top; d++) {
    const yy = y(10 ** d - 1);
    g.strokeStyle = line; g.lineWidth = 1; g.beginPath(); g.moveTo(L, yy + 0.5); g.lineTo(L + pw, yy + 0.5); g.stroke();
    g.fillStyle = muted; g.textAlign = "right"; g.textBaseline = "middle";
    g.fillText(d === 0 ? "0" : `1e${d}`, L - 4, yy);
  }
  const bw = pw / bins.length;
  bins.forEach((v, i) => {
    if (v <= 0) return;
    g.fillStyle = colourAt(i);
    const yy = y(v);
    g.fillRect(L + i * bw + 0.5, yy, Math.max(1, bw - 1), T + ph - yy);
  });
  g.strokeStyle = css("--ink"); g.setLineDash([3, 3]);
  for (const m of marks) {
    const xx = L + (m + 0.5) * bw;
    g.beginPath(); g.moveTo(xx, T); g.lineTo(xx, T + ph); g.stroke();
  }
  g.setLineDash([]);
  g.fillStyle = muted; g.textAlign = "center"; g.textBaseline = "alphabetic";
  bins.forEach((_, i) => {
    const s = labelAt(i);
    if (!s) return;
    // Edge labels align to the plot edge so they are not cut off. Inner labels name a bin's
    // lower edge (for example 10 ms = start of bin 21), so they sit on that edge.
    const last = i === bins.length - 1;
    g.textAlign = i === 0 ? "left" : last ? "right" : "center";
    g.fillText(s, i === 0 ? L : last ? L + pw : L + i * bw, h - 5);
  });
}
