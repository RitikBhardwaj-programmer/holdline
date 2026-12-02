"""Small test client for the HoldLine gateway (docs/protocol.md). Stage 4 proofs only;
the Stage 5 Node bridge is the real client.

  py -3 -I scripts/gw_client.py [--ip IP] [--port 9750] [--seconds N] [--tel-every N]
        [--send JSON ...] [--after SECONDS JSON ...] [--close-after-send]

Each --send line goes out after connect. --after S JSON sends JSON S seconds later.
Prints every non-telemetry line and every Nth telemetry line, with the host time.
--confirm-advisory sends a Confirm for the first active advisory it sees.
"""
import argparse
import json
import socket
import sys
import time

sys.stdout.reconfigure(encoding="utf-8")
ap = argparse.ArgumentParser()
ap.add_argument("--ip", default="192.168.195.128")
ap.add_argument("--port", type=int, default=9750)
ap.add_argument("--seconds", type=float, default=3.0)
ap.add_argument("--tel-every", type=int, default=20)
ap.add_argument("--send", action="append", default=[])
ap.add_argument("--after", nargs=2, action="append", default=[], metavar=("SECONDS", "JSON"))
ap.add_argument("--confirm-advisory", action="store_true")
ap.add_argument("--close-after-send", action="store_true")
a = ap.parse_args()

s = socket.create_connection((a.ip, a.port), timeout=5)
s.settimeout(0.05)
t0 = time.time()
pending = sorted((float(d), j) for d, j in a.after)
buf = b""
ntel = 0
tel_times = []
confirmed = False
for j in a.send:
    s.sendall(j.encode() + b"\n")
if a.close_after_send:
    time.sleep(0.3)
    s.close()
    print("client closed the connection")
    sys.exit(0)
while time.time() - t0 < a.seconds:
    while pending and time.time() - t0 >= pending[0][0]:
        s.sendall(pending.pop(0)[1].encode() + b"\n")
    try:
        data = s.recv(65536)
    except socket.timeout:
        continue
    if not data:
        print("server closed the connection")
        break
    buf += data
    while b"\n" in buf:
        line, buf = buf.split(b"\n", 1)
        txt = line.decode(errors="replace")
        try:
            m = json.loads(txt)
        except ValueError:
            print("BAD JSON:", txt)
            continue
        now = time.time() - t0
        if m.get("t") == "telemetry":
            ntel += 1
            tel_times.append(now)
            if ntel % a.tel_every == 1:
                short = {k: v for k, v in m.items() if k not in ("late_hist", "period_hist")}
                print(f"[{now:6.2f}s] {json.dumps(short)}")
        else:
            print(f"[{now:6.2f}s] {txt}")
            if a.confirm_advisory and not confirmed and m.get("t") == "advisory" and m.get("active"):
                confirmed = True
                s.sendall((json.dumps({"op": "confirm", "id": "c-adv", "advisory": m["id"], "epoch": m.get("epoch")}) + "\n").encode())
if len(tel_times) > 2:
    span = tel_times[-1] - tel_times[0]
    print(f"telemetry: {ntel} lines in {span:.2f}s = {(ntel - 1) / span:.1f} Hz")
s.close()
