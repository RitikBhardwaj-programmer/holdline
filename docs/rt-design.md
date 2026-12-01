# HoldLine real-time core design (Stage 2)

Status: draft for review, 2026-12-01. Written before the QNX SDP was installed. Revised the same day after an independent review (pump expiry and volume cap, drug library on QNX, bolus lockout, AI source rule, shared sensor budget, jitter tick numbering, sensor flapping).
Items marked **verify on VM** are QNX behaviour I expect from the docs but have not run.
Spec: `.claude/specs/holdline.md`. This file decides the "how" for FR2, FR4, FR7 and AC2, AC3, AC5, AC9.

## 1. Goals that can fail silently
1. The control loop runs every period, even when the AI uses 100% of the same core (AC3).
2. A lost sensor makes the loop safe within one period (AC2).
3. No command path reaches the pump without the clamp (AC5).
4. A low-priority process can never lower the loop's priority by sending it a message.

Each rule below names which goal it protects.

## 2. Processes, priorities and cores
QNX priorities: a higher number wins. Unprivileged processes may use 1–63 by default (**verify on VM**: `procnto -P`), so HoldLine stays at or below 63 and needs no priority ability.

| Process / thread | Policy | Priority | Core mask | Why |
|---|---|---|---|---|
| `control_loop` main thread | `SCHED_FIFO` | 50 | CPU 1 (`0x2`) | highest application priority (goal 1) |
| tick timer pulse | pulse | 50 | n/a | pulse priority = loop priority |
| `sensor_mgr` | `SCHED_FIFO` | 10 base, runs at client priority | CPU 1 | serves the loop at 50 through priority inheritance |
| `pump_mgr` | `SCHED_FIFO` | 10 base, runs at client priority | CPU 1 | same |
| `ai_advisor` (and its chaos burn thread) | `SCHED_RR` | 10 | CPU 1 | same core as the loop, on purpose (FR7) |
| `gateway` | `SCHED_RR` | 12 | CPU 0 (`0x1`) | off the proof core |
| contrast run only: `control_loop` | `SCHED_RR` | 10 | CPU 1 | equal to the AI (FR8, AC4) |

- The VM needs at least 2 vCPUs. CPU 0 keeps the system and the gateway; CPU 1 holds the whole control path plus the AI. Putting the drivers on CPU 1 too makes the AC3 proof stronger: everything competes on one core, and the loop still wins.
- Pinning uses `ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask)` in each process at start (before any other thread is created).
- The priority for the contrast run comes from a command-line option (`--contrast`), so the same binary runs both cases.

## 3. Channels and message rules (goal 4)
- `control_loop` creates its channel with `_NTO_CHF_FIXED_PRIORITY`. Without this flag, a `MsgReceive()` of a message from the gateway (priority 12) would drop the loop thread to priority 12 while it handles the message. Then the AI could not preempt it, but every priority-11..49 thread could. With the flag, the thread stays at 50.
- The loop is single-threaded. One `MsgReceive()` loop takes:
  - the tick pulse (code `HL_PULSE_TICK`),
  - the shutdown pulse (code `HL_PULSE_SHUTDOWN`),
  - command messages from the gateway (type `HL_MSG_CMD`). It replies at once with the clamp result; it never blocks on the gateway.
- Only `gateway` may connect to the loop's channel (secpol `channel connect` rule, Stage 4). The AI never sends commands. Advisories go AI → `gateway` → dashboard → operator Confirm → `gateway` → loop.
- The AI publishes advisories through its own path `/dev/advisor`. The gateway opens it and reads it. So the AI only connects to `/dev/sensor` (FR5), and nothing connects from the AI to the gateway.

## 4. One tick, step by step
Period `T` = 10 ms (tune after gate G2). The timer is `timer_create(CLOCK_MONOTONIC)` with a `SIGEV_PULSE` sigevent at priority 50, armed as periodic with an absolute start time `t0`.

`t0` is the timer's first expiry. Tick `n` is expected at `e_n = t0 + n*T`.

On each tick pulse:
1. `wake = clock_gettime(CLOCK_MONOTONIC)`. The pulse is taken as tick `last_n + 1` (tick 0 first). `lateness = wake - e_(last_n+1)`; it may be negative (early wake) or larger than `T` (stall).
   - Lateness below `-T/2`: a queued duplicate pulse. Run the control work (harmless) but record no statistics.
   - Lateness of `k*T` or more: `k` ticks were skipped; each counts as a missed deadline, and this wake is tick `last_n + 1 + k`.
   - Do not compute `n` as `(wake - t0) / T`: a wake 1 ns early would then look like a duplicate, and a 15 ms stall would report 5 ms.
2. `TraceEvent()` user event `HL_TE_TICK_START`.
3. Read one sample from `/dev/sensor` with a kernel timeout: `timer_timeout()` with `_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY` and `HL_SENSOR_TIMEOUT` = 2 ms, then `read()` (**verify on VM** that the timeout covers the `read()` message).
4. The sample is good only if all are true: the call returned in time, the size is right, the sequence number grew, and the sample timestamp is at most `T` old.
   A killed `sensor_mgr` makes the call fail (expected `EBADF`/`ESRCH`; **verify on VM**). After a failure, the loop closes the fd and tries to reopen `/dev/sensor` on the next ticks. The reopen and the read **share one 2 ms budget** per tick (one `timer_timeout()` deadline, not two). If the open uses it up, the tick counts as a bad sample.
5. Feed `{sensor_ok, sample, pump_ok, wake}` to the pure state machine (`qnx/common/state.c`). It returns the pump command: rate, `expire_ns` and `cap_nl`, plus any state change.
6. Write the command to `/dev/pump` (`devctl`) under `timer_timeout()` = 2 ms. A failed write sets `pump_ok = false` for the next tick.
   `pump_mgr` must enforce the command itself:
   - **Expiry (watchdog):** `expire_ns` = tick time + 2T. If no new command arrives by then, the pump goes to 0. A stalled or dead loop therefore stops the pump within 2T, instead of running the last rate forever.
   - **Volume cap:** during a bolus, `cap_nl` = remaining bolus volume. The pump stops the bolus at that volume even if the next tick is late. Outside a bolus, `cap_nl` = -1 (no cap).
   - The state machine's dose accounting models exactly this behaviour, so the logged "delivered" volume matches what the pump does.
7. Update telemetry (section 7). `TraceEvent()` user event `HL_TE_TICK_END`.
8. `done = clock_gettime()`. **Deadline miss** if `done > e_n + D`, with `D` = `T/2` = 5 ms, or if the tick was skipped (step 1). Each miss emits `HL_TE_DEADLINE_MISS` and increments the counter.

The worst-case work per tick is the sensor budget (2 ms, open and read together) plus the pump write (2 ms) plus pure compute. That is 4 ms, less than `D` = 5 ms, so a dead or hung driver cannot cause a missed deadline by itself (goal 1). An earlier draft gave open and read 2 ms each (6 ms > D); the shared budget fixes that.

## 5. Pulse codes, messages and trace events
Command, result and profile types live in `qnx/common/proto.h` (pure C). The pulse, message and trace codes below need `<sys/neutrino.h>`, so they go in a QNX-only header in Stage 3.

| Name | Value | Meaning |
|---|---|---|
| `HL_PULSE_TICK` | `_PULSE_CODE_MINAVAIL + 0` | periodic timer |
| `HL_PULSE_SHUTDOWN` | `_PULSE_CODE_MINAVAIL + 1` | clean stop (for the trace window) |
| `HL_MSG_CMD` | `_IO_MAX + 1` | command from gateway |
| `HL_TE_TICK_START` | user event 1 | |
| `HL_TE_TICK_END` | user event 2 | |
| `HL_TE_DEADLINE_MISS` | user event 3 | data: lateness µs, tick number |
| `HL_TE_STATE` | user event 4 | data: old state, new state |
| `HL_TE_CLAMP` | user event 5 | data: requested, applied |

Commands (`hl_cmd.kind`): `SET_PROFILE` (value = drug library id), `START`, `SET_RATE`, `BOLUS`, `STOP`, `RESUME`. Every command carries a `source`: `OPERATOR`, `DASHBOARD` or `AI_CONFIRMED`. All sources pass the same clamp (goal 3). `AI_CONFIRMED` may only send `STOP` or `SET_RATE` (rule C11).

## 6. Units
All doses are integers, so there are no float or NaN cases:
- rate: µL/h (`int32_t`); 100 mL/h = 100000.
- volume: nL (`int64_t`) for delivered totals; bolus size in µL.
- time: ns (`int64_t`) from `CLOCK_MONOTONIC`.
- pressure: Pa (`int32_t`).

Delivered volume per tick = `rate_ulh * dt_ns / 3600000000` nL, i.e. `(µL/h × ns × 1000 nL/µL) / (3.6e12 ns/h)`. The remainder is carried to the next tick, so rounding never loses or invents volume.

## 7. Telemetry without blocking the loop
`control_loop` writes a snapshot to shared memory `/holdline_telemetry` (`shm_open`, mode 0640) with a sequence lock: sequence odd while writing, even when done, with C11 `atomic_thread_fence`. `gateway` reads it at 20 Hz and retries when the sequence is odd or changed. The loop never waits for a reader. Telemetry holds: state, rate, delivered nL, last pressure, lateness and period histograms, miss count, last clamp, tick count.

## 8. Drug profile and clamp rules (FR4, AC5)
Profile fields: `id`, `name`, `min_rate_ulh`, `max_rate_ulh`, `bolus_rate_ulh`, `max_bolus_ul`, `bolus_lockout_s`, `stop_on_fault`.

**The drug library lives on QNX** (`qnx/common/druglib.c`, three synthetic profiles). The dashboard sends only a profile id. If the dashboard could send the limits themselves, the clamp would only enforce what the UI chose, and FR4 ("clamping happens on QNX, not in the UI") would be hollow.

Profile check (library entries are tested; `SET_PROFILE` only in `IDLE`): `0 < min ≤ max ≤ HL_ABS_MAX_RATE` (999 mL/h), `max < bolus_rate ≤ HL_ABS_MAX_RATE`, `0 < max_bolus ≤ HL_ABS_MAX_BOLUS` (50 mL), `bolus_lockout_s ≥ 0`. An unknown id is refused.

| Rule | Input | Result |
|---|---|---|
| C1 | rate ≤ 0 | REJECTED (use `STOP` to stop) |
| C2 | 0 < rate < min | REJECTED: raising it would invent a dose; a low value is usually a unit error |
| C3 | min ≤ rate ≤ max | ACCEPTED |
| C4 | rate > max | CLAMPED to max, logged (AC5) |
| C5 | bolus ≤ 0 | REJECTED |
| C6 | bolus > max_bolus | CLAMPED to max_bolus, logged (AC5) |
| C7 | bolus while one is active | REJECTED |
| C8 | command not allowed in the current state (section 9) | REJECTED |
| C9 | no profile loaded | REJECTED |
| C10 | bolus less than `bolus_lockout_s` after the last bolus start | REJECTED (stops back-to-back boluses) |
| C11 | `AI_CONFIRMED` source with anything but `STOP` or `SET_RATE` | REJECTED |

A bolus runs at the profile's `bolus_rate_ulh` until its volume is delivered; the rate is never commanded from outside. On the last tick the rate is lowered so the bolus ends on time; the pump's volume cap is what guarantees no overshoot.

## 9. State machine
States: `IDLE`, `RUNNING`, `DEGRADED_SAFE`, `ALARM`.
Constants: `HL_RECOVER_GOOD` = 3 good samples in a row; `HL_DEGRADED_MAX` = 5 s; `HL_FLAP_MAX` = 3 entries into DEGRADED_SAFE per `HL_FLAP_WINDOW` = 10 s; `HL_OCCLUSION_PA` = 80 kPa (synthetic).

| From | Event | To | Pump output and actions |
|---|---|---|---|
| IDLE | `START(rate)` passes clamp, sensor good, pump good | RUNNING | basal = clamped rate |
| IDLE | `START` with sensor or pump not good | IDLE | REJECTED |
| RUNNING | `SET_RATE` passes clamp | RUNNING | new basal |
| RUNNING | `BOLUS` passes clamp | RUNNING | bolus_rate until the bolus volume is delivered, then basal |
| RUNNING | sensor sample not good | DEGRADED_SAFE | cancel the bolus; hold basal, or 0 if `stop_on_fault`; raise alarm flag |
| RUNNING | sensor sample not good, and this is the 4th entry within 10 s | ALARM | 0 (a flapping sensor would otherwise never reach the 5 s timeout) |
| RUNNING / DEGRADED_SAFE | pump write failed | ALARM | cancel the bolus; write 0 on every tick (the first write that succeeds again shows the driver is back) |
| RUNNING / DEGRADED_SAFE | pressure ≥ `HL_OCCLUSION_PA` | ALARM | 0 |
| DEGRADED_SAFE | `HL_RECOVER_GOOD` good samples in a row and pump good | RUNNING | basal (the bolus stays cancelled) |
| DEGRADED_SAFE | longer than `HL_DEGRADED_MAX` | ALARM | 0 |
| ALARM | `RESUME`, sensor good, pump good, pressure below limit | RUNNING | basal |
| ALARM | `RESUME` otherwise | ALARM | REJECTED |
| any | `STOP` | IDLE | 0, bolus cancelled |
| IDLE | sensor or pump not good | IDLE | 0; readiness shows in telemetry (`last_sensor_ok`, `last_pump_ok`); `START` is refused until both are good |

Rules:
- `SET_RATE` and `BOLUS` are refused outside RUNNING. `SET_PROFILE` is refused outside IDLE (C8).
- Every state change emits `HL_TE_STATE` and a log line.
- A tick time earlier than the last one (should never happen with `CLOCK_MONOTONIC`) is clamped to the last time and sets the `CLOCK` alarm bit, so no volume is counted twice.
- A QPLMS component in `FAULT` (max tries reached) shows up here as a driver that never returns: DEGRADED_SAFE, then ALARM after 5 s. The gateway adds the QPLMS status to the dashboard if QPLMS exposes it (**verify on VM**, Stage 4).

AC2 check: the sensor is killed at time `k`. The next tick at most `T` later sees a failed read and enters DEGRADED_SAFE in that same tick, so the delay is ≤ one period. A bolus in progress stops at that tick. Over any run, the delivered volume is at most `max_rate × (basal time) + Σ accepted bolus volumes`, even with loop stalls (pump expiry and volume cap). The unit tests check this bound on every tick of 200 random runs with faults and stalls.

## 10. Jitter statistics (FR7, AC3)
Per tick the loop records:
- `lateness = wake - e_(last_n+1)` (ns, signed; section 4),
- `period = wake_n - wake_(n-1)`.

`qnx/common/jitter.c` keeps count, min, max and mean (integer running sum) for both, a lateness histogram with 25 µs bins up to 1 ms plus an overflow bin, a period histogram with 25 µs bins over `T ± 500 µs` plus underflow and overflow bins, and the miss count. All of it is fixed-size arrays, with no allocation in the loop.

## 11. Code split
- `qnx/common/` is pure C17 with no QNX headers: `clamp.c`, `druglib.c`, `state.c` (including the dose accounting), `jitter.c`, `proto.h`. Host gcc builds it and runs the unit tests (AC9). `qcc` builds the same files for the target.
- QNX-only code (channels, timers, `ThreadCtl`, `TraceEvent`, resource managers) stays in the process folders and calls `qnx/common`.

## 12. Open points to check on the VM (Stage 1 and 3)
- Default unprivileged priority ceiling (63?).
- `timer_timeout()` covering `read()` and `open()` on a resource manager.
- Errno after the server process is killed.
- Priority inversion at `sensor_mgr`: when it is serving the AI (priority 10) and the loop (50) sends, the kernel should boost the server to 50. If it does not, the loop waits for one AI request (a few µs). Measure this in the AC3 run, or give `sensor_mgr` a second thread.
- Whether VMware on top of Hyper-V keeps lateness under `D`. If not: raise `T` and record the measured numbers (spec VM caveat).
