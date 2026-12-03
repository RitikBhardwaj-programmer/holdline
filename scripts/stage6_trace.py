"""Summarise a HoldLine tracelogger capture (text from the host traceprinter). py -3 -I.

  stage6_trace.py TRACE.txt [--json OUT.json]

What it reports (every number comes from the trace):
  - who ran on CPU 1, by thread name, over the whole capture and over the burn window
    (first to last THRUNNING of an `ai/burn-*` thread);
  - whether any HoldLine thread ran on CPU 0 (only gateway and chaos are meant to);
  - the loop's own user events: TICK_START (1: d0 = tick, d1 = wake lateness in us),
    DEADLINE_MISS (3: d0 = lateness in us, d1 = tick), STATE (4);
  - for every deadline miss: which threads held CPU 1 between the tick's expected time
    and the loop's late wake (the "why" of AC4).
Timestamps: traceprinter prints the low 32 bits of the cycle counter; CONTROL TIME events
give the high bits and the counter is unwrapped per CPU.
"""
import argparse
import json
import re
import sys
from collections import defaultdict

sys.stdout.reconfigure(encoding="utf-8")

EV = re.compile(r"^t:0x([0-9a-f]+) CPU:(\d+) (\S+)\s*:(\S+)\s*(.*)$")
KV = re.compile(r"^\s+(\w+):(.*)$")
HOLDLINE = ("sensor_mgr", "pump_mgr", "control_loop", "ai_advisor", "gateway", "chaos")
ON_CPU0 = ("gateway", "chaos")


def s32(x):
    x &= 0xFFFFFFFF
    return x - (1 << 32) if x & 0x80000000 else x


def parse(path):
    cps = None
    msb = {}
    last = {}
    events = []  # (t_cycles, cpu, cls, name, rest, kv)
    cur = None
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if "TRACE_CYCLES_PER_SEC::" in line:
                cps = int(line.split("::")[1])
                continue
            m = EV.match(line)
            if m:
                lsb = int(m.group(1), 16)
                cpu = int(m.group(2))
                cls, name, rest = m.group(3), m.group(4), m.group(5)
                if cls == "CONTROL" and name == "TIME":
                    mm = re.search(r"msb:0x([0-9a-f]+)", rest)
                    msb[cpu] = int(mm.group(1), 16)
                    last[cpu] = lsb
                else:
                    if cpu in last and lsb < last[cpu]:
                        msb[cpu] = msb.get(cpu, 0) + 1
                    last[cpu] = lsb
                t = (msb.get(cpu, 0) << 32) | lsb
                cur = [t, cpu, cls, name, rest, {}]
                events.append(cur)
                continue
            k = KV.match(line)
            if k and cur is not None:
                cur[5][k.group(1)] = k.group(2).strip()
    events.sort(key=lambda e: e[0])
    return cps, events


def analyse(cps, events):
    pname, tname = {}, {}
    for t, cpu, cls, name, rest, kv in events:
        if name == "PROCCREATE_NAME" and "pid" in kv:
            pname[int(kv["pid"])] = kv.get("name", "?").split("/")[-1]
        elif name == "PROCTHREAD_NAME" and "pid" in kv:
            tname[(int(kv["pid"]), int(kv["tid"]))] = kv.get("name", "?")

    def label(pid, tid):
        p = pname.get(pid, f"pid{pid}")
        n = tname.get((pid, tid))
        return f"{p}:{n}" if n else f"{p}:tid{tid}"

    t_first, t_last = events[0][0], events[-1][0]
    # running intervals per CPU
    run = defaultdict(list)  # cpu -> [(start, end, pid, tid)]
    cur = {}
    cpu_hits = defaultdict(lambda: defaultdict(int))  # label -> cpu -> THRUNNING count
    ticks, misses, states = [], [], []
    ready_at = {}
    ready_wait = defaultdict(list)  # (pid, tid) -> READY -> RUNNING delays (cycles)
    for t, cpu, cls, name, rest, kv in events:
        if cls == "THREAD" and name == "THREADY":
            m = re.search(r"pid:(\d+) tid:(\d+)", rest)
            ready_at.setdefault((int(m.group(1)), int(m.group(2))), t)
        if cls == "THREAD" and name == "THRUNNING":
            m = re.search(r"pid:(\d+) tid:(\d+)", rest)
            pid, tid = int(m.group(1)), int(m.group(2))
            if (pid, tid) in ready_at:
                ready_wait[(pid, tid)].append(t - ready_at.pop((pid, tid)))
            if cpu in cur:
                s, p0, t0 = cur[cpu]
                run[cpu].append((s, t, p0, t0))
            cur[cpu] = (t, pid, tid)
            cpu_hits[(pid, tid)][cpu] += 1
        elif cls == "USREVENT":
            m = re.search(r"EVENT:(\d+)\s*, d0:0x([0-9a-f]+) d1:0x([0-9a-f]+)", name + " " + rest)
            if not m:
                continue
            code, d0, d1 = int(m.group(1)), int(m.group(2), 16), int(m.group(3), 16)
            if code == 1:
                ticks.append((t, d0, s32(d1)))
            elif code == 3:
                misses.append((t, s32(d0), d1))
            elif code == 4:
                states.append((t, d0, d1))
    for cpu, (s, p0, t0) in cur.items():
        run[cpu].append((s, t_last, p0, t0))

    def share(cpu, a, b):
        acc = defaultdict(int)
        for s, e, pid, tid in run[cpu]:
            lo, hi = max(s, a), min(e, b)
            if hi > lo:
                acc[label(pid, tid)] += hi - lo
        tot = b - a
        return sorted(((k, round(100.0 * v / tot, 2)) for k, v in acc.items()), key=lambda x: -x[1])

    burn = [i for i in run[1] if tname.get((i[2], i[3]), "").startswith("ai/burn-")]
    bw = (min(i[0] for i in burn), max(i[1] for i in burn)) if burn else None

    # HoldLine threads that ran on CPU 0 (only gateway and chaos should)
    off = {}
    for (pid, tid), per in cpu_hits.items():
        p = pname.get(pid, "")
        if p in HOLDLINE and p not in ON_CPU0 and per.get(0):
            off[label(pid, tid)] = dict(per)
    resid = {label(pid, tid): dict(per) for (pid, tid), per in cpu_hits.items() if pname.get(pid, "") in HOLDLINE}

    lat = [x[2] for x in ticks]
    us = lambda c: c * 1e6 / cps
    lat_sorted = sorted(lat)
    # why: who held CPU 1 between expected time and the late wake, for every tick that missed
    tick_by_n = {n: (t, l) for t, n, l in ticks}
    why = defaultdict(int)
    why_total = 0
    for t, l_us, n in misses:
        if n in tick_by_n:
            tw, lw = tick_by_n[n]
            a = tw - int(lw * cps / 1e6)
            for k, v in share(1, a, tw):
                why[k] += v * (tw - a) / 100.0
            why_total += tw - a
    why_pct = sorted(((k, round(100.0 * v / why_total, 2)) for k, v in why.items()), key=lambda x: -x[1]) if why_total else []

    tick_waits = sorted(w for k, v in ready_wait.items() if tname.get(k) == "control_loop/tick" for w in v)
    rw = {
        "count": len(tick_waits),
        "mean_us": round(us(sum(tick_waits) / len(tick_waits)), 1) if tick_waits else None,
        "p99_us": round(us(tick_waits[int(0.99 * (len(tick_waits) - 1))]), 1) if tick_waits else None,
        "max_us": round(us(tick_waits[-1]), 1) if tick_waits else None,
    }

    return {
        "capture_s": round((t_last - t_first) / cps, 3),
        "loop_tick_ready_to_running": rw,
        "burn_window_s": round((bw[1] - bw[0]) / cps, 3) if bw else 0,
        "cpu1_share_whole_capture_pct": share(1, t_first, t_last)[:12],
        "cpu1_share_burn_window_pct": share(1, *bw)[:12] if bw else [],
        "holdline_thrunning_by_cpu": resid,
        "holdline_threads_on_cpu0_unexpected": off,
        "ticks_in_trace": len(ticks),
        "tick_lateness_us": {
            "min": min(lat) if lat else None, "mean": round(sum(lat) / len(lat)) if lat else None,
            "p99": lat_sorted[int(0.99 * (len(lat) - 1))] if lat else None, "max": max(lat) if lat else None,
            "over_5000": sum(1 for x in lat if x > 5000),
        },
        "deadline_miss_events": len(misses),
        "worst_misses": sorted(({"tick": n, "lateness_us": l} for t, l, n in misses), key=lambda x: -x["lateness_us"])[:5],
        "state_events": len(states),
        "cpu1_holders_while_loop_late_pct": why_pct[:8],
        "late_time_total_ms": round(us(why_total) / 1000, 2),
    }


def excerpt(cps, events, tick):
    """CPU 1 scheduling and loop events from the expected time of TICK to its TICK_END,
    with thread names and times in ms after the expected time."""
    pname, tname = {}, {}
    for t, cpu, cls, name, rest, kv in events:
        if name == "PROCCREATE_NAME" and "pid" in kv:
            pname[int(kv["pid"])] = kv.get("name", "?").split("/")[-1]
        elif name == "PROCTHREAD_NAME" and "pid" in kv:
            tname[(int(kv["pid"]), int(kv["tid"]))] = kv.get("name", "?")
    start = end = None
    for t, cpu, cls, name, rest, kv in events:
        m = re.search(r"EVENT:(\d+)\s*, d0:0x([0-9a-f]+) d1:0x([0-9a-f]+)", name + " " + rest) if cls == "USREVENT" else None
        if m and int(m.group(2), 16) == tick:
            if m.group(1) == "1":
                start = t - int(s32(int(m.group(3), 16)) * cps / 1e6)
            elif m.group(1) == "2":
                end = t
    if start is None or end is None:
        print(f"tick {tick} not found")
        return
    codes = {"1": "TICK_START (d1 = wake lateness us)", "2": "TICK_END", "3": "DEADLINE_MISS", "4": "STATE"}
    print(f"tick {tick}: expected at 0.000 ms; CPU 1 events until its TICK_END")
    for t, cpu, cls, name, rest, kv in events:
        if cpu != 1 or t < start or t > end:
            continue
        ms = (t - start) * 1e3 / cps
        if cls == "THREAD" and name in ("THRUNNING", "THREADY"):
            m = re.search(r"pid:(\d+) tid:(\d+)", rest)
            pid, tid = int(m.group(1)), int(m.group(2))
            who = f"{pname.get(pid, pid)}:{tname.get((pid, tid), 'tid%d' % tid)}"
            print(f"{ms:8.3f} ms  {name:10s} {who}")
        elif cls == "USREVENT":
            m = re.search(r"EVENT:(\d+)\s*, d0:0x([0-9a-f]+) d1:0x([0-9a-f]+)", name + " " + rest)
            print(f"{ms:8.3f} ms  USER {codes.get(m.group(1), m.group(1))}: d0={int(m.group(2), 16)} d1={s32(int(m.group(3), 16))}")


ap = argparse.ArgumentParser()
ap.add_argument("trace")
ap.add_argument("--json")
ap.add_argument("--excerpt", type=int, metavar="TICK", help="print CPU 1 events around one tick instead")
a = ap.parse_args()
cps, ev = parse(a.trace)
if a.excerpt is not None:
    excerpt(cps, ev, a.excerpt)
    sys.exit(0)
r = analyse(cps, ev)
print(json.dumps(r, indent=1))
if a.json:
    with open(a.json, "w", encoding="utf-8") as fh:
        json.dump(r, fh, indent=1)
