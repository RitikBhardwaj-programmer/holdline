import { test } from "node:test";
import assert from "node:assert/strict";
import { LineSplitter, checkOutgoing, backoffMs, MAX_LINE_BYTES } from "../src/framing.js";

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
test("backoff doubles from 250 ms and caps at 3 s", () => {
  assert.deepEqual([0, 1, 2, 3, 4, 10].map(backoffMs), [250, 500, 1000, 2000, 3000, 3000]);
});
