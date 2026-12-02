// HoldLine host bridge. Browser WebSocket <-> gateway TCP (JSON lines, docs/protocol.md).
// One gateway connection per browser connection: the gateway sends the current advisory to
// each new client, so the bridge needs no cache. No infusion state, no commands of its own.
//   node src/server.js [--ip VM_IP] [--gw-port 9750] [--ws-port 8790]
//   env: HOLDLINE_VM_IP, HOLDLINE_GW_PORT, HOLDLINE_BRIDGE_PORT
import net from "node:net";
import { WebSocketServer } from "ws";
import { LineSplitter, checkOutgoing, backoffMs } from "./framing.js";

const args = process.argv.slice(2);
const opt = (name, env, dflt) => {
  const i = args.indexOf(name);
  return i >= 0 ? args[i + 1] : (process.env[env] ?? dflt);
};
const VM_IP = opt("--ip", "HOLDLINE_VM_IP", "");
const GW_PORT = Number(opt("--gw-port", "HOLDLINE_GW_PORT", "9750"));
const WS_PORT = Number(opt("--ws-port", "HOLDLINE_BRIDGE_PORT", "8790"));
// Without an IP, try the VMnet8 DHCP pool start in turn (the same list as scripts/vm-wait.sh).
const CANDIDATES = VM_IP ? [VM_IP] : ["192.168.195.128", "192.168.195.129", "192.168.195.130", "192.168.195.131"];
const LOCAL_ORIGIN = /^https?:\/\/(localhost|127\.0\.0\.1)(:\d+)?$/;

const wss = new WebSocketServer({
  host: "127.0.0.1",
  port: WS_PORT,
  verifyClient: ({ origin }) => !origin || LOCAL_ORIGIN.test(origin),
});

wss.on("connection", (ws) => {
  let sock = null;
  let timer = null;
  let attempt = 0;
  let cand = 0;
  let closed = false;
  let up = false;
  const split = new LineSplitter();
  const send = (obj) => ws.readyState === ws.OPEN && ws.send(JSON.stringify(obj));
  const status = () => send({ t: "bridge", gateway: up ? "up" : "down", ip: CANDIDATES[cand], port: GW_PORT });

  const connect = () => {
    if (closed) return;
    const s = net.createConnection({ host: CANDIDATES[cand], port: GW_PORT });
    sock = s;
    s.setNoDelay(true);
    s.setKeepAlive(true, 1000);
    s.setTimeout(3000, () => !up && s.destroy()); // connect attempt too slow
    s.once("connect", () => {
      up = true;
      attempt = 0;
      s.setTimeout(0);
      split.reset();
      status();
    });
    s.on("data", (d) => {
      for (const line of split.push(d)) if (ws.readyState === ws.OPEN) ws.send(line);
    });
    s.on("error", () => {}); // 'close' follows
    s.once("close", () => {
      const was = up;
      up = false;
      sock = null;
      if (closed) return;
      if (was) status();
      if (!was) cand = (cand + 1) % CANDIDATES.length; // try the next address only if this one never answered
      timer = setTimeout(connect, backoffMs(attempt++));
    });
  };

  ws.on("message", (data, isBinary) => {
    const r = checkOutgoing(isBinary ? null : data.toString("utf8"));
    if (!r.ok) return send({ t: "error", id: "", msg: "bridge: " + r.msg });
    if (!up || !sock) return send({ t: "error", id: r.id, msg: "bridge: gateway link down" });
    sock.write(r.line);
  });
  ws.on("close", () => {
    closed = true;
    clearTimeout(timer);
    sock?.destroy();
  });
  ws.on("error", () => {});
  status();
  connect();
});

wss.on("listening", () =>
  console.log(`holdline-bridge: ws://127.0.0.1:${WS_PORT} -> ${VM_IP || CANDIDATES.join(",")}:${GW_PORT}`));
wss.on("error", (e) => {
  console.error("holdline-bridge:", e.message);
  process.exit(1);
});
