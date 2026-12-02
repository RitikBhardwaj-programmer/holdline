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

test("restart episode: kill, DEGRADED_SAFE, sensor back, RUNNING", () => {
  const m = new Model();
  m.apply(tel(), 0);
  m.apply(parseLine('{"t":"chaos_result","id":"k","action":"kill_sensor","ok":true,"errno":0,"t_ns":5}')!, 100);
  m.apply(tel({ state: "DEGRADED_SAFE", sensor_ok: false }), 150);
  m.apply(tel({ state: "DEGRADED_SAFE", sensor_ok: true }), 200);
  m.apply(tel({ state: "RUNNING" }), 250);
  const r = m.lastRestart!;
  assert.deepEqual([r.killAt, r.degradedAt, r.sensorBackAt, r.runningAt, r.done], [100, 150, 200, 250, true]);
});

test("restart episode shorter than a sample: done after 1 s with degradedAt null", () => {
  const m = new Model();
  m.apply(parseLine('{"t":"chaos_result","id":"k","action":"kill_sensor","ok":true,"errno":0}')!, 0);
  m.apply(tel(), 50);
  assert.equal(m.lastRestart, null);
  m.apply(tel(), 1050);
  assert.equal(m.lastRestart!.done, true);
  assert.equal(m.lastRestart!.degradedAt, null);
  assert.equal(m.lastRestart!.end, "not_seen");
});

test("restart episode starts at the kill SEND time and ends in ALARM on a degraded timeout", () => {
  const m = new Model();
  m.killSentAt = 90;
  m.apply(parseLine('{"t":"chaos_result","id":"k","action":"kill_sensor","ok":true,"errno":0}')!, 100);
  m.apply(tel({ state: "DEGRADED_SAFE" }), 140);
  m.apply(tel({ state: "ALARM", alarms: 0x9 }), 9000);
  const r = m.lastRestart!;
  assert.equal(r.killAt, 90);
  assert.equal(r.end, "ALARM");
  assert.equal(r.runningAt, null);
  assert.equal(m.killSentAt, null);
});

test("a degraded sample that arrives before the kill reply stays in the episode", () => {
  const m = new Model();
  m.killSentAt = 10;
  m.apply(tel({ state: "DEGRADED_SAFE" }), 40);
  m.apply(parseLine('{"t":"chaos_result","id":"k","action":"kill_sensor","ok":true,"errno":0}')!, 45);
  m.apply(tel({ state: "RUNNING" }), 90);
  assert.deepEqual([m.lastRestart!.killAt, m.lastRestart!.degradedAt, m.lastRestart!.end], [10, 40, "RUNNING"]);
});

test("SYN-B: DEGRADED_SAFE waits for RESUME, the episode stays open", () => {
  const m = new Model();
  m.apply(tel({ state: "DEGRADED_SAFE", sensor_ok: false }), 0);
  m.apply(tel({ state: "DEGRADED_SAFE", sensor_ok: true }), 50);
  m.apply(tel({ state: "DEGRADED_SAFE", sensor_ok: true }), 5000);
  assert.equal(m.restart!.done, false);
  assert.equal(m.restart!.sensorBackAt, 50);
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
