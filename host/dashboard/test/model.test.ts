import { test } from "node:test";
import assert from "node:assert/strict";
import { Model, TELEMETRY_TIMEOUT_MS } from "../src/model.ts";
import { parseLine, type Telemetry } from "../src/protocol.ts";

const tel = (o: Partial<Telemetry> = {}): Telemetry => ({
  t: "telemetry", busy: false, stale: false, state: "RUNNING", rate_ulh: 20000, delivered_nl: 1000,
  sensor_ok: true, pump_ok: true, misses: 0, ticks: 100, clamp: { req: 0, applied: 0, count: 0 }, ...o,
});
const up = (m: Model, now = 0) => {
  m.setWs("open", now);
  m.apply({ t: "bridge", gateway: "up", ip: "10.0.0.1" }, now);
};

test("link: bridge closed, gateway down, silence, busy and stale all count as lost", () => {
  const m = new Model();
  assert.equal(m.link(0).reason, "bridge not reachable");
  m.setWs("open", 0);
  assert.equal(m.link(0).reason, "gateway link down");
  m.apply({ t: "bridge", gateway: "up", ip: "x" }, 0);
  assert.equal(m.link(0).reason, "no telemetry for 1 s");
  m.apply(tel(), 100);
  assert.equal(m.link(200).lost, false);
  assert.equal(m.link(100 + TELEMETRY_TIMEOUT_MS + 1).reason, "no telemetry for 1 s");
  m.apply(tel({ stale: true }), 2000);
  assert.equal(m.link(2000).reason, "telemetry stale (loop not advancing)");
  m.apply({ t: "telemetry", busy: true, stale: true }, 2100);
  assert.equal(m.link(2100).reason, "loop not readable");
  m.apply({ t: "bridge", gateway: "down", ip: "x" }, 2200);
  assert.equal(m.link(2200).reason, "gateway link down");
});

test("stale samples are not added to the live chart", () => {
  const m = new Model();
  up(m);
  m.apply(tel(), 50);
  m.apply(tel({ stale: true, rate_ulh: 99 }), 100);
  assert.equal(m.history.length, 1);
});

test("clamp result goes to the log as requested -> applied", () => {
  const m = new Model();
  m.pending.set("c1", { label: "Unsafe bolus", unit: "uL" });
  m.apply(parseLine('{"t":"result","id":"c1","ok":true,"result":"CLAMPED","why":3,"requested":20000,"applied":5000}')!, 10);
  const e = m.log.at(-1)!;
  assert.equal(e.kind, "clamp");
  assert.match(e.text, /Unsafe bolus: requested 20\.000 mL -> applied 5\.000 mL \(CLAMPED, above profile maximum\)/);
  // The same clamp then shows in telemetry: not logged twice.
  m.apply(tel({ clamp: { req: 0, applied: 0, count: 0 } }), 20);
  m.apply(tel({ clamp: { req: 20000, applied: 5000, count: 1 } }), 70);
  assert.equal(m.log.filter((x) => x.kind === "clamp").length, 1);
});

test("a clamp seen only in telemetry (another client) is logged", () => {
  const m = new Model();
  m.apply(tel({ clamp: { req: 0, applied: 0, count: 2 } }), 0);
  m.apply(tel({ clamp: { req: 500000, applied: 100000, count: 3 } }), 50);
  assert.match(m.log.at(-1)!.text, /requested 500000 -> applied 100000/);
});

// Latched fault fields. Numbers from a live SYN-A kill on the VM (2026-12-02): kill at K,
// new sensor_mgr at K + 4.24 ms, DEGRADED_SAFE at K + 4.75 ms, RUNNING at K + 34.90 ms.
const K = 2190611638233;
const F0 = { degraded_count: 1, degraded_t_ns: 2172866150229, running_t_ns: 2172896131594, sensor_fail_count: 1, sensor_fail_t_ns: 2172866150229, sensor_errno: 9 };
const killReply = (t = K, back = K + 4240650) =>
  parseLine(`{"t":"chaos_result","id":"k","action":"kill_sensor","ok":true,"errno":0,"t_ns":${t},"back_ns":${back},"old_pid":5459970,"new_pid":5464066}`)!;

test("SYN-A: a kill-to-RUNNING episode between two telemetry lines is shown from the latched fields", () => {
  const m = new Model();
  m.apply(tel({ fault: F0, t_ns: K - 50e6 }), 0);
  assert.equal(m.faultSummary().main, "RUNNING again in 30.0 ms"); // an earlier fault, no kill yet
  m.apply(killReply(), 10);
  // Every line shows RUNNING: only the counters and times tell that the episode happened.
  m.apply(tel({ fault: { ...F0, degraded_count: 2, sensor_fail_count: 2, degraded_t_ns: K + 4751352, sensor_fail_t_ns: K + 4751352, running_t_ns: K + 34895426 }, t_ns: K + 48e6 }), 50);
  const s = m.faultSummary();
  assert.equal(s.mode, "done");
  assert.equal(s.main, "RUNNING again in 34.9 ms");
  assert.equal(s.line, "kill → DEGRADED_SAFE 4.8 ms · → RUNNING 34.9 ms · restart 4.2 ms");
  const texts = m.log.map((e) => e.text).join("\n");
  assert.match(texts, /new pid 5464066 serves \/dev\/sensor after 4\.2 ms/);
  assert.match(texts, /loop entered DEGRADED_SAFE \(sensor EBADF\)/);
  assert.match(texts, /RUNNING again after 30\.1 ms in DEGRADED_SAFE/);
});

test("SYN-B: DEGRADED_SAFE is live until RESUME; ALARM when the degraded timeout ends it", () => {
  const m = new Model();
  const f1 = { ...F0, degraded_count: 2, sensor_fail_count: 2, degraded_t_ns: K + 5e6, sensor_fail_t_ns: K + 5e6 };
  m.apply(tel({ fault: F0 }), 0);
  m.apply(killReply(), 10);
  m.apply(tel({ state: "DEGRADED_SAFE", fault: f1, t_ns: K + 1005e6 }), 1000);
  let s = m.faultSummary();
  assert.equal(s.mode, "live");
  assert.equal(s.main, "DEGRADED_SAFE 1000.0 ms");
  assert.equal(s.detail, "sensor back · this profile waits for RESUME");
  m.apply(tel({ state: "ALARM", alarms: 0x8, fault: f1 }), 9000);
  s = m.faultSummary();
  assert.deepEqual([s.mode, s.main], ["alarm", "ended in ALARM"]);
  // RESUME instead: RUNNING returns, the time includes the wait for the operator.
  m.apply(tel({ fault: { ...f1, running_t_ns: K + 3e9 } }), 9050);
  assert.equal(m.faultSummary().main, "RUNNING again in 3000.0 ms");
});

test("a kill while IDLE: the sensor fails but the loop never enters DEGRADED_SAFE", () => {
  const m = new Model();
  m.apply(tel({ state: "IDLE", fault: F0 }), 0);
  m.apply(killReply(), 10);
  m.apply(tel({ state: "IDLE", fault: { ...F0, sensor_fail_count: 2, sensor_fail_t_ns: K + 5e6 } }), 50);
  const s = m.faultSummary();
  assert.equal(s.main, "sensor down, no new DEGRADED_SAFE");
  assert.equal(s.line, "restart 4.2 ms"); // no kill -> DEGRADED_SAFE time is shown
  assert.match(m.log.at(-1)!.text, /sensor read failed \(EBADF\) while IDLE/);
});

test("two quick kills: each uses its own QNX kill time; an older DEGRADED_SAFE is not reused", () => {
  const m = new Model();
  m.apply(tel({ fault: F0 }), 0);
  m.apply(killReply(K, K + 4e6), 10);
  const f1 = { ...F0, degraded_count: 2, sensor_fail_count: 2, degraded_t_ns: K + 5e6, sensor_fail_t_ns: K + 5e6, running_t_ns: K + 35e6 };
  m.apply(tel({ fault: f1 }), 50);
  const K2 = K + 60e6;
  m.apply(killReply(K2, K2 + 5e6), 70);
  assert.equal(m.faultSummary().main, "loop saw no sensor failure"); // nothing latched after K2 yet
  assert.equal(m.faultSummary().line, "restart 5.0 ms");
  m.apply(tel({ fault: { ...f1, degraded_count: 3, sensor_fail_count: 3, degraded_t_ns: K2 + 6e6, sensor_fail_t_ns: K2 + 6e6, running_t_ns: K2 + 36e6 } }), 100);
  assert.equal(m.faultSummary().line, "kill → DEGRADED_SAFE 6.0 ms · → RUNNING 36.0 ms · restart 5.0 ms");
});

test("a fault stamped before the kill is not this kill's episode (no tolerance on the screen)", () => {
  // control_loop stamps the fault times after sensor_step returns, so a failure this kill caused is
  // always later than the kill's t_ns. A time before it belongs to an earlier episode; accepting
  // "kill - one period" would let a previous kill's DEGRADED_SAFE (about 5 ms before the next kill
  // when two are sent back to back) count as the new one.
  const m = new Model();
  m.apply(tel({ fault: F0 }), 0);
  m.apply(killReply(), 10);
  const early = K - 200_000; // 0.2 ms before the kill: the old wake stamp of the race in the review
  m.apply(tel({ fault: { ...F0, degraded_count: 2, sensor_fail_count: 2, degraded_t_ns: early, sensor_fail_t_ns: early, running_t_ns: early + 30e6 } }), 50);
  assert.equal(m.faultSummary().main, "loop saw no sensor failure");
  // The same episode stamped after sensor_step (the fixed control_loop) is shown.
  const late = K + 300_000;
  m.apply(tel({ fault: { ...F0, degraded_count: 2, sensor_fail_count: 2, degraded_t_ns: late, sensor_fail_t_ns: late, running_t_ns: late + 30e6 } }), 100);
  assert.equal(m.faultSummary().line, "kill → DEGRADED_SAFE 0.3 ms · → RUNNING 30.3 ms · restart 4.2 ms");
});

test("a reconnect is not live until fresh telemetry comes; the pill gets the bridge's gateway port", () => {
  const m = new Model();
  up(m);
  m.apply({ t: "bridge", gateway: "up", ip: "10.0.0.1", port: 9751 }, 0);
  assert.equal(m.gatewayPort, 9751);
  m.apply(tel(), 100);
  assert.equal(m.link(150).lost, false);
  m.setWs("closed", 200);
  m.setWs("open", 300);
  m.apply({ t: "bridge", gateway: "up", ip: "10.0.0.1", port: 9751 }, 300);
  // Within 1 s of the old line, but that line came over the old connection.
  assert.equal(m.link(350).reason, "no telemetry for 1 s");
  m.apply(tel(), 400);
  assert.equal(m.link(450).lost, false);
});

test("a sensor_mgr that is not back within 200 ms is said so", () => {
  const m = new Model();
  m.apply(tel({ fault: F0 }), 0);
  m.apply(parseLine(`{"t":"chaos_result","id":"k","action":"kill_sensor","ok":true,"errno":0,"t_ns":${K},"back_ns":0,"old_pid":1,"new_pid":0}`)!, 10);
  assert.match(m.faultSummary().line, /sensor_mgr not back in 200 ms/);
  assert.match(m.log.at(-1)!.text, /no new sensor_mgr within 200 ms/);
});

test("fault fields: a restarted loop (counters back to 0) and stale lines log nothing", () => {
  const m = new Model();
  m.apply(tel({ fault: { ...F0, degraded_count: 5, sensor_fail_count: 5 } }), 0);
  const n = m.log.length;
  m.apply(tel({ fault: { degraded_count: 0, degraded_t_ns: 0, running_t_ns: 0, sensor_fail_count: 0, sensor_fail_t_ns: 0, sensor_errno: 0 } }), 50);
  assert.equal(m.log.length, n);
  m.apply(tel({ stale: true, fault: { ...F0, degraded_count: 9 } }), 100);
  assert.equal(m.fault!.degraded_count, 0);
  assert.equal(m.faultSummary().main, "no kill yet");
});

test("AI pump write: REFUSED/EPERM recorded; unreachable means advisor offline", () => {
  const m = new Model();
  m.apply(parseLine('{"t":"chaos_result","id":"a","action":"ai_pump_write","ok":true,"ai_open":"REFUSED","errno":1,"errname":"EPERM"}')!, 0);
  assert.equal(m.aiWrite!.errname, "EPERM");
  assert.equal(m.advisorOffline, false);
  assert.match(m.log.at(-1)!.text, /REFUSED EPERM/);
  m.apply(parseLine('{"t":"chaos_result","id":"b","action":"ai_pump_write","ok":false,"ai_open":"unreachable","errno":2,"errname":"ENOENT"}')!, 10);
  assert.equal(m.advisorOffline, true);
  m.apply(parseLine('{"t":"advisory","epoch":1,"id":1,"active":1,"kind":"occlusion_trend","pressure_pa":40000,"slope_pa_s":5000,"rec":{"cmd":"stop","value":0},"confirmed":false}')!, 20);
  assert.equal(m.advisorOffline, false);
});

test("advisory decision: own Confirm/Reject wins; the gateway flag alone means only 'answered'", () => {
  const m = new Model();
  const a = { t: "advisory" as const, epoch: 9, id: 3, active: true, kind: "k", pressure_pa: 0, slope_pa_s: 0, rec: { cmd: "stop", value: 0 }, confirmed: false };
  assert.equal(m.advisoryDecision(a), undefined);
  m.decided.set("9:3", "rejected");
  assert.equal(m.advisoryDecision(a), "rejected");
  assert.equal(m.advisoryDecision({ ...a, epoch: 10 }), undefined); // new advisor epoch: a different advisory
  // A dismissed advisory also comes back with confirmed:true (gateway.c), so a Reject stays a Reject...
  assert.equal(m.advisoryDecision({ ...a, confirmed: true }), "rejected");
  // ...and one answered on another screen is only "answered".
  assert.equal(m.advisoryDecision({ ...a, id: 4, confirmed: true }), "answered");
  m.decided.set("9:4", "confirmed");
  assert.equal(m.advisoryDecision({ ...a, id: 4, confirmed: true }), "confirmed");
});

const ADV = '{"t":"advisory","epoch":7,"id":2,"active":1,"kind":"occlusion_trend","pressure_pa":40000,"slope_pa_s":5000,"rec":{"cmd":"stop","value":0},"confirmed":false}';

test("Confirm is 'sent' until QNX answers; confirmed only on an ok result for that request", () => {
  const m = new Model();
  up(m);
  m.apply(parseLine(ADV)!, 0);
  m.confirmSent("d1", m.advisory!);
  assert.equal(m.advisoryDecision(m.advisory!), "sent");
  m.apply(parseLine('{"t":"result","id":"d0","ok":true,"result":"ACCEPTED","why":0}')!, 5); // another request
  assert.equal(m.advisoryDecision(m.advisory!), "sent");
  m.apply(parseLine('{"t":"result","id":"d1","ok":true,"result":"ACCEPTED","why":0}')!, 10);
  assert.equal(m.advisoryDecision(m.advisory!), "confirmed");
});

test("a Confirm refused by the gateway, the bridge or the loop shows as refused with the reason", () => {
  for (const [reply, why] of [
    ['{"t":"error","id":"d1","msg":"no such active advisory"}', "no such active advisory"],
    ['{"t":"error","id":"d1","msg":"bridge: gateway link down"}', "bridge: gateway link down"],
    ['{"t":"result","id":"d1","ok":false,"errno":3,"errname":"ESRCH"}', "loop not reachable (ESRCH)"],
    ['{"t":"result","id":"d1","ok":true,"result":"REJECTED","why":5}', "loop REJECTED (not allowed in this state)"],
  ] as const) {
    const m = new Model();
    up(m);
    m.apply(parseLine(ADV)!, 0);
    m.confirmSent("d1", m.advisory!);
    m.apply(parseLine(reply)!, 10);
    assert.equal(m.advisoryDecision(m.advisory!), "refused", reply);
    assert.match(m.refusal.get("7:2")!, new RegExp(why.replace(/[()]/g, "\\$&")));
  }
});

test("link loss drops the shown advisory; an unanswered Confirm becomes 'unknown'", () => {
  const m = new Model();
  up(m);
  m.apply(parseLine(ADV)!, 0);
  m.confirmSent("d1", m.advisory!);
  m.apply({ t: "bridge", gateway: "down", ip: "x" }, 10);
  assert.equal(m.advisory, null);
  assert.equal(m.decided.get("7:2"), "unknown");
  // A late answer to the forgotten request changes nothing.
  m.apply(parseLine('{"t":"result","id":"d1","ok":true,"result":"ACCEPTED","why":0}')!, 20);
  assert.equal(m.decided.get("7:2"), "unknown");
  // The same after the bridge WebSocket closes.
  up(m, 30);
  m.apply(parseLine(ADV)!, 30);
  m.advisorOffline = true;
  m.setWs("closed", 40);
  assert.equal(m.advisory, null);
  assert.equal(m.advisorOffline, false);
});

test("a loop restart resets the timing window even after the new counts pass the old baseline", () => {
  const m = new Model();
  m.apply(tel({ late_hist: [5, 5, 5], misses: 4, ticks: 1000 }), 0);
  m.resetWindow();
  m.apply(tel({ misses: 0, ticks: 2 }), 50); // restarted loop, no histogram in this line yet
  assert.equal(m.windowHist("late"), null);
  m.apply(tel({ late_hist: [9, 6, 6], misses: 6, ticks: 1200 }), 100);
  assert.deepEqual(m.windowHist("late"), [9, 6, 6]);
  assert.deepEqual(m.windowCounts(), { misses: 6, ticks: 1200 });
});

test("reset takes misses/ticks from the line that carried the histograms", () => {
  const m = new Model();
  m.apply(tel({ late_hist: [1, 1, 1], misses: 2, ticks: 100 }), 0);
  m.apply(tel({ misses: 3, ticks: 105 }), 50); // no histogram in this line
  m.resetWindow();
  assert.deepEqual(m.windowCounts(), { misses: 1, ticks: 5 });
});

test("histogram window subtracts the baseline, falls back to raw after a loop restart", () => {
  const m = new Model();
  m.apply(tel({ late_hist: [5, 5, 5], misses: 4, ticks: 100 }), 0);
  m.resetWindow();
  m.apply(tel({ late_hist: [7, 5, 9], misses: 5, ticks: 150 }), 50);
  assert.deepEqual(m.windowHist("late"), [2, 0, 4]);
  assert.deepEqual(m.windowCounts(), { misses: 1, ticks: 50 });
  m.apply(tel({ late_hist: [1, 0, 0], misses: 0, ticks: 3 }), 100);
  assert.deepEqual(m.windowHist("late"), [1, 0, 0]);
  assert.deepEqual(m.windowCounts(), { misses: 0, ticks: 3 });
});

test("history keeps 60 s", () => {
  const m = new Model();
  for (let t = 0; t <= 70_000; t += 50) m.apply(tel(), t);
  assert.ok(m.history[0].at >= 10_000);
});
