// Wiring: WebSocket to the bridge, DOM updates, button handlers. All decisions about safety are
// made on QNX; this file only sends what the operator clicked and shows what came back.
import { Model, HISTORY_MS, mlh, mlFromNl, type RestartEpisode, type Unit } from "./model.ts";
import {
  parseLine, cmdRequest, confirmRequest, dismissRequest, chaosRequest, alarmNames, PROFILES,
  type CmdKind, type ChaosAction,
} from "./protocol.ts";
import { drawRateChart, drawHist } from "./charts.ts";

const BRIDGE_URL = (import.meta.env.VITE_BRIDGE_URL as string | undefined) ?? "ws://127.0.0.1:8790";
const $ = <T extends HTMLElement = HTMLElement>(id: string) => document.getElementById(id) as T;
const model = new Model();
let ws: WebSocket | null = null;
let seq = 0;

// ---------- socket ----------
function connect() {
  model.setWs("connecting", performance.now());
  const s = new WebSocket(BRIDGE_URL);
  ws = s;
  s.onopen = () => model.setWs("open", performance.now());
  s.onmessage = (e) => {
    const m = typeof e.data === "string" ? parseLine(e.data) : null;
    if (m) model.apply(m, performance.now());
  };
  s.onclose = () => {
    model.setWs("closed", performance.now());
    ws = null;
    setTimeout(connect, 1000);
  };
}

function send(line: string): boolean {
  if (!ws || ws.readyState !== WebSocket.OPEN) {
    model.addLog(performance.now(), "error", "not sent: bridge not connected");
    return false;
  }
  ws.send(line);
  return true;
}
const nextId = () => `d${++seq}`;
const UNIT: Partial<Record<CmdKind, Unit>> = { start: "uL/h", rate: "uL/h", resume: "uL/h", bolus: "uL" };
function cmd(kind: CmdKind, label: string, value?: number) {
  const id = nextId();
  model.pending.set(id, { label, unit: UNIT[kind] });
  send(cmdRequest(id, kind, value));
}
function chaos(action: ChaosAction, label: string, seconds?: number) {
  const id = nextId();
  model.pending.set(id, { label, unit: action === "unsafe_bolus" ? "uL" : "" });
  if (action === "kill_sensor") model.killSentAt = performance.now();
  if (send(chaosRequest(id, action, seconds))) model.addLog(performance.now(), "chaos", `${label} requested`);
}
/** mL or mL/h typed by the operator -> integer uL or uL/h on the wire. No limits here: QNX clamps. */
const toMicro = (el: HTMLInputElement) => Math.round(Number(el.value) * 1000);

// ---------- controls ----------
const profileSel = $<HTMLSelectElement>("profile");
for (const p of PROFILES) {
  const o = document.createElement("option");
  o.value = String(p.id);
  o.textContent = `${p.name} (${mlh(p.min)}–${mlh(p.max)} mL/h)`;
  profileSel.append(o);
}
$("loadprofile").onclick = () => cmd("profile", `Load ${PROFILES.find((p) => p.id === +profileSel.value)?.name}`, +profileSel.value);
$("start").onclick = () => cmd("start", "Start", toMicro($("rateinput")));
$("setrate").onclick = () => cmd("rate", "Set rate", toMicro($("rateinput")));
$("bolus").onclick = () => cmd("bolus", "Bolus", toMicro($("bolusinput")));
$("stop").onclick = () => cmd("stop", "Stop");
$("resume").onclick = () => cmd("resume", "Resume");

$("c-kill").onclick = () => chaos("kill_sensor", "Kill /dev/sensor");
$("c-burn").onclick = () => chaos("burn_ai", "Saturate AI CPU (RR, 30 s)", 30);
$("c-burnoff").onclick = () => chaos("burn_ai_off", "Stop AI burn");
$("c-bolus").onclick = () => chaos("unsafe_bolus", "Unsafe bolus 20 mL");
$("c-aiwrite").onclick = () => chaos("ai_pump_write", "AI writes /dev/pump");
$("c-occl").onclick = () => chaos("occlude", "Occlusion ramp");
$("c-occloff").onclick = () => chaos("occlude_off", "Clear occlusion");
$("resetwin").onclick = () => model.resetWindow();

$("confirm").onclick = () => {
  const a = model.advisory;
  if (!a || !a.active) return;
  const id = nextId();
  // "confirmed" is shown only after QNX answers this request (model.confirmAnswered).
  if (send(confirmRequest(id, a))) model.confirmSent(id, a);
};
$("reject").onclick = () => {
  const a = model.advisory;
  if (!a || !a.active) return;
  if (send(dismissRequest(a))) {
    model.decided.set(`${a.epoch}:${a.id}`, "rejected");
    model.addLog(performance.now(), "advisory", `Advisory #${a.id} rejected by the operator: no command sent`);
  }
};

// ---------- rendering ----------
const fmtMs = (ms: number) => `${Math.round(ms)} ms`;
const us = (v: number | undefined) => (v === undefined ? "—" : v >= 10_000 ? `${(v / 1000).toFixed(1)} ms` : `${v} µs`);
const text = (id: string, s: string) => { const e = $(id); if (e.textContent !== s) e.textContent = s; };

function renderRestart(now: number) {
  const box = $("restart");
  const ep: RestartEpisode | null = model.restart && !model.restart.done ? model.restart : model.lastRestart;
  if (!ep) return;
  // Times run from the click (the kill happens later), so each one is an upper bound ("≤").
  const start = ep.killAt ?? ep.degradedAt!;
  const from = ep.killAt !== null ? "kill" : "fault";
  const back = ep.sensorBackAt !== null ? `sensor_mgr back (QPLMS) ≤ ${fmtMs(ep.sensorBackAt - start)}` : "";
  const deg = ep.degradedAt !== null ? `${from} → DEGRADED_SAFE ≤ ${fmtMs(ep.degradedAt - start)}` : "";
  if (!ep.done) {
    box.dataset.mode = "live";
    text("restartmain", ep.degradedAt === null ? "kill sent…" : `DEGRADED_SAFE ${fmtMs(now - ep.degradedAt)}`);
    text("restartdetail", [deg, back, ep.sensorBackAt !== null && model.last?.state === "DEGRADED_SAFE" ? "this profile waits for RESUME" : ""].filter(Boolean).join(" · "));
    return;
  }
  box.dataset.mode = ep.end === "ALARM" ? "alarm" : "done";
  const note = "host clock, 50 ms samples";
  if (ep.end === "not_seen") {
    text("restartmain", "RUNNING in every sample");
    text("restartdetail", "sensor_mgr restarted between two 50 ms telemetry samples (QPLMS restart 4–10 ms, measured in this VM)");
  } else if (ep.end === "RUNNING") {
    text("restartmain", `RUNNING again ≤ ${fmtMs(ep.runningAt! - start)}`);
    // A gap between "sensor back" and RUNNING is the operator's RESUME (stop-on-fault profiles).
    const waited = ep.sensorBackAt !== null && ep.runningAt! - ep.sensorBackAt > 500 ? " · includes the wait for RESUME" : "";
    text("restartdetail", `${deg} · ${back}${waited} (${note})`);
  } else {
    text("restartmain", `ended in ${ep.end}`);
    text("restartdetail", `${deg} · ${back}${ep.end === "ALARM" ? " · no RESUME before the degraded timeout" : ""}`);
  }
}

function renderAdvisory(link: boolean) {
  const box = $("advisory"), btns = $("advbtns");
  const a = model.advisory;
  let mode = "none", msg = "No active advisory. The AI watches the pressure trend and can only advise.";
  if (!link) { mode = "offline"; msg = "advisor offline (no link to the gateway)"; }
  else if (model.advisorOffline) { mode = "offline"; msg = "advisor offline: the AI process did not answer"; }
  else if (a) {
    const d = model.advisoryDecision(a);
    const what = `Occlusion trend: ${(a.pressure_pa / 1000).toFixed(1)} kPa, rising ${(a.slope_pa_s / 1000).toFixed(1)} kPa/s. Recommend ${a.rec.cmd.toUpperCase()}.`;
    const key = `${a.epoch}:${a.id}`;
    if (d === "sent") { mode = "rejected"; msg = `Confirm sent for advisory #${a.id}: waiting for the QNX answer.`; }
    else if (d === "confirmed") { mode = "confirmed"; msg = `Advisory #${a.id} confirmed by the operator: QNX accepted the STOP.`; }
    else if (d === "refused") { mode = "offline"; msg = `Confirm for advisory #${a.id} refused: ${model.refusal.get(key) ?? "no reason given"}. STOP not applied.`; }
    else if (d === "unknown") { mode = "offline"; msg = `Confirm for advisory #${a.id}: the link dropped before QNX answered. Check the loop state.`; }
    else if (d === "rejected") { mode = "rejected"; msg = `Advisory #${a.id} rejected by the operator. No command was sent.`; }
    else if (d === "answered") { mode = "rejected"; msg = `Advisory #${a.id} was answered on another screen (Confirm or Reject).`; }
    else if (a.active) { mode = "active"; msg = what; }
    else { msg = `Advisory #${a.id} cleared by the advisor (not acted on).`; }
  }
  box.dataset.mode = mode;
  text("advtext", msg);
  btns.hidden = mode !== "active";
}

function renderAiWrite() {
  const r = model.aiWrite;
  const box = $("aiwrite");
  if (!r) return;
  box.hidden = false;
  if (r.ai_open === "REFUSED") {
    box.dataset.bad = "0";
    text("aiwresult", `REFUSED · ${r.errname ?? "errno " + r.errno}`);
    text("aiwdetail", `ai_advisor open("/dev/pump", O_WRONLY) denied by the secpol policy (errno ${r.errno})`);
  } else if (r.ai_open === "SUCCEEDED") {
    box.dataset.bad = "1";
    text("aiwresult", "SUCCEEDED");
    text("aiwdetail", "the AI opened the pump for writing: the policy is not enforcing");
  } else {
    box.dataset.bad = "1";
    text("aiwresult", "no answer");
    text("aiwdetail", `the advisor did not answer (errno ${r.errno})`);
  }
}

function render() {
  const now = performance.now();
  const link = model.link(now);
  document.body.classList.toggle("lost", link.lost);
  $("lostbar").hidden = !link.lost;
  text("lostreason", link.reason);
  const pill = $("linkpill");
  pill.dataset.ok = link.lost ? "0" : "1";
  text("linkpill", link.lost ? `link lost · ${link.reason}` : `live · gateway ${model.gatewayIp}:9750`);

  const t = model.last;
  const st = $("state");
  st.dataset.state = t?.state ?? "NONE";
  text("statename", t?.state === "DEGRADED_SAFE" ? "DEGRADED SAFE" : t?.state ?? "—");
  const alarms = t?.alarms ? alarmNames(t.alarms) : [];
  const prof = PROFILES.find((p) => p.id === t?.profile);
  text("statedetail", alarms.length ? `alarm: ${alarms.join(", ")}` : prof ? prof.name : t ? "no profile loaded" : "");
  if (t) {
    text("rate", mlh(t.rate_ulh ?? 0));
    text("ratedetail", t.bolus_active ? `bolus running, ${mlFromNl(t.bolus_left_nl ?? 0)} mL left` : prof ? `profile limit ${mlh(prof.max)} mL/h (enforced on QNX)` : "");
    text("delivered", mlFromNl(t.delivered_nl ?? 0));
    text("pumpdelivered", `pump reports ${mlFromNl(t.pump_delivered_nl ?? 0)} mL`);
    text("pressure", ((t.pressure_pa ?? 0) / 1000).toFixed(1));
    text("drivers", `sensor ${t.sensor_ok ? "ok" : "DOWN"} · pump ${t.pump_ok ? "ok" : "DOWN"}`);
    const w = model.windowCounts();
    const mv = $("misses");
    text("misses", `${w.misses}`);
    mv.classList.toggle("bad", w.misses > 0);
    mv.classList.toggle("good", w.misses === 0);
    text("missesall", `in ${w.ticks} ticks in window · ${t.misses ?? 0} of ${t.ticks ?? 0} since loop start`);
    text("latemax", `last ${us(t.last_late_us)}`);
    text("latestats", `min ${us(t.late_us?.min)} · mean ${us(t.late_us?.mean)} · max ${us(t.late_us?.max)} (since loop start)`);
    text("permean", us(t.period_us?.mean));
    text("perstats", `min ${us(t.period_us?.min)} · max ${us(t.period_us?.max)} · skipped ${t.skipped ?? 0}`);
  }
  renderRestart(now);
  renderAdvisory(!link.lost);
  renderAiWrite();

  const ok = getComputedStyle(document.documentElement);
  const trace = ok.getPropertyValue("--trace"), warn = ok.getPropertyValue("--warn"), alarm = ok.getPropertyValue("--alarm");
  drawRateChart($<HTMLCanvasElement>("ratechart"), model.history, model.history.at(-1)?.at ?? now, HISTORY_MS);
  // period_hist: [underflow, 40 bins of 25 us over 9.5..10.5 ms, overflow]; T = 10 ms is the start of bin 21
  drawHist($<HTMLCanvasElement>("periodhist"), model.windowHist("period"),
    (i) => (i === 0 ? "<9.5" : i === 21 ? "10 ms" : i === 41 ? ">10.5" : ""),
    (i) => (i === 0 || i === 41 ? alarm : trace), [20.5]);
  // late_hist: 40 bins of 25 us over 0..1 ms, then overflow
  drawHist($<HTMLCanvasElement>("latehist"), model.windowHist("late"),
    (i) => (i === 0 ? "0" : i === 20 ? "0.5 ms" : i === 40 ? ">1 ms" : ""),
    (i) => (i === 40 ? warn : trace));

  renderLog();
}

let logLen = -1, logLast: unknown = null;
function renderLog() {
  const last = model.log.at(-1);
  if (model.log.length === logLen && last === logLast) return;
  logLen = model.log.length; logLast = last;
  const ol = $("log");
  ol.replaceChildren(...model.log.slice(-18).reverse().map((e) => {
    const li = document.createElement("li");
    li.dataset.k = e.kind;
    const tm = document.createElement("time");
    tm.textContent = new Date(performance.timeOrigin + e.at).toLocaleTimeString([], { hour12: false });
    const sp = document.createElement("span");
    sp.textContent = e.text;
    li.append(tm, sp);
    return li;
  }));
}

connect();
setInterval(render, 100);
render();
