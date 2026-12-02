// HoldLine host bridge, command line. See bridge.js.
//   node src/server.js [--ip VM_IP] [--gw-port 9750] [--ws-port 8790] [--origin http://127.0.0.1:5180,...]
//   env: HOLDLINE_VM_IP, HOLDLINE_GW_PORT, HOLDLINE_BRIDGE_PORT, HOLDLINE_DASH_ORIGINS
import { createBridge, DEFAULT_ORIGINS } from "./bridge.js";

const args = process.argv.slice(2);
const opt = (name, env, dflt) => {
  const i = args.indexOf(name);
  return i >= 0 ? args[i + 1] : (process.env[env] ?? dflt);
};
const VM_IP = opt("--ip", "HOLDLINE_VM_IP", "");
const GW_PORT = Number(opt("--gw-port", "HOLDLINE_GW_PORT", "9750"));
const WS_PORT = Number(opt("--ws-port", "HOLDLINE_BRIDGE_PORT", "8790"));
const ORIGINS = opt("--origin", "HOLDLINE_DASH_ORIGINS", DEFAULT_ORIGINS.join(",")).split(",").map((s) => s.trim()).filter(Boolean);
// Without an IP, try the VMnet8 DHCP pool start in turn (the same list as scripts/vm-wait.sh).
const CANDIDATES = VM_IP ? [VM_IP] : ["192.168.195.128", "192.168.195.129", "192.168.195.130", "192.168.195.131"];

const wss = createBridge({ candidates: CANDIDATES, gwPort: GW_PORT, wsPort: WS_PORT, origins: ORIGINS });
wss.on("listening", () =>
  console.log(`holdline-bridge: ws://127.0.0.1:${WS_PORT} -> ${VM_IP || CANDIDATES.join(",")}:${GW_PORT} (origins ${ORIGINS.join(" ")})`));
wss.on("error", (e) => {
  console.error("holdline-bridge:", e.message);
  process.exit(1);
});
