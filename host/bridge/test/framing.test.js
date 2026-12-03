import { test } from "node:test";
import assert from "node:assert/strict";
import { LineSplitter, checkOutgoing, backoffMs, MAX_LINE_BYTES, MAX_REQUEST_BYTES } from "../src/framing.js";

const b = (s) => Buffer.from(s, "utf8");

test("splits several lines in one chunk", () => {
  const s = new LineSplitter();
  assert.deepEqual(s.push(b('{"a":1}\n{"b":2}\n')), ['{"a":1}', '{"b":2}']);
});
test("joins a line split over chunks", () => {
  const s = new LineSplitter();
  assert.deepEqual(s.push(b('{"t":"tel')), []);
  assert.deepEqual(s.push(b('emetry"}\n{"x"')), ['{"t":"telemetry"}']);
  assert.deepEqual(s.push(b(":1}\n")), ['{"x":1}']);
});
test("handles a multi-byte character split across chunks", () => {
  const s = new LineSplitter();
  const e = b("µ\n");
  assert.deepEqual(s.push(e.subarray(0, 1)), []);
  assert.deepEqual(s.push(e.subarray(1)), ["µ"]);
});
test("drops empty lines and strips CR", () => {
  const s = new LineSplitter();
  assert.deepEqual(s.push(b('\n\r\n{"a":1}\r\n')), ['{"a":1}']);
});
test("drops an oversize line and recovers at the next newline", () => {
  const s = new LineSplitter();
  assert.deepEqual(s.push(b("x".repeat(MAX_LINE_BYTES + 10))), []);
  assert.deepEqual(s.push(b('tail\n{"ok":1}\n')), ['{"ok":1}']);
});
test("drops an oversize line even when its newline comes in the same chunk", () => {
  const s = new LineSplitter();
  assert.deepEqual(s.push(b("x".repeat(MAX_LINE_BYTES + 1) + '\n{"ok":1}\n')), ['{"ok":1}']);
  // A line of exactly the limit still passes.
  assert.deepEqual(s.push(b("y".repeat(MAX_LINE_BYTES) + "\n")).map((l) => l.length), [MAX_LINE_BYTES]);
});
test("reset forgets a partial line", () => {
  const s = new LineSplitter();
  s.push(b('{"a"'));
  s.reset();
  assert.deepEqual(s.push(b('{"b":1}\n')), ['{"b":1}']);
});

test("checkOutgoing accepts one JSON object and adds the newline", () => {
  const r = checkOutgoing('{"op":"cmd","id":"c1","kind":"stop"}');
  assert.equal(r.ok, true);
  assert.equal(r.line, '{"op":"cmd","id":"c1","kind":"stop"}\n');
  assert.equal(r.id, "c1");
});
test("checkOutgoing refuses multi-line, non-JSON, non-object, binary and oversize", () => {
  assert.equal(checkOutgoing('{"a":1}\n{"b":2}').ok, false);
  assert.equal(checkOutgoing("hello").ok, false);
  assert.equal(checkOutgoing("[1]").ok, false);
  assert.equal(checkOutgoing("null").ok, false);
  assert.equal(checkOutgoing("").ok, false);
  assert.equal(checkOutgoing(null).ok, false);
  assert.equal(checkOutgoing(JSON.stringify({ pad: "x".repeat(520) })).ok, false);
});
/** A JSON object of exactly n bytes. */
const objOf = (n) => {
  const base = JSON.stringify({ op: "cmd", id: "c1", pad: "" });
  return JSON.stringify({ op: "cmd", id: "c1", pad: "x".repeat(n - base.length) });
};
test("request size: 510 bytes of JSON pass (511 with the newline); 511 are refused", () => {
  // The gateway's buffer is 512 bytes and recv() reads at most 511: a 512-byte line never shows its newline.
  assert.equal(MAX_REQUEST_BYTES, 510);
  const r = checkOutgoing(objOf(510));
  assert.equal(r.ok, true);
  assert.equal(Buffer.byteLength(r.line), 511);
  const bad = checkOutgoing(objOf(511));
  assert.deepEqual(bad, { ok: false, msg: "request over 510 bytes (511 with the newline)" });
});
test("backoff doubles from 250 ms and caps at 3 s", () => {
  assert.deepEqual([0, 1, 2, 3, 4, 10].map(backoffMs), [250, 500, 1000, 2000, 3000, 3000]);
});
