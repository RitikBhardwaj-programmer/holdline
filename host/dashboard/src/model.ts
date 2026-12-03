// Dashboard state, built only from what the gateway and bridge report. Pure code (no DOM),
// tested with node:test. The dashboard never decides safety: it shows the QNX side's results.
import type { Advisory, ChaosResult, CmdResult, Fault, LoopState, Message, Telemetry } from "./protocol.ts";
import { ERRNO, WHY } from "./protocol.ts";

export const TELEMETRY_TIMEOUT_MS = 1000; // no telemetry for 1 s = link lost (docs/protocol.md)
export const HISTORY_MS = 60_000;

export interface Sample { at: number; rate: number; delivered: number; state: LoopState }
export type LogKind = "clamp" | "accepted" | "rejected" | "chaos" | "advisory" | "link" | "error";
export interface LogEntry { at: number; kind: LogKind; text: string }
export type WsState = "connecting" | "open" | "closed";

export interface Link { lost: boolean; reason: string }

/** The last sensor kill, as chaos reported it (QNX CLOCK_MONOTONIC ns). */
export interface Kill { t: number; back: number | null; oldPid: number; newPid: number }

/**
 * What the restart badge shows. Built from the loop's latched fault fields and the chaos reply,
 * all on the QNX clock, so a 40 ms SYN-A episode between two 50 ms telemetry lines is not lost.
 */
export interface FaultSummary {
  mode: "none" | "live" | "done" | "alarm";
  main: string;
  /** The "last fault" line: kill -> DEGRADED_SAFE, -> RUNNING, sensor_mgr restart. */
  line: string;
  detail: string;
}

const msBetween = (a: number, b: number) => `${((b - a) / 1e6).toFixed(1)} ms`;
const errName = (e: number) => ERRNO[e] ?? `errno ${e}`;

export class Model {
  ws: WsState = "connecting";
  gateway: "up" | "down" | "unknown" = "unknown";
  gatewayIp = "";
  gatewayPort: number | null = null;
  last: Telemetry | null = null; // last telemetry with fields (not busy)
  lastTelAt = 0; // host time of the last telemetry line of any kind
  stale = false;
  busy = false;
  history: Sample[] = [];
  advisory: Advisory | null = null;
  /**
   * "epoch:id" -> what the operator did with it in this dashboard. A Confirm is "sent" until QNX
   * answers: "confirmed" only on an ok result for that request, "refused" on an error or a failed
   * result, "unknown" when the link dropped before the answer.
   */
  decided = new Map<string, Decision>();
  /** Confirm request id -> "epoch:id" of its advisory. */
  confirmReq = new Map<string, string>();
  /** "epoch:id" -> why QNX refused the Confirm. */
  refusal = new Map<string, string>();
  advisorOffline = false; // only from evidence: a chaos_result whose AI request was unreachable
  aiWrite: ChaosResult | null = null;
  log: LogEntry[] = [];
  /** Latest latched fault fields and the gateway time of that snapshot (QNX ns). */
  fault: Fault | null = null;
  qnxNow: number | null = null;
  kill: Kill | null = null;
  /** Histogram baselines for the "since reset" window. */
  baseLate: number[] | null = null;
  basePeriod: number[] | null = null;
  baseMisses = 0;
  baseTicks = 0;
  lateHist: number[] | null = null;
  periodHist: number[] | null = null;
  /** misses/ticks of the telemetry line that carried the current histograms (for a consistent reset). */
  private histMisses = 0;
  private histTicks = 0;
  /** request id -> label and value unit, to name results in the log. */
  pending = new Map<string, Pending>();
  private lastClampCount = -1;

  link(now: number): Link {
    if (this.ws !== "open") return { lost: true, reason: "bridge not reachable" };
    if (this.gateway !== "up") return { lost: true, reason: "gateway link down" };
    if (this.lastTelAt === 0 || now - this.lastTelAt > TELEMETRY_TIMEOUT_MS) return { lost: true, reason: "no telemetry for 1 s" };
    if (this.busy) return { lost: true, reason: "loop not readable" };
    if (this.stale) return { lost: true, reason: "telemetry stale (loop not advancing)" };
    return { lost: false, reason: "" };
  }

  addLog(at: number, kind: LogKind, text: string) {
    this.log.push({ at, kind, text });
    if (this.log.length > 200) this.log.splice(0, this.log.length - 200);
  }

  setWs(s: WsState, now: number) {
    if (s === this.ws) return;
    if (s === "closed" && this.ws === "open") this.addLog(now, "link", "bridge connection closed");
    this.ws = s;
    if (s !== "open") {
      this.gateway = "unknown";
      this.lastTelAt = 0; // a reconnect must see fresh telemetry before the link counts as live
      this.forgetAdvisory();
    }
  }

  /**
   * On link loss the shown advisory may be gone (advisor restart, cleared meanwhile): drop it, so an
   * old one is never confirmable. The gateway sends the current advisory again on reconnect.
   */
  private forgetAdvisory() {
    this.advisory = null;
    this.advisorOffline = false;
    for (const key of this.confirmReq.values()) if (this.decided.get(key) === "sent") this.decided.set(key, "unknown");
    this.confirmReq.clear();
  }

  /** Records a Confirm request sent for advisory a. */
  confirmSent(reqId: string, a: Advisory) {
    const key = `${a.epoch}:${a.id}`;
    this.pending.set(reqId, { label: `Confirm advisory #${a.id} (STOP)` });
    this.confirmReq.set(reqId, key);
    this.decided.set(key, "sent");
  }

  private confirmAnswered(reqId: string, ok: boolean, why: string) {
    const key = this.confirmReq.get(reqId);
    if (key === undefined) return;
    this.confirmReq.delete(reqId);
    this.decided.set(key, ok ? "confirmed" : "refused");
    if (!ok) this.refusal.set(key, why);
  }

  resetWindow() {
    this.baseLate = this.lateHist ? [...this.lateHist] : null;
    this.basePeriod = this.periodHist ? [...this.periodHist] : null;
    // The counters of the same line as the histograms, so both start at the same moment.
    this.baseMisses = this.lateHist ? this.histMisses : this.last?.misses ?? 0;
    this.baseTicks = this.lateHist ? this.histTicks : this.last?.ticks ?? 0;
  }

  /** Histogram since the last reset (or since the loop started, without a reset). */
  windowHist(which: "late" | "period"): number[] | null {
    const cur = which === "late" ? this.lateHist : this.periodHist;
    const base = which === "late" ? this.baseLate : this.basePeriod;
    if (!cur) return null;
    if (!base || base.length !== cur.length) return cur;
    // A loop restart resets its counters; then a bin can go below the baseline: show the raw counts.
    return cur.some((v, i) => v < base[i]) ? cur : cur.map((v, i) => v - base[i]);
  }

  windowCounts(): { misses: number; ticks: number } {
    const m = this.last?.misses ?? 0, t = this.last?.ticks ?? 0;
    if (m < this.baseMisses || t < this.baseTicks) return { misses: m, ticks: t };
    return { misses: m - this.baseMisses, ticks: t - this.baseTicks };
  }

  /**
   * What happened to an advisory. This screen's own Confirm/Reject wins. The gateway's `confirmed`
   * flag is also set by a `dismiss` (gateway.c), so from another screen it only means "answered".
   */
  advisoryDecision(a: Advisory): Decision | "answered" | undefined {
    const own = this.decided.get(`${a.epoch}:${a.id}`);
    if (own) return own;
    return a.confirmed ? "answered" : undefined;
  }

  apply(m: Message, now: number) {
    switch (m.t) {
      case "bridge": {
        const was = this.gateway;
        this.gateway = m.gateway;
        this.gatewayIp = m.ip;
        this.gatewayPort = m.port ?? null;
        if (was !== m.gateway && !(was === "unknown" && m.gateway === "down")) this.addLog(now, "link", m.gateway === "up" ? `gateway ${m.ip} connected` : "gateway link down");
        if (m.gateway === "down") {
          this.lastTelAt = 0;
          this.forgetAdvisory();
        }
        return;
      }
      case "hello":
        return;
      case "telemetry":
        return this.onTelemetry(m, now);
      case "advisory": {
        const prev = this.advisory;
        this.advisory = m;
        this.advisorOffline = false;
        if (!prev || prev.id !== m.id || prev.epoch !== m.epoch || prev.active !== m.active) {
          if (m.active) this.addLog(now, "advisory", `AI advisory #${m.id}: occlusion trend ${(m.pressure_pa / 1000).toFixed(1)} kPa, ${(m.slope_pa_s / 1000).toFixed(1)} kPa/s, recommends ${m.rec.cmd.toUpperCase()}`);
        }
        return;
      }
      case "result":
        return this.onResult(m, now);
      case "chaos_result":
        return this.onChaos(m, now);
      case "error": {
        const label = this.pending.get(m.id)?.label;
        this.pending.delete(m.id);
        this.confirmAnswered(m.id, false, m.msg);
        this.addLog(now, "error", `${label ? label + ": " : ""}${m.msg}`);
        return;
      }
    }
  }

  private onTelemetry(m: Telemetry, now: number) {
    this.lastTelAt = now;
    this.busy = m.busy;
    this.stale = m.stale;
    if (m.busy || m.state === undefined) return;
    // A restarted loop starts its counters at 0: the old baselines and histograms no longer apply.
    if (this.last?.ticks !== undefined && m.ticks !== undefined && m.ticks < this.last.ticks) {
      this.baseLate = []; this.basePeriod = []; // length mismatch = raw counts of the new loop
      this.baseMisses = 0; this.baseTicks = 0;
      this.lateHist = null; this.periodHist = null;
    }
    this.last = m;
    if (m.late_hist) this.lateHist = m.late_hist;
    if (m.period_hist) this.periodHist = m.period_hist;
    if (m.late_hist || m.period_hist) { this.histMisses = m.misses ?? 0; this.histTicks = m.ticks ?? 0; }
    // The timing window starts when this screen first sees the histograms, not at loop start.
    if (this.baseLate === null && this.lateHist && this.periodHist) this.resetWindow();
    if (!m.stale) {
      this.history.push({ at: now, rate: m.rate_ulh ?? 0, delivered: m.delivered_nl ?? 0, state: m.state });
      while (this.history.length && now - this.history[0].at > HISTORY_MS) this.history.shift();
    }
    // Clamps that did not come back as our own result (another client, a chaos bolus).
    if (m.clamp) {
      if (this.lastClampCount >= 0 && m.clamp.count > this.lastClampCount && !this.recentClampLogged(now)) {
        this.addLog(now, "clamp", `clamp: requested ${m.clamp.req} -> applied ${m.clamp.applied} (uL or uL/h, another client; loop clamp count ${m.clamp.count})`);
      }
      this.lastClampCount = m.clamp.count;
    }
    if (m.fault && !m.stale) this.onFault(m.fault, m.state, now);
    if (m.t_ns !== undefined && !m.stale) this.qnxNow = m.t_ns;
  }

  /** Logs latched events that happened since the previous line (they may lie between two lines). */
  private onFault(f: Fault, state: LoopState, now: number) {
    const p = this.fault;
    this.fault = f;
    // First line, or a restarted loop (its counters start at 0 again): nothing to compare.
    if (!p || f.degraded_count < p.degraded_count || f.sensor_fail_count < p.sensor_fail_count) return;
    if (f.degraded_count > p.degraded_count) {
      this.addLog(now, "chaos", `loop entered DEGRADED_SAFE (sensor ${errName(f.sensor_errno)}), latched by control_loop`);
    } else if (f.sensor_fail_count > p.sensor_fail_count) {
      this.addLog(now, "chaos", `sensor read failed (${errName(f.sensor_errno)}) while ${state}: no DEGRADED_SAFE (entered only from RUNNING)`);
    }
    if (f.running_t_ns !== p.running_t_ns && f.running_t_ns >= f.degraded_t_ns && f.degraded_t_ns > 0) {
      this.addLog(now, "accepted", `loop RUNNING again after ${msBetween(f.degraded_t_ns, f.running_t_ns)} in DEGRADED_SAFE`);
    }
  }

  /** The restart badge (see FaultSummary). Pure: reads only this model. */
  faultSummary(): FaultSummary {
    const f = this.fault, k = this.kill, state = this.last?.state;
    const note = "QNX clock, latched by control_loop · measured in this VM";
    if (!f) return { mode: "none", main: "no kill yet", line: "", detail: "Kill /dev/sensor in the chaos panel" };
    const after = (t: number, count: number) => count > 0 && t > 0 && (k === null || t >= k.t) ? t : null;
    const degraded = after(f.degraded_t_ns, f.degraded_count);
    const running = degraded !== null && f.running_t_ns >= degraded ? f.running_t_ns : null;
    const failed = after(f.sensor_fail_t_ns, f.sensor_fail_count);
    if (k === null && degraded === null) return { mode: "none", main: "no kill yet", line: "", detail: "Kill /dev/sensor in the chaos panel" };
    const start = k?.t ?? degraded!;
    const from = k ? "kill" : "fault";
    const parts: string[] = [];
    if (degraded !== null && k) parts.push(`kill → DEGRADED_SAFE ${msBetween(k.t, degraded)}`);
    if (running !== null) parts.push(`${k ? "" : "DEGRADED_SAFE "}→ RUNNING ${msBetween(start, running)}`);
    if (k) parts.push(k.back !== null ? `restart ${msBetween(k.t, k.back)}` : "sensor_mgr not back in 200 ms");
    const line = parts.join(" · ");
    if (degraded !== null && running === null) {
      if (state === "DEGRADED_SAFE") {
        const live = this.qnxNow !== null ? ` ${msBetween(degraded, this.qnxNow)}` : "";
        return { mode: "live", main: `DEGRADED_SAFE${live}`, line,
          detail: this.last?.sensor_ok ? "sensor back · this profile waits for RESUME" : "sensor down" };
      }
      if (state === "ALARM") return { mode: "alarm", main: "ended in ALARM", line, detail: "no RESUME before the degraded timeout" };
      return { mode: "done", main: `ended in ${state ?? "?"}`, line, detail: "stopped while DEGRADED_SAFE" };
    }
    if (running !== null) {
      return { mode: "done", main: `RUNNING again in ${msBetween(start, running)}`, line,
        detail: `${from} to RUNNING · ${note}` };
    }
    // A kill with no DEGRADED_SAFE: the loop was not RUNNING, or did not see the failure.
    if (failed !== null) {
      return { mode: "done", main: "sensor down, no new DEGRADED_SAFE", line,
        detail: `loop saw ${errName(f.sensor_errno)} while ${state ?? "?"}; DEGRADED_SAFE is entered only from RUNNING` };
    }
    return { mode: "done", main: "loop saw no sensor failure", line, detail: note };
  }

  private recentClampLogged(now: number) {
    const e = this.log[this.log.length - 1];
    return e !== undefined && e.kind === "clamp" && now - e.at < 500;
  }

  private onResult(m: CmdResult, now: number) {
    const p = this.pending.get(m.id);
    const label = p?.label ?? m.id;
    const v = (x: number | undefined) => fmtValue(x ?? 0, p?.unit);
    this.pending.delete(m.id);
    if (!m.ok) {
      const err = `loop not reachable (${m.errname ?? "errno " + m.errno})`;
      this.confirmAnswered(m.id, false, err);
      this.addLog(now, "error", `${label}: ${err}`);
      return;
    }
    const why = m.why ? WHY[m.why] ?? `reason ${m.why}` : "";
    this.confirmAnswered(m.id, m.result !== "REJECTED", `loop REJECTED${why ? " (" + why + ")" : ""}`);
    if (m.result === "CLAMPED") {
      this.addLog(now, "clamp", `${label}: requested ${v(m.requested)} -> applied ${v(m.applied)} (CLAMPED${why ? ", " + why : ""})`);
    } else if (m.result === "REJECTED") {
      this.addLog(now, "rejected", `${label}: REJECTED${why ? " (" + why + ")" : ""}`);
    } else {
      this.addLog(now, "accepted", `${label}: ACCEPTED${m.applied !== undefined && m.applied !== 0 ? " " + v(m.applied) : ""}`);
    }
  }

  private onChaos(m: ChaosResult, now: number) {
    this.pending.delete(m.id);
    if (m.action === "ai_pump_write") {
      this.aiWrite = m;
      this.advisorOffline = m.ai_open === "unreachable";
      const txt = m.ai_open === "REFUSED" ? `AI open("/dev/pump", O_WRONLY): REFUSED ${m.errname ?? ""} (errno ${m.errno}) by the security policy`
        : m.ai_open === "SUCCEEDED" ? `AI open("/dev/pump", O_WRONLY): SUCCEEDED (policy not enforcing)`
        : `AI write test: advisor unreachable (errno ${m.errno})`;
      this.addLog(now, "chaos", txt);
      return;
    }
    if (m.action === "kill_sensor" && m.ok && m.t_ns) {
      // Times come from this reply (QNX clock), never from the click: each kill is its own episode.
      const back = m.back_ns ? m.back_ns : null;
      this.kill = { t: m.t_ns, back, oldPid: m.old_pid ?? 0, newPid: m.new_pid ?? 0 };
      this.addLog(now, "chaos", `SIGKILL sensor_mgr pid ${m.old_pid ?? "?"}: ` + (back !== null
        ? `new pid ${m.new_pid} serves /dev/sensor after ${msBetween(m.t_ns, back)} (QPLMS)`
        : "no new sensor_mgr within 200 ms"));
      return;
    }
    this.addLog(now, m.ok ? "chaos" : "error", `chaos ${m.action}: ${m.ok ? "done" : "failed, errno " + m.errno}`);
  }
}

export type Decision = "sent" | "confirmed" | "refused" | "unknown" | "rejected";

/** Wire unit of a request's value: bolus uL, rate uL/h, or a plain number (profile id). */
export type Unit = "uL" | "uL/h" | "";
export interface Pending { label: string; unit?: Unit }
/** A wire value shown in mL or mL/h. Display only. */
export function fmtValue(x: number, unit: Unit | undefined): string {
  if (unit === "uL") return `${(x / 1000).toFixed(3)} mL`;
  if (unit === "uL/h") return `${(x / 1000).toFixed(1)} mL/h`;
  return String(x);
}

/** Mean rate (uL/h) shown as mL/h with one decimal. Display only. */
export const mlh = (ulh: number) => (ulh / 1000).toFixed(1);
/** Volume nL shown as mL with three decimals. Display only. */
export const mlFromNl = (nl: number) => (nl / 1e6).toFixed(3);
