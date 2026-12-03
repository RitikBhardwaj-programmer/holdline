// Bridge behaviour against a fake gateway on localhost (no VM needed).
import { test } from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import { once } from "node:events";
import WebSocket from "ws";
import { createBridge, originAllowed, DEFAULT_ORIGINS } from "../src/bridge.js";

const ORIGIN = DEFAULT_ORIGINS[0];

async function bridgeTo(gwPort, extra = {}) {
  const wss = createBridge({ candidates: ["127.0.0.1"], gwPort, wsPort: 0, ...extra });
  await once(wss, "listening");
  return { wss, url: `ws://127.0.0.1:${wss.address().port}` };
}

/** Collects parsed messages from a client socket; next(pred) waits for a matching one. */
function inbox(ws) {
  const got = [];
  const waiters = [];
  ws.on("message", (d) => {
    const m = JSON.parse(d.toString());
    got.push(m);
    for (const w of [...waiters]) if (w.pred(m)) { waiters.splice(waiters.indexOf(w), 1); w.res(m); }
  });
  return {
    got,
    next: (pred) => {
      const hit = got.find(pred);
      if (hit) return Promise.resolve(hit);
      return new Promise((res) => waiters.push({ pred, res }));
    },
  };
}

async function freePort() {
  const s = net.createServer().listen(0, "127.0.0.1");
  await once(s, "listening");
  const p = s.address().port;
  s.close();
  await once(s, "close");
  return p;
}

test("origin rule: dashboard origin or no origin; any other page refused", () => {
  assert.equal(originAllowed(undefined, DEFAULT_ORIGINS), true);
  assert.equal(originAllowed("http://127.0.0.1:5180", DEFAULT_ORIGINS), true);
  assert.equal(originAllowed("http://localhost:3000", DEFAULT_ORIGINS), false);
  assert.equal(originAllowed("https://evil.example", DEFAULT_ORIGINS), false);
});

test("a WebSocket from another origin is refused at the handshake", async () => {
  const { wss, url } = await bridgeTo(await freePort());
  const ws = new WebSocket(url, { origin: "http://localhost:3000" });
  ws.on("error", () => {}); // terminate() below reports "closed before established"
  const [, res] = await once(ws, "unexpected-response");
  assert.equal(res.statusCode, 401);
  ws.terminate();
  wss.close();
});

test("while the gateway is down a request is answered with an error, not forwarded", async () => {
  const { wss, url } = await bridgeTo(await freePort());
  const ws = new WebSocket(url, { origin: ORIGIN });
  const box = inbox(ws);
  await once(ws, "open");
  const st = await box.next((m) => m.t === "bridge");
  assert.equal(st.gateway, "down");
  ws.send('{"op":"cmd","id":"c9","kind":"stop"}');
  const e = await box.next((m) => m.t === "error");
  assert.deepEqual([e.id, e.msg], ["c9", "bridge: gateway link down"]);
  ws.close();
  wss.close();
});

test("lines pass both ways; the gateway socket closes when the browser leaves", async () => {
  const gw = net.createServer();
  gw.listen(0, "127.0.0.1");
  await once(gw, "listening");
  const conn = once(gw, "connection");
  const { wss, url } = await bridgeTo(gw.address().port);
  const ws = new WebSocket(url, { origin: ORIGIN });
  const box = inbox(ws);
  const [sock] = await conn;
  await box.next((m) => m.t === "bridge" && m.gateway === "up");
  sock.write('{"t":"hello","proto":1}\n{"t":"telem');
  sock.write('etry","busy":0}\n');
  await box.next((m) => m.t === "telemetry");
  assert.deepEqual(box.got.filter((m) => m.t !== "bridge").map((m) => m.t), ["hello", "telemetry"]);
  let rx = "";
  sock.on("data", (d) => { rx += d; });
  ws.send('{"op":"cmd","id":"c1","kind":"stop"}');
  while (!rx.includes("\n")) await once(sock, "data");
  assert.equal(rx, '{"op":"cmd","id":"c1","kind":"stop"}\n');
  const gone = once(sock, "close");
  ws.close();
  await gone; // bridge destroyed its gateway socket
  wss.close();
  gw.close();
});

test("a silent gateway (link up, no lines) gets no request: it would run when the stall ends", async () => {
  const gw = net.createServer();
  gw.listen(0, "127.0.0.1");
  await once(gw, "listening");
  const conn = once(gw, "connection");
  const { wss, url } = await bridgeTo(gw.address().port, { silentMs: 100 });
  const ws = new WebSocket(url, { origin: ORIGIN });
  const box = inbox(ws);
  const [sock] = await conn;
  let rx = "";
  sock.on("data", (d) => { rx += d; });
  await box.next((m) => m.t === "bridge" && m.gateway === "up");
  // Connected, but no line yet: refused.
  ws.send('{"op":"cmd","id":"s1","kind":"stop"}');
  let e = await box.next((m) => m.t === "error" && m.id === "s1");
  assert.equal(e.msg, "bridge: gateway silent");
  // A fresh line: forwarded.
  sock.write('{"t":"hello","proto":1}\n');
  await box.next((m) => m.t === "hello");
  ws.send('{"op":"cmd","id":"s2","kind":"stop"}');
  while (!rx.includes("\n")) await once(sock, "data");
  // Then silence longer than silentMs (a stalled gateway): refused again, nothing written.
  await new Promise((r) => setTimeout(r, 200));
  ws.send('{"op":"cmd","id":"s3","kind":"stop"}');
  e = await box.next((m) => m.t === "error" && m.id === "s3");
  assert.equal(e.msg, "bridge: gateway silent");
  await new Promise((r) => setTimeout(r, 50));
  assert.equal(rx, '{"op":"cmd","id":"s2","kind":"stop"}\n');
  ws.close();
  wss.close();
  gw.close();
});

test("a gateway that accepts and closes at once (slots full) is retried with growing backoff", async () => {
  const gw = net.createServer((s) => s.destroy());
  gw.listen(0, "127.0.0.1");
  await once(gw, "listening");
  let n = 0;
  gw.on("connection", () => n++);
  const { wss, url } = await bridgeTo(gw.address().port);
  const ws = new WebSocket(url, { origin: ORIGIN });
  await once(ws, "open");
  await new Promise((r) => setTimeout(r, 1100));
  // Backoff 250, 500, 1000 ms: connects at about 0, 250 and 750 ms. A reset on every connect
  // would retry every 250 ms (5 connects).
  assert.ok(n >= 2 && n <= 3, `connects in 1.1 s: ${n}`);
  ws.close();
  wss.close();
  gw.close();
});

test("a frame over 1 KiB closes the browser socket (1009)", async () => {
  const { wss, url } = await bridgeTo(await freePort());
  const ws = new WebSocket(url, { origin: ORIGIN });
  await once(ws, "open");
  ws.send("x".repeat(2000));
  const [code] = await once(ws, "close");
  assert.equal(code, 1009);
  wss.close();
});
