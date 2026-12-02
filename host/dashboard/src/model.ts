// Dashboard state, built only from what the gateway and bridge report. Pure code (no DOM),
// tested with node:test. The dashboard never decides safety: it shows the QNX side's results.
import type { Advisory, ChaosResult, CmdResult, LoopState, Message, Telemetry } from "./protocol.ts";
import { WHY } from "./protocol.ts";

export const TELEMETRY_TIMEOUT_MS = 1000; // no telemetry for 1 s = link lost (docs/protocol.md)
export const HISTORY_MS = 60_000;
export const NOT_SEEN_AFTER_MS = 1000; // a kill with no degraded sample within 1 s: "not seen in samples"

export interface Sample { at: number; rate: number; delivered: number; state: LoopState }
export type LogKind = "clamp" | "accepted" | "rejected" | "chaos" | "advisory" | "link" | "error";
export interface LogEntry { at: number; kind: LogKind; text: string }
export type WsState = "connecting" | "open" | "closed";

export interface Link { lost: boolean; reason: string }

/** Kill to recovery, from what telemetry shows (host clock, 50 ms telemetry resolution). */
export interface RestartEpisode {
  /** Host time the kill request was SENT (the kill happens after it), so the times below are upper bounds. */
  killAt: number | null;
  degradedAt: number | null; // first telemetry with state DEGRADED_SAFE or sensor_ok false
  sensorBackAt: number | null; // first telemetry with sensor_ok true after degradedAt
  runningAt: number | null; // first RUNNING after degradedAt
  /** How it ended: RUNNING again, ALARM (e.g. degraded timeout), IDLE (stopped), or not seen in samples. */
  end: "RUNNING" | "ALARM" | "IDLE" | "not_seen" | null;
  done: boolean;
}

export class Model {
  ws: WsState = "connecting";
  gateway: "up" | "down" | "unknown" = "unknown";
  gatewayIp = "";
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
  restart: RestartEpisode | null = null;
  lastRestart: RestartEpisode | null = null;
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
  /** Set by the UI when it sends kill_sensor; used as the start of the restart episode. */
  killSentAt: number | null = null;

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
    this.trackRestart(m, now);
  }

  private recentClampLogged(now: number) {
    const e = this.log[this.log.length - 1];
    return e !== undefined && e.kind === "clamp" && now - e.at < 500;
  }

  private trackRestart(m: Telemetry, now: number) {
    const degraded = m.state === "DEGRADED_SAFE" || m.sensor_ok === false;
    let ep = this.restart;
    if (degraded && (!ep || ep.done)) {
      ep = { killAt: null, degradedAt: now, sensorBackAt: null, runningAt: null, end: null, done: false };
      this.restart = ep;
    } else if (degraded && ep && ep.degradedAt === null) {
      ep.degradedAt = now;
    }
    if (!ep || ep.done) return;
    const finish = (end: RestartEpisode["end"]) => {
      ep.end = end;
      ep.done = true;
      this.lastRestart = ep;
    };
    if (ep.killAt !== null && ep.degradedAt === null) {
      // Every sample since the kill showed RUNNING and a good sensor: the episode fell between two samples.
      if (now - ep.killAt > NOT_SEEN_AFTER_MS) finish("not_seen");
      return;
    }
    if (ep.degradedAt === null) return;
    if (ep.sensorBackAt === null && m.sensor_ok === true) ep.sensorBackAt = now;
    if (m.state === "RUNNING") {
      ep.runningAt = now;
      if (ep.sensorBackAt === null) ep.sensorBackAt = now;
      finish("RUNNING");
    } else if (m.state === "ALARM" || m.state === "IDLE") {
      finish(m.state);
    }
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
    if (m.action === "kill_sensor" && m.ok) {
      const sent = this.killSentAt !== null && this.killSentAt <= now ? this.killSentAt : now;
      this.killSentAt = null;
      // A degraded sample may already have arrived before this reply: keep it.
      const seen = this.restart && !this.restart.done && this.restart.degradedAt !== null ? this.restart : null;
      this.restart = seen ? { ...seen, killAt: sent }
        : { killAt: sent, degradedAt: null, sensorBackAt: null, runningAt: null, end: null, done: false };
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
