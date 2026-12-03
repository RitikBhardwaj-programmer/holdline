import { test } from "node:test";
import assert from "node:assert/strict";
import { parseLine, cmdRequest, confirmRequest, dismissRequest, chaosRequest, alarmNames } from "../src/protocol.ts";

// Real lines captured from the VM gateway (2026-12-02), shortened histograms.
const TEL = '{"t":"telemetry","busy":false,"stale":false,"state":"IDLE","rate_ulh":0,"delivered_nl":780738,"pump_delivered_nl":780732,"pressure_pa":16220,"profile":1,"alarms":0,"sensor_ok":1,"pump_ok":1,"bolus_active":0,"bolus_left_nl":0,"tick":40699,"ticks":35689,"misses":5050,"skipped":5011,"dup":0,"late_us":{"min":869,"mean":2755,"max":41713494},"period_us":{"min":1346,"mean":11404,"max":41722365},"last_late_us":1485,"clamp":{"req":0,"applied":0,"count":0},"late_hist":[0,2,5],"period_hist":[1143,219,321]}';
const ADV = '{"t":"advisory","epoch":400861583713,"id":1,"active":0,"kind":"occlusion_trend","pressure_pa":18460,"slope_pa_s":-5001,"rec":{"cmd":"stop","value":0},"confirmed":true}';

test("parses a full telemetry line, 0/1 flags become booleans", () => {
  const m = parseLine(TEL);
  assert.ok(m && m.t === "telemetry");
  assert.equal(m.state, "IDLE");
  assert.equal(m.sensor_ok, true);
  assert.equal(m.bolus_active, false);
  assert.equal(m.delivered_nl, 780738);
  assert.equal(m.stalls, undefined); // older gateway: field absent
  const s = parseLine(TEL.replace('"misses":5050,', '"misses":5050,"stalls":3,'));
  assert.ok(s && s.t === "telemetry");
  assert.equal(s.stalls, 3);
  assert.deepEqual(m.late_us, { min: 869, mean: 2755, max: 41713494 });
  assert.deepEqual(m.clamp, { req: 0, applied: 0, count: 0 });
  assert.deepEqual(m.period_hist, [1143, 219, 321]);
});
test("busy telemetry has only busy/stale", () => {
  const m = parseLine('{"t":"telemetry","busy":true,"stale":true}');
  assert.deepEqual(m, { t: "telemetry", busy: true, stale: true });
});
test("stale telemetry keeps its fields but is flagged", () => {
  const m = parseLine(TEL.replace('"stale":false', '"stale":true'));
  assert.ok(m && m.t === "telemetry" && m.stale && m.state === "IDLE");
});
test("telemetry with an unknown state is refused", () => {
  assert.equal(parseLine(TEL.replace('"IDLE"', '"WARP"')), null);
});
test("bad histogram values are dropped, not passed on", () => {
  const m = parseLine(TEL.replace('"late_hist":[0,2,5]', '"late_hist":[0,"x",5]'));
  assert.ok(m && m.t === "telemetry" && m.late_hist === undefined);
});
// Captured from the Stage 5 gateway with latched fault fields (2026-12-02).
const FAULT = ',"fault":{"degraded_count":2,"degraded_t_ns":2190616389585,"running_t_ns":2190646533659,"sensor_fail_count":2,"sensor_fail_t_ns":2190616389585,"sensor_errno":9},"t_ns":2190660215966';
test("parses the latched fault fields and the gateway time", () => {
  const m = parseLine(TEL.replace(',"late_hist"', FAULT + ',"late_hist"'));
  assert.ok(m && m.t === "telemetry");
  assert.deepEqual(m.fault, { degraded_count: 2, degraded_t_ns: 2190616389585, running_t_ns: 2190646533659, sensor_fail_count: 2, sensor_fail_t_ns: 2190616389585, sensor_errno: 9 });
  assert.equal(m.t_ns, 2190660215966);
});
test("a fault object with a missing or non-numeric field is dropped whole", () => {
  const m = parseLine(TEL.replace(',"late_hist"', FAULT.replace('"sensor_errno":9', '"sensor_errno":"x"') + ',"late_hist"'));
  assert.ok(m && m.t === "telemetry" && m.fault === undefined);
});
test("parses the kill_sensor reply with the restart time and pids", () => {
  const m = parseLine('{"t":"chaos_result","id":"k1","action":"kill_sensor","ok":true,"errno":0,"t_ns":2172862788071,"back_ns":2172866697531,"old_pid":5423136,"new_pid":5459970}');
  assert.ok(m && m.t === "chaos_result");
  assert.deepEqual([m.t_ns, m.back_ns, m.old_pid, m.new_pid], [2172862788071, 2172866697531, 5423136, 5459970]);
});
test("parses an advisory with active 0/1", () => {
  const m = parseLine(ADV);
  assert.ok(m && m.t === "advisory");
  assert.equal(m.active, false);
  assert.equal(m.confirmed, true);
  assert.equal(m.epoch, 400861583713);
  assert.deepEqual(m.rec, { cmd: "stop", value: 0 });
});
test("parses command results: clamped and loop unreachable", () => {
  const c = parseLine('{"t":"result","id":"c3","ok":true,"result":"CLAMPED","why":3,"requested":20000,"applied":5000}');
  assert.ok(c && c.t === "result" && c.result === "CLAMPED" && c.applied === 5000 && c.why === 3);
  const e = parseLine('{"t":"result","id":"c4","ok":false,"errno":2,"errname":"ENOENT"}');
  assert.ok(e && e.t === "result" && !e.ok && e.errname === "ENOENT");
});
test("parses the AI pump write chaos result (AC6)", () => {
  const m = parseLine('{"t":"chaos_result","id":"c9","action":"ai_pump_write","ok":true,"ai_open":"REFUSED","errno":1,"errname":"EPERM"}');
  assert.ok(m && m.t === "chaos_result");
  assert.equal(m.ai_open, "REFUSED");
  assert.equal(m.errname, "EPERM");
});
test("parses bridge status, error and hello", () => {
  assert.deepEqual(parseLine('{"t":"bridge","gateway":"down","ip":"192.168.195.130","port":9750}'),
    { t: "bridge", gateway: "down", ip: "192.168.195.130", port: 9750 });
  assert.deepEqual(parseLine('{"t":"error","id":"","msg":"bad request id"}'), { t: "error", id: "", msg: "bad request id" });
  assert.deepEqual(parseLine('{"t":"hello","proto":1}'), { t: "hello", proto: 1 });
});
test("refuses non-JSON, arrays, unknown types and broken bridge lines", () => {
  for (const l of ["", "nope", "[1,2]", "null", '{"t":"party"}', '{"t":"bridge","gateway":"maybe"}', '{"t":"advisory","id":1}']) {
    assert.equal(parseLine(l), null, l);
  }
});
test("request builders make the protocol's lines, never a source the client may not use", () => {
  assert.deepEqual(JSON.parse(cmdRequest("c1", "start", 20000.7)), { op: "cmd", id: "c1", kind: "start", source: "dashboard", value: 20000 });
  assert.deepEqual(JSON.parse(cmdRequest("c2", "stop")), { op: "cmd", id: "c2", kind: "stop", source: "dashboard" });
  assert.deepEqual(JSON.parse(confirmRequest("c3", { id: 7, epoch: 400861583713 })), { op: "confirm", id: "c3", advisory: 7, epoch: 400861583713 });
  assert.deepEqual(JSON.parse(dismissRequest({ id: 7, epoch: 1 })), { op: "dismiss", advisory: 7, epoch: 1 });
  assert.deepEqual(JSON.parse(chaosRequest("c4", "kill_sensor")), { op: "chaos", id: "c4", action: "kill_sensor" });
});
test("alarm bits get names", () => {
  assert.deepEqual(alarmNames(0x5), ["sensor", "occlusion"]);
  assert.deepEqual(alarmNames(0), []);
  assert.deepEqual(alarmNames(0x40), ["loop stall"]); // HL_ALARM_STALL (state.h)
});
