// HoldLine host bridge. Browser WebSocket <-> gateway TCP (JSON lines, docs/protocol.md).
// One gateway connection per browser connection: the gateway sends the current advisory to
// each new client, so the bridge needs no cache. No infusion state, no commands of its own.
import net from "node:net";
import { WebSocketServer } from "ws";
import { LineSplitter, checkOutgoing, backoffMs } from "./framing.js";

/** The dashboard's own origins (Vite dev 5180, preview 5181). */
export const DEFAULT_ORIGINS = ["http://127.0.0.1:5180", "http://localhost:5180", "http://127.0.0.1:5181", "http://localhost:5181"];
/** A request line is at most 511 bytes with its newline (gateway); a WebSocket frame over 1 KiB is refused. */
export const MAX_PAYLOAD = 1024;
/** A browser that stops reading: drop it once this much is queued (the gateway drops slow clients too). */
export const MAX_BUFFERED = 1 << 20;
/**
 * Refuse a request when no line came from the gateway for this long (telemetry is 20 Hz). A
 * stalled gateway (e.g. during a FIFO burn) keeps the TCP link up, so a written request would
 * wait in the buffers and run when the stall ends. This bounds that leftover window.
 */
export const GATEWAY_SILENT_MS = 500;

/**
 * Origin rule: a listed origin, or no Origin header at all (a non-browser local client, which
 * could open the gateway's TCP port directly anyway). Any other web page is refused.
 */
export const originAllowed = (origin, allowed) => !origin || allowed.includes(origin);

/**
 * opts: { candidates: string[], gwPort, wsPort, host = "127.0.0.1", origins = DEFAULT_ORIGINS,
 *         silentMs = GATEWAY_SILENT_MS }
 * Returns the WebSocketServer.
 */
export function createBridge(opts) {
  const { candidates, gwPort, wsPort, host = "127.0.0.1", origins = DEFAULT_ORIGINS, silentMs = GATEWAY_SILENT_MS } = opts;
  const wss = new WebSocketServer({
    host,
    port: wsPort,
    maxPayload: MAX_PAYLOAD,
    verifyClient: ({ origin }) => originAllowed(origin, origins),
  });

  wss.on("connection", (ws) => {
    let sock = null;
    let timer = null;
    let attempt = 0;
    let cand = 0;
    let closed = false;
    let up = false;
    let lastLineAt = 0; // performance.now() of the last line from the gateway on this link; 0 = none yet
    const split = new LineSplitter();
    const deliver = (text) => {
      if (ws.readyState !== ws.OPEN) return;
      if (ws.bufferedAmount > MAX_BUFFERED) {
        ws.terminate(); // the browser stopped reading: never queue without limit
        return;
      }
      ws.send(text);
    };
    const send = (obj) => deliver(JSON.stringify(obj));
    const status = () => send({ t: "bridge", gateway: up ? "up" : "down", ip: candidates[cand], port: gwPort });

    const connect = () => {
      if (closed) return;
      const s = net.createConnection({ host: candidates[cand], port: gwPort });
      sock = s;
      s.setNoDelay(true);
      s.setKeepAlive(true, 1000);
      s.setTimeout(3000, () => !up && s.destroy()); // connect attempt too slow
      s.once("connect", () => {
        up = true;
        lastLineAt = 0;
        s.setTimeout(0);
        split.reset();
        status();
      });
      s.on("data", (d) => {
        for (const line of split.push(d)) {
          // Reset the backoff only once the gateway really talks: one with all its client slots
          // taken accepts and closes at once, and must not be retried every 250 ms.
          if (lastLineAt === 0) attempt = 0;
          lastLineAt = performance.now();
          deliver(line);
        }
      });
      s.on("error", () => {}); // 'close' follows
      s.once("close", () => {
        const was = up;
        up = false;
        sock = null;
        if (closed) return;
        if (was) status();
        if (!was) cand = (cand + 1) % candidates.length; // try the next address only if this one never answered
        timer = setTimeout(connect, backoffMs(attempt++));
      });
    };

    ws.on("message", (data, isBinary) => {
      const r = checkOutgoing(isBinary ? null : data.toString("utf8"));
      if (!r.ok) return send({ t: "error", id: "", msg: "bridge: " + r.msg });
      if (!up || !sock) return send({ t: "error", id: r.id, msg: "bridge: gateway link down" });
      if (lastLineAt === 0 || performance.now() - lastLineAt > silentMs) return send({ t: "error", id: r.id, msg: "bridge: gateway silent" });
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
  return wss;
}
