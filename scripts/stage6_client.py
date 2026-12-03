"""Stage 6 host client for the HoldLine gateway (docs/protocol.md). Run with py -3 -I.

  stage6_client.py --ip IP ac2 [--kills 10] [--gap 4]
      SYN-A 50000 uL/h, then N chaos kill_sensor actions GAP s apart. For each kill it
      reads the latched `fault` fields of the telemetry and prints kill -> DEGRADED_SAFE,
      kill -> RUNNING, kill -> new sensor_mgr pid serving, and whether the latched times
      are later than the kill time (all VM CLOCK_MONOTONIC). Writes a JSON summary.
  stage6_client.py --ip IP burn --action burn_ai|burn_ai_fifo|none [--seconds 30]
                    [--record 34] [--out FILE]
      Sends the chaos burn (or nothing, for the baseline) and records every telemetry
      line for --record seconds to FILE (JSON lines, host time added as `host_s`).
      The numbers that prove AC3/AC4 come from hl_ctl on the VM and from the trace;
      this file only shows what the gateway saw (a FIFO 50 burn may stall it).
"""
import argparse
import json
import socket
import sys
import time

sys.stdout.reconfigure(encoding="utf-8")


class Gw:
    def __init__(self, ip, port):
        self.s = socket.create_connection((ip, port), timeout=5)
        self.s.settimeout(0.05)
        self.buf = b""

    def send(self, obj):
        self.s.sendall(json.dumps(obj).encode() + b"\n")

    def lines(self, until):
        """Yield parsed lines until host time `until` (time.time())."""
        while time.time() < until:
            try:
                data = self.s.recv(65536)
            except socket.timeout:
                continue
            if not data:
                raise ConnectionError("gateway closed the connection")
            self.buf += data
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                try:
                    yield json.loads(line.decode(errors="replace"))
                except ValueError:
                    continue

    def wait_for(self, pred, seconds):
        for m in self.lines(time.time() + seconds):
            if pred(m):
                return m
        return None


def cmd(gw, kind, value=None):
    req = {"op": "cmd", "id": f"s6-{kind}", "kind": kind}
    if value is not None:
        req["value"] = value
    gw.send(req)
    r = gw.wait_for(lambda m: m.get("t") == "result" and m.get("id") == req["id"], 2)
    print(f"{kind} {value if value is not None else ''}: {r.get('result') if r else 'NO ANSWER'}")
    return r


def ac2(a):
    gw = Gw(a.ip, a.port)
    cmd(gw, "stop")
    cmd(gw, "profile", 1)
    cmd(gw, "start", 50000)
    first = gw.wait_for(lambda m: m.get("t") == "telemetry" and m.get("state") == "RUNNING", 2)
    t_first = first["t_ns"]
    time.sleep(2)
    rows = []
    last_fault = first["fault"]
    for i in range(a.kills):
        t0 = time.time()
        gw.send({"op": "chaos", "id": f"k{i + 1}", "action": "kill_sensor"})
        cr = gw.wait_for(lambda m: m.get("t") == "chaos_result" and m.get("id") == f"k{i + 1}", 2)
        if cr is None or not cr.get("ok"):
            print(f"kill {i + 1}: chaos failed: {cr}")
            rows.append({"kill": i + 1, "error": cr})
            continue
        kt = cr["t_ns"]
        # wait until the loop latched a DEGRADED_SAFE entry and the return to RUNNING after this kill
        tel = gw.wait_for(lambda m: m.get("t") == "telemetry" and "fault" in m
                          and m["fault"]["degraded_count"] > last_fault["degraded_count"]
                          and m["fault"]["running_t_ns"] > m["fault"]["degraded_t_ns"], 2)
        if tel is None:
            print(f"kill {i + 1}: no DEGRADED_SAFE -> RUNNING episode seen in 2 s")
            rows.append({"kill": i + 1, "kill_t_ns": kt, "error": "no episode"})
            continue
        f = tel["fault"]
        last_fault = f
        row = {
            "kill": i + 1, "kill_t_ns": kt, "old_pid": cr.get("old_pid"), "new_pid": cr.get("new_pid"),
            "to_degraded_ms": (f["degraded_t_ns"] - kt) / 1e6,
            "to_running_ms": (f["running_t_ns"] - kt) / 1e6,
            "restart_ms": (cr["back_ns"] - kt) / 1e6 if cr.get("back_ns") else None,
            "to_sensor_fail_ms": (f["sensor_fail_t_ns"] - kt) / 1e6,
            "degraded_not_before_kill": f["degraded_t_ns"] >= kt,
            "sensor_fail_not_before_kill": f["sensor_fail_t_ns"] >= kt,
            "sensor_errno": f["sensor_errno"], "degraded_count": f["degraded_count"],
        }
        rows.append(row)
        print(f"kill {i + 1:2d}: ->DEGRADED_SAFE {row['to_degraded_ms']:6.2f} ms  ->RUNNING {row['to_running_ms']:6.2f} ms"
              f"  restart {row['restart_ms'] if row['restart_ms'] is None else round(row['restart_ms'], 2)} ms"
              f"  sensor_fail {row['to_sensor_fail_ms']:6.2f} ms  errno {f['sensor_errno']}"
              f"  latched>=kill {row['degraded_not_before_kill'] and row['sensor_fail_not_before_kill']}")
        rest = a.gap - (time.time() - t0)
        if rest > 0:
            for _ in gw.lines(time.time() + rest):
                pass
    end = gw.wait_for(lambda m: m.get("t") == "telemetry" and "t_ns" in m, 2)
    cmd(gw, "stop")
    secs = (end["t_ns"] - t_first) / 1e9
    bound_nl = 100000 * 1000 * secs / 3600  # profile 1 max rate 100000 uL/h, in nL
    ok = [r for r in rows if "error" not in r]
    summary = {
        "kills": a.kills, "episodes": len(ok),
        "all_latched_not_before_kill": all(r["degraded_not_before_kill"] and r["sensor_fail_not_before_kill"] for r in ok),
        "to_degraded_ms": [round(r["to_degraded_ms"], 3) for r in ok],
        "to_running_ms": [round(r["to_running_ms"], 3) for r in ok],
        "restart_ms": [None if r["restart_ms"] is None else round(r["restart_ms"], 3) for r in ok],
        "infusion_s": round(secs, 2), "state_end": end.get("state"),
        "delivered_nl": end.get("delivered_nl"), "pump_delivered_nl": end.get("pump_delivered_nl"),
        "expected_nl_at_50000": round(50000 * 1000 * secs / 3600), "bound_nl_at_profile_max": round(bound_nl),
        "ticks": end.get("ticks"), "misses": end.get("misses"), "late_us": end.get("late_us"),
    }
    print(json.dumps(summary, indent=1))
    if a.out:
        with open(a.out, "w", encoding="utf-8") as fh:
            json.dump({"rows": rows, "summary": summary}, fh, indent=1)


def burn(a):
    gw = Gw(a.ip, a.port)
    out = open(a.out, "w", encoding="utf-8") if a.out else None
    t0 = time.time()
    if a.action != "none":
        gw.send({"op": "chaos", "id": "s6-burn", "action": a.action, "seconds": a.seconds})
    n = 0
    gaps = []
    last = None
    for m in gw.lines(t0 + a.record):
        now = time.time() - t0
        m["host_s"] = round(now, 3)
        if m.get("t") == "telemetry":
            n += 1
            if last is not None:
                gaps.append(now - last)
            last = now
        elif m.get("t") != "hello":
            print(f"[{now:6.2f}s] {json.dumps(m)}")
        if out:
            out.write(json.dumps(m) + "\n")
    if out:
        out.close()
    print(f"gateway telemetry lines: {n} in {a.record} s; longest gap {max(gaps) if gaps else 0:.3f} s")


ap = argparse.ArgumentParser()
ap.add_argument("--ip", default="192.168.195.128")
ap.add_argument("--port", type=int, default=9750)
sub = ap.add_subparsers(dest="mode", required=True)
p2 = sub.add_parser("ac2")
p2.add_argument("--kills", type=int, default=10)
p2.add_argument("--gap", type=float, default=4.0)
p2.add_argument("--out")
pb = sub.add_parser("burn")
pb.add_argument("--action", default="burn_ai", choices=["burn_ai", "burn_ai_fifo", "none"])
pb.add_argument("--seconds", type=int, default=30)
pb.add_argument("--record", type=float, default=34.0)
pb.add_argument("--out")
a = ap.parse_args()
ac2(a) if a.mode == "ac2" else burn(a)
