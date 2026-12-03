// Gateway protocol (docs/protocol.md) as seen by the dashboard, plus the bridge's own
// status line. Pure code: no DOM, no sockets, so node:test can run it.
// Units stay as on the wire (uL/h, nL, us, Pa); conversion happens only for display.

export type LoopState = "IDLE" | "RUNNING" | "DEGRADED_SAFE" | "ALARM";
const STATES: readonly string[] = ["IDLE", "RUNNING", "DEGRADED_SAFE", "ALARM"];

export interface Stats { min: number; mean: number; max: number }

export interface Telemetry {
  t: "telemetry";
  busy: boolean;
  stale: boolean;
  // Absent when busy (docs/protocol.md): then only busy/stale are set.
  state?: LoopState;
  rate_ulh?: number;
  delivered_nl?: number;
  pump_delivered_nl?: number;
  pressure_pa?: number;
  profile?: number;
  alarms?: number;
  sensor_ok?: boolean;
  pump_ok?: boolean;
  bolus_active?: boolean;
  bolus_left_nl?: number;
  tick?: number;
  ticks?: number;
  misses?: number;
  /** Ticks that found a flowing pump command expired (pump watchdog stop); state.h HL_STALL_LATCH_NS. */
  stalls?: number;
  skipped?: number;
  dup?: number;
  late_us?: Stats;
  period_us?: Stats;
  last_late_us?: number;
  clamp?: { req: number; applied: number; count: number };
  /** Latched fault events from control_loop (QNX CLOCK_MONOTONIC ns, 0 = never). */
  fault?: Fault;
  /** Gateway's CLOCK_MONOTONIC when it read this snapshot (same clock as the fault times). */
  t_ns?: number;
  late_hist?: number[];
  period_hist?: number[];
}

export interface Fault {
  degraded_count: number;
  degraded_t_ns: number;
  running_t_ns: number;
  sensor_fail_count: number;
  sensor_fail_t_ns: number;
  sensor_errno: number;
}
const FAULT_KEYS = ["degraded_count", "degraded_t_ns", "running_t_ns", "sensor_fail_count", "sensor_fail_t_ns", "sensor_errno"] as const;

export interface Advisory {
  t: "advisory";
  epoch: number;
  id: number;
  active: boolean;
  kind: string;
  pressure_pa: number;
  slope_pa_s: number;
  rec: { cmd: string; value: number };
  confirmed: boolean;
}

export interface CmdResult {
  t: "result";
  id: string;
  ok: boolean;
  result?: "ACCEPTED" | "CLAMPED" | "REJECTED";
  why?: number;
  requested?: number;
  applied?: number;
  errno?: number;
  errname?: string;
}

export interface ChaosResult {
  t: "chaos_result";
  id: string;
  action: string;
  ok: boolean;
  errno: number;
  t_ns?: number;
  /** kill_sensor: when a new sensor_mgr pid first served /dev/sensor (0 = not within 200 ms). */
  back_ns?: number;
  old_pid?: number;
  new_pid?: number;
  ai_open?: "REFUSED" | "SUCCEEDED" | "unreachable";
  errname?: string;
}

export interface GwError { t: "error"; id: string; msg: string }
export interface Hello { t: "hello"; proto: number }
export interface BridgeStatus { t: "bridge"; gateway: "up" | "down"; ip: string; port?: number }

export type Message = Telemetry | Advisory | CmdResult | ChaosResult | GwError | Hello | BridgeStatus;

type Obj = Record<string, unknown>;
const isObj = (v: unknown): v is Obj => typeof v === "object" && v !== null && !Array.isArray(v);
const num = (v: unknown): number | undefined => (typeof v === "number" && Number.isFinite(v) ? v : undefined);
const str = (v: unknown): string | undefined => (typeof v === "string" ? v : undefined);
// The gateway sends some flags as 0/1 and some as true/false.
const flag = (v: unknown): boolean | undefined => (typeof v === "boolean" ? v : v === 0 || v === 1 ? v === 1 : undefined);
const stats = (v: unknown): Stats | undefined => {
  if (!isObj(v)) return undefined;
  const min = num(v.min), mean = num(v.mean), max = num(v.max);
  return min === undefined || mean === undefined || max === undefined ? undefined : { min, mean, max };
};
const numArr = (v: unknown): number[] | undefined =>
  Array.isArray(v) && v.every((x) => typeof x === "number" && Number.isFinite(x)) ? (v as number[]) : undefined;

/** Parses one line from the bridge. Returns null for anything that is not a known, well-formed message. */
export function parseLine(line: string): Message | null {
  let v: unknown;
  try {
    v = JSON.parse(line);
  } catch {
    return null;
  }
  if (!isObj(v)) return null;
  switch (v.t) {
    case "telemetry": {
      const busy = flag(v.busy) ?? false;
      const stale = flag(v.stale) ?? busy;
      const out: Telemetry = { t: "telemetry", busy, stale };
      if (busy) return out;
      const st = str(v.state);
      if (st === undefined || !STATES.includes(st)) return null;
      out.state = st as LoopState;
      for (const k of ["rate_ulh", "delivered_nl", "pump_delivered_nl", "pressure_pa", "profile", "alarms",
        "bolus_left_nl", "tick", "ticks", "misses", "stalls", "skipped", "dup", "last_late_us"] as const) {
        const n = num(v[k]);
        if (n !== undefined) out[k] = n;
      }
      out.sensor_ok = flag(v.sensor_ok);
      out.pump_ok = flag(v.pump_ok);
      out.bolus_active = flag(v.bolus_active);
      out.late_us = stats(v.late_us);
      out.period_us = stats(v.period_us);
      if (isObj(v.clamp)) {
        const req = num(v.clamp.req), applied = num(v.clamp.applied), count = num(v.clamp.count);
        if (req !== undefined && applied !== undefined && count !== undefined) out.clamp = { req, applied, count };
      }
      if (isObj(v.fault)) {
        const f = v.fault;
        if (FAULT_KEYS.every((k) => num(f[k]) !== undefined)) {
          out.fault = Object.fromEntries(FAULT_KEYS.map((k) => [k, f[k] as number])) as unknown as Fault;
        }
      }
      out.t_ns = num(v.t_ns);
      out.late_hist = numArr(v.late_hist);
      out.period_hist = numArr(v.period_hist);
      return out;
    }
    case "advisory": {
      const epoch = num(v.epoch), id = num(v.id), active = flag(v.active);
      if (epoch === undefined || id === undefined || active === undefined || !isObj(v.rec)) return null;
      return {
        t: "advisory", epoch, id, active,
        kind: str(v.kind) ?? "",
        pressure_pa: num(v.pressure_pa) ?? 0,
        slope_pa_s: num(v.slope_pa_s) ?? 0,
        rec: { cmd: str(v.rec.cmd) ?? "", value: num(v.rec.value) ?? 0 },
        confirmed: flag(v.confirmed) ?? false,
      };
    }
    case "result": {
      const ok = flag(v.ok);
      if (ok === undefined) return null;
      const r = str(v.result);
      return {
        t: "result", id: str(v.id) ?? "", ok,
        result: r === "ACCEPTED" || r === "CLAMPED" || r === "REJECTED" ? r : undefined,
        why: num(v.why), requested: num(v.requested), applied: num(v.applied),
        errno: num(v.errno), errname: str(v.errname),
      };
    }
    case "chaos_result": {
      const ok = flag(v.ok), action = str(v.action);
      if (ok === undefined || action === undefined) return null;
      const ai = str(v.ai_open);
      return {
        t: "chaos_result", id: str(v.id) ?? "", action, ok, errno: num(v.errno) ?? 0, t_ns: num(v.t_ns),
        back_ns: num(v.back_ns), old_pid: num(v.old_pid), new_pid: num(v.new_pid),
        ai_open: ai === "REFUSED" || ai === "SUCCEEDED" || ai === "unreachable" ? ai : undefined,
        errname: str(v.errname),
      };
    }
    case "error":
      return { t: "error", id: str(v.id) ?? "", msg: str(v.msg) ?? "" };
    case "hello":
      return { t: "hello", proto: num(v.proto) ?? 0 };
    case "bridge": {
      const g = v.gateway;
      if (g !== "up" && g !== "down") return null;
      return { t: "bridge", gateway: g, ip: str(v.ip) ?? "", port: num(v.port) };
    }
    default:
      return null;
  }
}

// ---- requests (the dashboard only builds what an operator clicked) ----
export type CmdKind = "profile" | "start" | "rate" | "bolus" | "stop" | "resume";
export type ChaosAction = "kill_sensor" | "occlude" | "occlude_off" | "unsafe_bolus" | "burn_ai" | "burn_ai_off" | "ai_pump_write";

export function cmdRequest(id: string, kind: CmdKind, value?: number): string {
  const o: Obj = { op: "cmd", id, kind, source: "dashboard" };
  if (value !== undefined) o.value = Math.trunc(value);
  return JSON.stringify(o);
}
export function confirmRequest(id: string, a: Pick<Advisory, "id" | "epoch">): string {
  return JSON.stringify({ op: "confirm", id, advisory: a.id, epoch: a.epoch });
}
export function dismissRequest(a: Pick<Advisory, "id" | "epoch">): string {
  return JSON.stringify({ op: "dismiss", advisory: a.id, epoch: a.epoch });
}
export function chaosRequest(id: string, action: ChaosAction, seconds?: number): string {
  const o: Obj = { op: "chaos", id, action };
  if (seconds !== undefined) o.seconds = seconds;
  return JSON.stringify(o);
}

// ---- names for display (qnx/common/proto.h, state.h, druglib.c) ----
export const WHY: Record<number, string> = {
  0: "",
  1: "value must be > 0",
  2: "below profile minimum",
  3: "above profile maximum",
  4: "bolus already active",
  5: "not allowed in this state",
  6: "no profile loaded",
  7: "unknown profile",
  8: "sensor/pump/pressure not ready",
  9: "bad command",
  10: "bolus lockout",
  11: "source not allowed",
};
/** errno names the sensor read can give after a kill (vm-notes: ESRCH, then EBADF; ENOENT on open). */
export const ERRNO: Record<number, string> = { 2: "ENOENT", 3: "ESRCH", 9: "EBADF", 260: "ETIMEDOUT" }; // QNX values
export const ALARM_BITS: [number, string][] = [
  [0x1, "sensor"], [0x2, "pump"], [0x4, "occlusion"], [0x8, "degraded timeout"], [0x10, "sensor flapping"], [0x20, "clock"],
  [0x40, "loop stall"],
];
export function alarmNames(mask: number): string[] {
  return ALARM_BITS.filter(([b]) => (mask & b) !== 0).map(([, n]) => n);
}
export const PROFILES: { id: number; name: string; min: number; max: number; maxBolus: number }[] = [
  { id: 1, name: "SYN-A basal", min: 1000, max: 100000, maxBolus: 5000 },
  { id: 2, name: "SYN-B potent", min: 500, max: 20000, maxBolus: 1000 },
  { id: 3, name: "SYN-C fluid", min: 10000, max: 250000, maxBolus: 20000 },
];
