// Line framing for the gateway protocol: one JSON object per line, '\n' ends a message.
// Pure functions, no I/O, so they can be tested (test/framing.test.js).

// The gateway reads a request into a 512-byte buffer with at most 511 bytes per recv(), so a
// request line is at most 511 bytes INCLUDING its '\n': 510 bytes of JSON (docs/protocol.md).
export const MAX_REQUEST_BYTES = 510;
export const MAX_LINE_BYTES = 64 * 1024; // guard against a gateway that never sends '\n'

/** Splits a byte stream into lines. push() returns the complete lines (without '\n'). */
export class LineSplitter {
  #buf = "";
  #dec = new TextDecoder("utf-8");
  #overflow = false;
  push(chunk) {
    this.#buf += this.#dec.decode(chunk, { stream: true });
    const out = [];
    let i;
    while ((i = this.#buf.indexOf("\n")) !== -1) {
      const line = this.#buf.slice(0, i).replace(/\r$/, "");
      this.#buf = this.#buf.slice(i + 1);
      if (this.#overflow) {
        this.#overflow = false; // the tail of an oversize line: drop it
      } else if (Buffer.byteLength(line, "utf8") > MAX_LINE_BYTES) {
        // an oversize line whose '\n' came in the same chunk: drop it too
      } else if (line.length > 0) {
        out.push(line);
      }
    }
    if (this.#buf.length > MAX_LINE_BYTES) {
      this.#buf = "";
      this.#overflow = true; // drop everything up to the next '\n'
    }
    return out;
  }
  reset() {
    this.#buf = "";
    this.#overflow = false;
    this.#dec = new TextDecoder("utf-8");
  }
}

/**
 * Checks one browser message before it goes to the gateway as a line.
 * The bridge never builds commands: it only forwards a valid single-line JSON object.
 * Returns { ok: true, line, id } or { ok: false, msg }.
 */
export function checkOutgoing(text) {
  if (typeof text !== "string") return { ok: false, msg: "text frames only" };
  const t = text.trim();
  if (t.length === 0 || /[\r\n]/.test(t)) return { ok: false, msg: "one line expected" };
  if (Buffer.byteLength(t, "utf8") > MAX_REQUEST_BYTES) return { ok: false, msg: "request over 510 bytes (511 with the newline)" };
  let v;
  try {
    v = JSON.parse(t);
  } catch {
    return { ok: false, msg: "not JSON" };
  }
  if (v === null || typeof v !== "object" || Array.isArray(v)) return { ok: false, msg: "JSON object expected" };
  return { ok: true, line: t + "\n", id: typeof v.id === "string" ? v.id : "" };
}

/** Reconnect delay: 250 ms, doubling, capped at 3 s. */
export function backoffMs(attempt) {
  return Math.min(3000, 250 * 2 ** Math.max(0, attempt));
}
