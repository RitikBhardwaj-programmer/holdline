# HoldLine

A simulated infusion-pump controller on QNX SDP 8.0 (x86_64 VM), built for the QNX Global Hackathon 2026. **Simulation only, not a medical device.** Synthetic drug profiles (SYN-A/B/C).

The full build and evidence sections come in Stage 7. Plan: `.claude/plans/holdline.md`; spec: `.claude/specs/holdline.md`; protocol: `docs/protocol.md`.

## Run the dashboard

The browser cannot open raw TCP, so a small Node bridge turns the QNX gateway's TCP link (port 9750, JSON lines) into a WebSocket. The bridge keeps no infusion state and only forwards what the operator clicked. All limits and safety decisions stay on QNX.

Needs Node 24 and a running VM (find its IP with `sh scripts/vm-wait.sh`).

```
cd host/bridge     && npm ci && node src/server.js --ip <vm-ip>
cd host/dashboard  && npm ci && npm run dev
```

Then open http://127.0.0.1:5180.

| Port | What |
|---|---|
| 9750 | QNX `gateway` (TCP, in the VM) |
| 8790 | bridge WebSocket, `127.0.0.1` only (`--ws-port` or `HOLDLINE_BRIDGE_PORT`) |
| 5180 | Vite dev server (`vite.config.ts`) |

Without `--ip` (or `HOLDLINE_VM_IP`) the bridge tries 192.168.195.128 to .131 in turn. It accepts only the dashboard's own page (ports 5180 and 5181); `--origin` or `HOLDLINE_DASH_ORIGINS` (comma list) changes that. Tests: `npm test` in each folder (Node's built-in `node:test`).
