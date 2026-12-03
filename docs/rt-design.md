# HoldLine real-time core design (Stage 2)

Status: draft for review, 2026-12-01. Written before the QNX SDP was installed. Revised the same day after an independent Opus review (pump expiry and volume cap, drug library on QNX, bolus lockout, AI source rule, shared sensor budget, jitter tick numbering, sensor flapping), and again after an Antigravity review (one-shot `timer_timeout()`, unblock needs a driver thread pool, skip duplicate ticks, runmask inheritance, lazy driver work, seqlock and shm rules, `/dev/pump` access, 2+ contrast burn threads, D2: stop-on-fault drugs wait for RESUME).
Items marked **verify on VM** are QNX behaviour I expect from the docs but have not run.
Spec: `.claude/specs/holdline.md`. This file decides the "how" for FR2, FR4, FR7 and AC2, AC3, AC5, AC9.

## 1. Goals that can fail silently
1. The control loop runs every period, even when the AI uses 100% of the same core (AC3).
2. A lost sensor makes the loop safe at the next tick: at most T plus that tick's wake lateness (AC2).
3. No command path reaches the pump without the clamp (AC5).
4. A low-priority process can never lower the loop's priority by sending it a message.

Each rule below names which goal it protects.

## 2. Processes, priorities and cores
QNX priorities: a higher number wins. Unprivileged processes may use 1–63 by default (`procnto -P`; 64 and up need `PROCMGR_AID_PRIORITY`. Sourced from the Antigravity review; confirm on the VM), so HoldLine stays at or below 63 and needs no priority ability.

| Process / thread | Policy | Priority | Core mask | Why |
|---|---|---|---|---|
| `control_loop` main thread | `SCHED_FIFO` | 50 | CPU 1 (`0x2`) | highest application priority (goal 1) |
| tick timer pulse | pulse | 50 | n/a | pulse priority = loop priority |
| `sensor_mgr` (thread pool, 2+ threads) | `SCHED_FIFO` | 10 base, runs at client priority | CPU 1 | serves the loop at 50 through priority inheritance |
| `pump_mgr` (thread pool, 2+ threads) | `SCHED_FIFO` | 10 base, runs at client priority | CPU 1 | same |
| `ai_advisor` (and 2+ chaos burn threads) | `SCHED_RR` | 10 | CPU 1 | same core as the loop, on purpose (FR7) |
| `gateway` | `SCHED_RR` | 12 | CPU 0 (`0x1`) | off the proof core |
| contrast run only: `control_loop` | `SCHED_RR` | 10 | CPU 1 | equal to the AI (FR8, AC4) |

- The VM needs at least 2 vCPUs. CPU 0 keeps the system and the gateway; CPU 1 holds the whole control path plus the AI. Putting the drivers on CPU 1 too makes the AC3 proof stronger: everything competes on one core, and the loop still wins.
- **Pinning must cover every thread.** `ThreadCtl(_NTO_TCTL_RUNMASK, ...)` pins only the calling thread; threads created later use the *inherit* mask. Each process therefore calls `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, ...)` first, before it creates any thread (resource manager pool threads and burn threads included). Otherwise a burn thread could run on CPU 0 and AC3 would pass for the wrong reason. The AC3 trace must show every HoldLine thread on CPU 1.
- **No background work at base priority on CPU 1.** A driver thread at priority 10 competes with the priority-10 AI burn. So the drivers do no periodic work of their own: `sensor_mgr` computes the simulated physics lazily from `CLOCK_MONOTONIC` inside each `io_read`, and `pump_mgr` evaluates expiry and the volume cap lazily (section 4, step 6). Any thread a driver must have (e.g. a QPLMS heartbeat) runs at priority 20, above the AI.
- **Contrast run (AC4): the burn threads must be `SCHED_FIFO` at the loop's priority.** Measured on the VM 2026-12-02 (docs/vm-notes.md, G2): 2 `SCHED_RR` 50 burners on CPU 1 next to the `SCHED_FIFO` 50 loop gave **0 misses** in 2001 ticks (max lateness 1.7 ms). The woken loop got the CPU ahead of the same-priority RR threads; the 4-ms-slice wait this bullet first assumed did not happen (cause not checked: inference). 2 `SCHED_FIFO` 50 burners gave **736 misses in 1000 ticks** (mean lateness 5.7 ms, max 16.3 ms). So the contrast keeps the loop's priority and policy and runs the AI burn as FIFO at that same priority: "equal priority" is literally true, and the only change is one option. The `SCHED_RR` 10 contrast row in the table above (loop moved down to the AI) is untested; Stage 6 tries it and keeps whichever matches FR8's wording with a real miss count.
- **Stage 6 result (2026-12-03, decision): the AC4 contrast moves the loop down to the AI's priority** (`control_loop -p 10`, still `SCHED_FIFO`; the AI burn is the unchanged AC3 burn, 2 x `SCHED_RR` 10). Measured: 3000 misses in 3424 ticks, max lateness 11.1 ms; the trace shows `ai/burn-1` and `ai/burn-2` holding CPU 1 while the loop is READY (section 12c). This matches FR8 literally ("the loop deliberately at the AI's priority"), keeps the burn identical between AC3 and AC4, and leaves the gateway (RR 12 on CPU 0) reachable during the run. The FIFO 50 burn (`burn_ai_fifo`) stays in the code as a second contrast but was not re-run in Stage 6. Why equal-priority RR burners delay a FIFO 10 loop here but did not delay the FIFO 50 G2 loop was not investigated.
- Every thread gets a name (`pthread_setname_np()`), so `tracelogger` shows `control_loop/tick`, `ai/burn-1` and so on (FR7).
- The priority for the contrast run comes from a command-line option (`--contrast`), so the same binary runs both cases.

## 3. Channels and message rules (goal 4)
- `control_loop` creates its channel with `_NTO_CHF_FIXED_PRIORITY`. Without this flag, a `MsgReceive()` of a message from the gateway (priority 12) would drop the loop thread to priority 12 while it handles the message. Then the AI could not preempt it, but every priority-11..49 thread could. With the flag, the thread stays at 50.
- The loop is single-threaded. One `MsgReceive()` loop takes:
  - the tick pulse (code `HL_PULSE_TICK`),
  - the shutdown pulse (code `HL_PULSE_SHUTDOWN`),
  - command messages from the gateway (type `HL_MSG_CMD`). It replies at once with the clamp result; it never blocks on the gateway.
- Only `gateway` may connect to the loop's channel (secpol `channel connect` rule, Stage 4). The AI never sends commands. Advisories go AI → `gateway` → dashboard → operator Confirm → `gateway` → loop.
- The AI publishes advisories through its own path `/dev/advisor`. The gateway opens it and reads it. So the AI only connects to `/dev/sensor` (FR5), and nothing connects from the AI to the gateway.
- **Only `control_loop` may connect to `/dev/pump`.** The secpol `channel connect` rules deny it to `gateway`, `ai_advisor` and `chaos`. Otherwise a gateway bug could write the pump and skip the clamp (goal 3). A denied connect fails with `EPERM`; the AC6 check accepts `EPERM` or `EACCES` and logs which one.

Connection map (secpol `channel connect`):

| From \ To | loop channel | `/dev/pump` | `/dev/sensor` | `/dev/advisor` | telemetry shm |
|---|---|---|---|---|---|
| `control_loop` | n/a | yes | yes | no | write |
| `gateway` | yes | **no** | no | yes | read |
| `ai_advisor` | no | **no** (AC6) | yes | n/a (owner) | no |
| `chaos` | no | **no** | no | no | no |

## 4. One tick, step by step
Period `T` = 10 ms (tune after gate G2). The timer is `timer_create(CLOCK_MONOTONIC)` with a `SIGEV_PULSE` sigevent at priority 50, armed as periodic with an absolute start time `t0`.

`t0` is the timer's first expiry. Tick `n` is expected at `e_n = t0 + n*T`.

On each tick pulse:
1. `wake = clock_gettime(CLOCK_MONOTONIC)`. The pulse is taken as tick `last_n + 1` (tick 0 first). `lateness = wake - e_(last_n+1)`; it may be negative (early wake) or larger than `T` (stall).
   - Lateness below `-T/2`: a queued duplicate pulse (QNX queues every timer pulse; they are not merged). **Skip the whole tick**: no driver I/O, no state machine step, no statistics. Running it would read the same sample back to back, which looks stale (false DEGRADED_SAFE), or, if the driver makes a fresh sample per read, gives 3 "good samples" in microseconds (premature recovery). In code: `hl_jitter_wake()` first, `continue` on `dup`, `hl_jitter_done()` after the work.
   - Lateness of `k*T` or more: `k` ticks were skipped; each counts as a missed deadline, and this wake is tick `last_n + 1 + k`.
   - Do not compute `n` as `(wake - t0) / T`: a wake 1 ns early would then look like a duplicate, and a 15 ms stall would report 5 ms.
2. `TraceEvent()` user event `HL_TE_TICK_START`.
3. Read one sample from `/dev/sensor` under a kernel timeout.
   - **`timer_timeout()` is one-shot:** it covers only the *next* blocking kernel call and is then cleared. So the loop computes one absolute deadline per IPC budget (`sensor_deadline = wake + 2 ms`) and arms `timer_timeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, ..., TIMER_ABSTIME)` again **immediately before each blocking call** (`open()`, `read()`). If `now ≥ deadline` before a call, the call is not made and the sample counts as bad.
   - **The timeout only frees the loop if the driver answers the unblock.** When the timeout fires while the loop is REPLY-blocked, the kernel sends the server a `_PULSE_CODE_UNBLOCK` pulse, and the loop stays blocked until the server replies. A single-threaded driver stuck inside its handler would therefore hold the loop forever. So both drivers (a) use a resource-manager **thread pool** (2+ threads), so another thread takes the unblock pulse and replies `ETIMEDOUT` through `iofunc_unblock_default`, and (b) keep every handler non-blocking and O(1) (no sleeps, no locks held across calls, no I/O).
4. The sample is good only if all are true: the call returned in time, the size is right, the sequence number grew, and the sample timestamp is at most `T` old.
   A killed `sensor_mgr` makes the call fail (`ESRCH` for a dead server, `EBADF` for a destroyed channel; sourced from the Antigravity review, confirm on the VM). After a failure, the loop closes the fd and tries to reopen `/dev/sensor` on the next ticks. The reopen and the read **share one 2 ms budget** per tick (the same absolute deadline, re-armed before each call). If the open uses it up, the tick counts as a bad sample.
5. Feed `{sensor_ok, sample, pump_ok, wake}` to the pure state machine (`qnx/common/state.c`). It returns the pump command: rate, `expire_ns` and `cap_nl`, plus any state change.
6. Write the command to `/dev/pump` (`devctl`) with its own absolute deadline (`wake + 4 ms`), re-armed just before the call. `devctl()` returns `EOK` (0) or an error number directly and does **not** set `errno`, so the check is `devctl(...) != EOK`. A failed write sets `pump_ok = false` for the next tick.
   `pump_mgr` must enforce the command itself:
   - **Expiry (watchdog):** `expire_ns` = tick time + 2T. If no new command arrives by then, the pump goes to 0. A stalled or dead loop therefore stops the pump within 2T, instead of running the last rate forever. The check is lazy (done on every `devctl` and every status read, from `CLOCK_MONOTONIC`), so it needs no timer thread that the AI burn could starve.
   - **Volume cap:** during a bolus, `cap_nl` = remaining bolus volume. The pump stops the bolus at that volume even if the next tick is late. Outside a bolus, `cap_nl` = -1 (no cap).
   - The state machine's dose accounting models this behaviour from the tick's wake time. The pump receives the command up to 2 ms later (after the sensor budget), so the model can run ahead of the pump by up to 2 ms of flow per command. The logged "delivered" volume is therefore an **upper bound** of what the pump delivers, which is the safe side for the AC2 overdose check. This holds for rate increases only: on a rate decrease the model is below the pump for that short time (section 12d, L1).
7. Update telemetry (section 7). `TraceEvent()` user event `HL_TE_TICK_END`.
8. `done = clock_gettime()`. **Deadline miss** if `done > e_n + D`, with `D` = `T/2` = 5 ms, or if the tick was skipped (step 1). Each miss emits `HL_TE_DEADLINE_MISS` and increments the counter.

The worst-case work per tick is the sensor budget (2 ms, open and read together) plus the pump write (until `wake + 4 ms`) plus pure compute. That is about 4 ms, less than `D` = 5 ms. A dead or hung driver cannot cause a missed deadline by itself (goal 1) **only if** the conditions above hold: the deadline is re-armed before every call, and the drivers have a thread pool that answers the unblock pulse. An earlier draft gave open and read 2 ms each (6 ms > D), and assumed one `timer_timeout()` covers several calls; both were wrong.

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

Commands (`hl_cmd.kind`): `SET_PROFILE` (value = drug library id), `START`, `SET_RATE`, `BOLUS`, `STOP`, `RESUME`. Every command carries a `source`: `OPERATOR`, `DASHBOARD` or `AI_CONFIRMED`. All sources pass the same clamp (goal 3). `AI_CONFIRMED` may only send `STOP`, or `SET_RATE` to a value not above the current basal rate (rule C11: the AI may only lower risk; tightened 2026-12-03, section 12d).

## 6. Units
All doses are integers, so there are no float or NaN cases:
- rate: µL/h (`int32_t`); 100 mL/h = 100000.
- volume: nL (`int64_t`) for delivered totals; bolus size in µL.
- time: ns (`int64_t`) from `CLOCK_MONOTONIC`.
- pressure: Pa (`int32_t`).

Delivered volume per tick = `rate_ulh * dt_ns / 3600000000` nL, i.e. `(µL/h × ns × 1000 nL/µL) / (3.6e12 ns/h)`. The remainder is carried to the next tick, so rounding never loses or invents volume.

## 7. Telemetry without blocking the loop
`control_loop` writes a snapshot to shared memory `/holdline_telemetry` with a **sequence lock** (a counter the writer makes odd while it writes and even when done, so a reader can tell a torn read and retry). The loop never waits for a reader.
- The counter is `_Atomic uint32_t seq` (with a `static_assert` that it is lock-free); the payload copy is fenced with `atomic_thread_fence(memory_order_release)` by the writer and `memory_order_acquire` by the reader. A plain `uint32_t` with fences is a data race in C17 and lets the compiler keep `seq` in a register.
- Setup order: `shm_open`, `ftruncate` to the full size, write `seq = 0` and a zero payload, and only then publish (e.g. a ready flag). A reader that maps the object before `ftruncate` would get `SIGBUS`.
- On start, `control_loop` resets `seq` to even, so a crash in the middle of a write (odd `seq`) does not block readers after a QPLMS restart.
- `gateway` reads at 20 Hz and tries at most 3 times per read when `seq` is odd or changed; then it reports "telemetry busy" for that cycle instead of spinning.
- Access: mode 0640 with a shared group for `control_loop` (owner, writes) and `gateway` (group, reads), plus the matching secpol rule for `/dev/shmem/holdline_telemetry` (exact syntax to check on the VM).

Telemetry holds: state, rate, delivered nL, last pressure, lateness and period histograms, miss count, last clamp, tick count, `last_sensor_ok`, `last_pump_ok`.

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
| C11 | `AI_CONFIRMED` source with anything but `STOP`, or with `SET_RATE` above the current basal rate | REJECTED |

A bolus runs at the profile's `bolus_rate_ulh` until its volume is delivered; the rate is never commanded from outside. On the last tick the rate is lowered so the bolus ends on time; the pump's volume cap is what guarantees no overshoot.

## 9. State machine
States: `IDLE`, `RUNNING`, `DEGRADED_SAFE`, `ALARM`.
Constants: `HL_RECOVER_GOOD` = 3 good samples in a row; `HL_DEGRADED_MAX` = 5 s; `HL_FLAP_MAX` = 3 entries into DEGRADED_SAFE per **sliding** `HL_FLAP_WINDOW` = 10 s (a ring of the last 3 entry times; a fixed window that resets every 10 s misses bursts across its edge); `HL_OCCLUSION_PA` = 80 kPa (synthetic).

| From | Event | To | Pump output and actions |
|---|---|---|---|
| IDLE | `START(rate)` passes clamp, sensor good, pump good | RUNNING | basal = clamped rate |
| IDLE | `START` with sensor or pump not good | IDLE | REJECTED |
| RUNNING | `SET_RATE` passes clamp | RUNNING | new basal |
| RUNNING | `BOLUS` passes clamp | RUNNING | bolus_rate until the bolus volume is delivered, then basal |
| RUNNING | sensor sample not good | DEGRADED_SAFE | cancel the bolus; hold basal, or 0 if `stop_on_fault`; raise alarm flag |
| RUNNING | sensor sample not good, and this is the 4th entry within the last 10 s | ALARM | 0 (a flapping sensor would otherwise never reach the 5 s timeout) |
| RUNNING / DEGRADED_SAFE | pump write failed | ALARM | cancel the bolus; write 0 on every tick (the first write that succeeds again shows the driver is back) |
| RUNNING / DEGRADED_SAFE | the tick comes later than the last command's `expire_ns` while that command flowed (rate > 0): the loop stalled and the pump stopped on its own watchdog. `stop_on_fault` drug: always. Other drugs: only if the tick gap is above `HL_STALL_LATCH_NS` (100 ms) | ALARM (`STALL`, 0x40) | cancel the bolus; 0 until an operator `RESUME` (as D2; section 12d, H1). Every such stall, latched or not, adds 1 to `stall_count` (telemetry `stalls`) |
| RUNNING / DEGRADED_SAFE | the same stall with a gap of 100 ms or less, drug **not** `stop_on_fault` | unchanged | counted in `stall_count`; the loop sends the command again, so the pump restarts after its short watchdog stop |
| RUNNING / DEGRADED_SAFE | pressure ≥ `HL_OCCLUSION_PA` | ALARM | 0 |
| DEGRADED_SAFE | `HL_RECOVER_GOOD` good samples in a row and pump good, drug **not** `stop_on_fault` | RUNNING | basal (the bolus stays cancelled) |
| DEGRADED_SAFE | `HL_RECOVER_GOOD` good samples in a row, `stop_on_fault` drug | DEGRADED_SAFE | 0; waits for an operator `RESUME` (decision D2: a stopped potent drug never restarts by itself) |
| DEGRADED_SAFE | `RESUME` (operator or dashboard), `stop_on_fault` drug, `HL_RECOVER_GOOD` good samples, pump good | RUNNING | basal |
| DEGRADED_SAFE | longer than `HL_DEGRADED_MAX` without recovery or `RESUME` | ALARM | 0 |
| ALARM | `RESUME`, sensor good, pump good, pressure below limit | RUNNING | basal |
| ALARM | `RESUME` otherwise | ALARM | REJECTED |
| any | `STOP` | IDLE | 0, bolus cancelled |
| IDLE | sensor or pump not good | IDLE | 0; readiness shows in telemetry (`last_sensor_ok`, `last_pump_ok`); `START` is refused until both are good |

Rules:
- `SET_RATE` and `BOLUS` are refused outside RUNNING. `SET_PROFILE` is refused outside IDLE (C8). `RESUME` is refused for `AI_CONFIRMED` (C11).
- The bolus lockout (C10) survives `STOP`, `SET_PROFILE` and `START`: reloading a profile does not reset it. The loaded profile's `bolus_lockout_s` applies.
- Volume from an old bolus command that is still flowing counts toward that old bolus, never toward a new one (each command carries a bolus generation number).
- The AC2 demo uses SYN-A (hold rate, recovers by itself); SYN-B (`stop_on_fault`) shows the RESUME path.
- Every state change emits `HL_TE_STATE` and a log line.
- A tick time earlier than the last one (should never happen with `CLOCK_MONOTONIC`) is clamped to the last time and sets the `CLOCK` alarm bit, so no volume is counted twice.
- A QPLMS component in `FAULT` (max tries reached) shows up here as a driver that never returns: DEGRADED_SAFE, then ALARM after 5 s. The gateway adds the QPLMS status to the dashboard if QPLMS exposes it (**verify on VM**, Stage 4).

AC2 check: the sensor is killed at time `k`. The next tick is due at most `T` later and wakes `L` late (wake lateness). It sees a failed read and enters DEGRADED_SAFE in that same tick, so the delay is ≤ `T + L` plus that tick's work. A kill just after a good read is the worst case. Measured in this VM: max 9.86 ms in 10 kills, and quiet-host `L` up to 2.39 ms, so a single kill can show slightly more than 10 ms (inference). AC2 states this bound. A bolus in progress stops at that tick. Over any run, the delivered volume is at most `max_rate × (basal time) + Σ accepted bolus volumes`, even with loop stalls (pump expiry and volume cap). The unit tests check this bound on every tick of 200 random runs with faults and stalls.

## 10. Jitter statistics (FR7, AC3)
Per tick the loop records:
- `lateness = wake - e_(last_n+1)` (ns, signed; section 4),
- `period = wake_n - wake_(n-1)`.

`qnx/common/jitter.c` keeps count, min, max and mean (integer running sum) for both, a lateness histogram with 25 µs bins up to 1 ms plus an overflow bin, a period histogram with 25 µs bins over `T ± 500 µs` plus underflow and overflow bins, and the miss count. All of it is fixed-size arrays, with no allocation in the loop.

## 11. Code split
- `qnx/common/` is pure C17 with no QNX headers: `clamp.c`, `druglib.c`, `state.c` (including the dose accounting), `jitter.c`, `proto.h`. Host gcc builds it and runs the unit tests (AC9). `qcc` builds the same files for the target.
- QNX-only code (channels, timers, `ThreadCtl`, `TraceEvent`, resource managers) stays in the process folders and calls `qnx/common`.

## 12a. Stage 3 results that change this design (2026-12-02, numbers in `docs/vm-notes.md`)
- Section 4, step 3: `iofunc_unblock_default` did **not** free a client whose `timer_timeout()` fired, even with a second pool thread. Both drivers use `hl_io_unblock` (`MsgError(rcvid, ETIMEDOUT)`) instead. A timed-out call returned after 3.7–4.3 ms for a 2 ms budget, so the "about 4 ms worst case" estimate is optimistic by about 2 ms per timed-out call.
- Section 4, step 1: after a VM stall the kernel's periodic timer kept a 5–8 ms phase shift for hundreds of ticks. `control_loop` re-arms the timer on the absolute grid when a wake is 4 ms late or more.
- Section 4, step 4: the "sequence grew" check is per connection (a restarted driver counts from 1 again).
- Section 2: `control_loop -i` runs a `SCHED_FIFO` 1 spinner so an idle vCPU does not halt (fewer wake stalls; the AI burn does this in AC3).
- Review round 1: `hl_io_unblock` checks `MsgInfo` for `_NTO_MI_UNBLOCK_REQ` before `MsgError(rcvid, -1)` (measured: the client sees `ETIMEDOUT`); `sensor_mgr` replies by `MsgReply` + `_RESMGR_NOREPLY`. The pump carries its division remainder across SETs (section 6). The re-arm uses a new timer with a new pulse epoch, and the loop drops pulses of an old epoch.
- **Open risk: `open()` is two hops.** `timer_timeout` covers only the next blocking call, so the second send of `open()` (to the driver) has no timeout. A driver that hangs in its open handler blocks the loop. Accepted for now; options for Stage 4: open in a helper thread and hand the fd over, or keep fds open and only re-open after a failure.
- A hung (not dead) driver process blocks the loop for as long as it hangs; the pump's expiry still stops the pump. Open for Stage 4.

## 12b. Stage 4 decisions (2026-12-02, numbers in `docs/vm-notes.md`)
Each decision has its reason. The user was away, so these were made without asking and are open to change.
1. **The policy is enforced in `--secpol=secure`, built from a generated base.** `develop` and `open` never deny (measured), so AC6 needs `secure`. A hand-written complete system policy is not realistic; so `system/secpol.txt` is what secpolgenerate observed for the whole system, with the HoldLine types replaced by hand-written least-privilege rules and the rules that tests added by trying forbidden things removed. Reason: lockout risk is low (the same sshd/PAM rules were observed) and the result is checked by the proofs. Weak point: the shell type `user_root_t` keeps `channel_connect` to the sensor and pump for the diagnostic tools (see `vm-notes.md`).
2. **QPLMS starts every process through `stype`.** `plms_t` gets `settypeid` for the six types. Reason: the QPLMS-started process is the one that dies and restarts, so it must come back with the same type; `on -T` in `post_start.custom` would only type QPLMS itself.
3. **`max_tries = 100000`, `wait_time = 0`.** The count has no reset (G3, confirmed). 100000 restarts at one per 4 s outlast any demo.
4. **`-o logfile` in every process.** `stdout` in `plms.conf` does not load (measured), and a process started by QPLMS has no terminal.
5. **Heartbeats stay off (`-H`).** The code is there (`hl_rm.h`, priority 20 thread) but a QPLMS watchdog task was not set up, and restart on exit already meets AC2. Open: prove `fsp_plms_WatchdogHeartbeat` with a `watchdog` task, or drop the code.
6. **`ai_advisor` is a snapshot server, not a stream.** `/dev/advisor` returns the newest advisory on every read; the gateway polls it at 5 Hz and sends only changes. Reason: O(1) non-blocking handlers (section 4), no queue the AI could fill, and a restarted advisor needs no resync. The rule: 5 samples at 5 Hz (1 s), pressure at least 40 kPa and slope at least 3 kPa/s; it clears below 1 kPa/s or 30 kPa. A Confirm sends `STOP` (rule C11 allows it). The loop's own alarm at 80 kPa is independent of the AI (measured: without a Confirm the state stays `RUNNING` until 80 kPa).
7. **Chaos is split by who may do what.** The `chaos` process (type `chaos_t`, only `-DHOLDLINE_CHAOS`) does what needs a connection to the sensor: the pid for `SIGKILL`, and the pressure ramp (`HL_DCMD_SENSOR_INJECT`, a devctl on `/dev/sensor`). The AI burn and the AI pump attempt are devctls on `/dev/advisor` (`HL_DCMD_ADV_CTL`); the unsafe bolus is an ordinary command from the gateway. Reason: no new channel in the connection map except gateway to chaos and chaos to sensor. Limit: secpol cannot tell one devctl of `/dev/sensor` from another, so the handlers also check the caller's executable (item 12).
8. **AC6 has three triggers:** `ai_advisor -W` (at start, retries while the pump path does not exist yet, because QPLMS starts everything at once and `ENOENT` proves nothing), the chaos action `ai_pump_write` (from the dashboard), and `ai_advisor -X` (one attempt, then exit; same binary under two types).
9. **Gateway.** One thread, `select()` (since 12d a second thread reads `/dev/advisor`), line-based JSON on TCP 9750 (`docs/protocol.md`). It keeps no infusion state (AC8). A client that does not read is dropped. A request to the loop has a 500 ms timeout. `ai_confirmed` cannot be claimed by a client. Telemetry is the seqlock read with 3 tries, else `busy`.
10. **`control_loop -o`, `LOG_N` 4096, no signed shift in `LOG_CMD`, CPU bound < 32** (review findings 9 and 10 of Stage 3). Finding 11 (`--contrast` option name, `-T` default) is not changed.
11. **Not changed, still open:** a hung (not dead) driver blocks the loop (12a); `open()` has two hops; the first tick after a boot can miss while the system starts (7 misses in the first 2.4 s, vm-notes); heartbeats (item 5); `AC3` and `AC4` proof runs are Stage 6 (done, section 12c).

12. **Review of the Stage 4 diff (Opus, 417bf1c..878e6d7), 8 findings fixed 2026-12-02.**
    - *Chaos only with the flag (finding 1).* The burn / TRY_PUMP devctls of `ai_advisor`, the occlusion ramp of `sensor_mgr`, the `-B`/`-F` options and the gateway's chaos actions exist only with `-DHOLDLINE_CHAOS`. `make -C qnx CHAOS=0 OUT=../build/qnx/nochaos` builds without them (no `chaos` binary; `strings` finds no "burn" in `ai_advisor`). Measured: both devctls of a CHAOS=0 build return 25 (`ENOTTY`, "inappropriate ioctl": the default devctl handler's answer for an unknown command; not `ENOSYS` as I first expected). In a chaos build each handler also checks the caller's executable (`/proc/<pid>/exefile`, `hl_caller_is` in `hl_qnx.h`, fails closed): `ai_advisor` answers only `gateway` and `chaos`, `sensor_mgr` only `chaos`, `chaos` only `gateway`; the shell gets `EPERM` (measured). `CHAOS=0 sh system/mkqnximage/install.sh` produces snippets and a `plms.conf` without the chaos component. An image built that way was not booted (only the generated files and the binaries were checked).
    - *Burn start (finding 2), confirmed on the VM.* Before the fix `burn_ai_fifo` froze the gateway (only the first of 2 burners started, no reply), and `ai_advisor` and the loop stayed starved: `kill -9` did not remove the process, ticks stopped, and the VM needed a hard reset. The fix: the handler creates a parked starter thread (errno on failure; `EBUSY` for a second burn), replies, and only then releases it; the starter (priority burner + 5) creates all burners together and joins them. FIFO 50 burners stop by themselves (default 30 s, max 30 s since 12d; it was 300 s) because nothing can reach `ai_advisor` while they run. Measured: 2 of 2 FIFO 50 threads, reply sent, burn off after 8 s, 1601 misses in the loop during a 8 s burn (the AC4 effect). Open: during a FIFO 50 burn the gateway's TCP traffic stalled until the burn ended (inference: the network stack's threads on CPU 1 are starved); the dashboard may show a gap during the AC4 run, so the AC4 numbers come from the loop's counters and the trace after the run.
    - *Stale telemetry (finding 3).* The shm keeps its last snapshot when `control_loop` dies, so the gateway marks `stale:true` when `tick` has not advanced for 3 telemetry periods (150 ms); `control_loop` clears `ready` on a clean exit (then `busy:true`). Measured: SIGSTOP gave `stale:true` after about 0.3 s and `false` again after SIGCONT; with QPLMS stopped, SIGKILL gave `stale:true` and it stayed. With QPLMS running a SIGKILL restart takes milliseconds and no stale line was seen.
    - *Advisory ids (finding 4).* The advisory carries `epoch_ns` (start time of that `ai_advisor`); the gateway keys on (epoch, id), forgets what it sent when the advisor fd is reopened, and a Confirm may carry `epoch`. Measured: after `kill -9` of `ai_advisor` the next advisory was `epoch` 239772249300, `id` 1, `confirmed:false` (the old one was 218550639557, id 1), and a Confirm with the old epoch was refused.
    - *Gateway input (findings 5 and 6).* Keys are matched only in key position; a missing, non-numeric, negative or out-of-range `value` is an error (never 0); the request id may use only `A-Za-z0-9_-`; the listen socket is non-blocking. Measured with 8 malformed lines (`docs/traces/stage4_gateway_bad_requests.txt`).
    - *Policy (finding 7).* `user_root_t` (the ssh shell) keeps `channel_connect` to `ctl_t` as well as to the sensor and pump: the proof scripts use `hl_ctl` from the shell. A shell can therefore send any command source to the loop, `AI_CONFIRMED` included; rule C11 still limits that source to `STOP`/`SET_RATE`, and the clamp applies to all. A release policy would drop all three rules (decision 1 above). Documented instead of removed because removing breaks `hl_ctl`, `g3_restart_time` and every proof script.
    - *Hooks (finding 8).* `chaos` is now a thread pool with `hl_io_unblock`, and every call to the sensor has a 2 s `timer_timeout`; `burn_prepare` returns an errno (`EINVAL`, `EBUSY`, `pthread_create`'s); `ai_advisor` prints after it releases `g_mu`.

## 12c. Stage 6 decisions (2026-12-03, numbers in `docs/vm-notes.md` "Stage 6")
1. **AC4 = loop at the AI's priority** (section 2, last bullet). `scripts/vm-proof-stage6.sh contrast on` restarts QPLMS with `control_loop -p 10`; `off` restores 50.
2. **`control_loop -T` is on in `plms.conf`.** The tick markers are the per-tick evidence in the traces (TICK_START carries the wake lateness). Not measured separately: the cost of the `TraceEvent()` calls while no trace runs.
3. **New secpol type `trace_t`** (`system/secpol.txt`): only `on -T trace_t tracelogger` may trace (`trace`, `priority`, file write). The shell type got only `settypeid:trace_t`, not `trace` itself. Reason: the secure image refused `tracelogger` (`tracelog_start: Operation not permitted`), and the image policy is immutable (`secpolpush`: "Operation not permitted"), so the image was rebuilt. Whether `priority` is needed was not tested. A kernel trace sees every process's scheduling, so a release policy would drop `trace_t` together with the other shell rules (12b item 1).
4. **Trace settings:** linear mode, `-s 34 -n 0 -k 32 -b 256 -F 1 -F 2` (kernel-call and interrupt classes off), started 2 s before the 30 s burn. About 3.3–3.6 MB per run, so the raw `.kev` files stay in `build/s6/` (not committed); `docs/traces/` keeps the decoded summaries and excerpts.
5. **Priority inheritance (open point in section 12):** in every AC3 trace the `sensor/pool` thread (base priority 10, the burners' priority) ran within about 50 us of the loop's request while the burners were READY (excerpt in `docs/traces/stage6_trace_excerpts.txt`). That fits the server running at the client's priority 50 (inference; the trace does not print priorities). The "busy server" case stays untested.

## 12d. Pre-ship review fixes and known limits (2026-12-03, numbers in `docs/vm-notes.md` "Pre-ship fixes")
Reviews: `.handoff/2026-12-03-preship-opus-review.txt` (H, M, L ids) and `.handoff/2026-12-03-preship-codex-review.txt`.

**Fixed:**
- **H1, loop stall.** A tick that comes later than the last command's `expire_ns` while that command flowed means the pump stopped on its own watchdog. The state machine now enters ALARM with `HL_ALARM_STALL` (0x40) for a `stop_on_fault` drug at once, and for any other drug when the tick gap is above `HL_STALL_LATCH_NS` = 100 ms; only an operator `RESUME` leaves it (section 9). Every stall past the expiry, latched or not, is counted (`stall_count`, telemetry `stalls`, `hl_ctl status` `stalls=`). Before, the next tick sent basal again with no alarm and no count, also for `stop_on_fault` drugs. `pump_mgr` now also reports `EXPIRED`/`CAPPED` in the reply of the next SET before it clears them. `control_loop` does not read these flags yet: the state machine finds the stall from its own times.
- **M1, AI may only lower risk.** C11: `AI_CONFIRMED` `SET_RATE` above the current basal rate is refused (`why` 11). The gateway forwards a Confirm only for a `stop` recommendation. The old unit test asserted an AI raise (clamped to max); it now asserts the refusal.
- **M3, burn length.** A burn requested through the gateway runs at most 30 s: `ai_advisor` refuses more, the gateway cuts `seconds` to 30, and both `burn_ai` and `burn_ai_fifo` default to 30 s when `seconds` is missing (`burn_ai` used to run until `burn_ai_off`). The `-B` start option of `ai_advisor` (a shell test option) still burns until stopped.
- **M4, operator commands vs. the advisor.** A second gateway thread (`gateway/adv`) reads `/dev/advisor`; the `select()` loop never touches it.
- **L2, pump command lifetime.** `pump_mgr` refuses a SET whose `expire_ns` is later than now + 100 ms (`EINVAL`), so `control_loop` now refuses `-t` above 50 ms.
- **H2, code part.** Before it connects, the gateway checks that `ctl_pid` from the shm is the `control_loop` executable (`hl_caller_is`); else it answers `EPERM` and logs the refusal.
- **Codex Low, request lines.** A line must be exactly one complete flat JSON object (`hl_json_line_ok`, `qnx/common/json.c`, host-tested), with no NUL byte in it; else `error` "bad json". Not checked: `\u` hex digits, leading zeros, duplicate keys (the gateway uses the first). A tab between tokens is refused, although JSON allows it; no client sends one.

**Known limits (not fixed before ship):**
- **H1 rule, decided 2026-12-03 by the owner ("100 ms for basal").** The first rule latched ALARM `STALL` for any wake more than T (10 ms) late, for every drug. It tripped once in four timing runs on a 23.5 ms VM wake stall (`vm-notes.md` "Pre-ship fixes", AC3 run b). The decision: a single VM wake delay must not stop a basal infusion during the demo, and stop-on-fault drugs stay strict. So a drug that is not `stop_on_fault` latches only for a tick gap above 100 ms. A shorter stall still stops the pump (its own watchdog at 2T); the loop then restarts it and counts the stall. This allows up to 100 ms of pump stop with no alarm for those drugs; the `stalls` counter keeps it visible. A `stop_on_fault` drug latches on any stall past the expiry. The pump's watchdog stops flow in every case.
- **H1 rest: a short stop can restart without an alarm.** By the rule above, up to 100 ms for drugs that are not `stop_on_fault` (counted). For every drug also this timing edge: `pump_mgr` expires at `now >= expire_ns`, judged when the SET lands (up to the 4 ms pump budget after the wake). The state machine judges on the wake time with `>`. A wake just before the expiry whose SET lands just after it restarts the pump after a stop of at most about 4 ms, with no alarm.
- **H2, rest: the HoldLine processes run as uid 0 (measured).** Under `ai_t`, a probe opened `/holdline_telemetry` `O_RDWR`, mapped it writable, and `kill(ctl_pid, 0)` and `kill(ctl_pid, SIGSTOP)` succeeded (`h2_probe`). So a compromised `ai_advisor` could forge the telemetry the dashboard shows, or stop the loop. The gateway check above blocks the worst path: redirecting operator commands to the AI. A SIGSTOP of the loop now fails safe: the pump stops at its expiry (2T) and the loop raises ALARM `STALL` when it runs again (H1). That is still a denial of therapy. Fix for a release: a non-root uid/gid per type, so the shm (mode 0640, owner root) and signals are closed to the AI. Not simple here: under the secure policy `on -u 1001:1001` is refused even for the shell type ("Operation not permitted"). The fix needs a `setuid` ability for `plms_t` in secpol (an image rebuild), log file ownership, and checks of the `/dev` node modes and `/proc/<pid>/exefile` reads as non-root.
- **M2, AI priority.** The policy does not cap the scheduling priority of `ai_t`. Measured: `ai_t` sets FIFO 55 (burn starter) and FIFO 50 (`burn_ai_fifo`, AC4). The highest value it can set was not measured. Fix for a release: a ranged `priority` ability, or `procnto -P` with non-root uids.
- **L1, `delivered_nl` is not an upper bound on rate decreases.** The model switches to the new rate at the tick's wake. The pump keeps the old, higher rate until the devctl lands (within the 2 ms sensor budget). After a failed write it keeps it until the old expiry (2T); then the loop is in ALARM `PUMP`. The under-count is at most (old rate - new rate) x 2T per decrease. AC2's volume checks also compare `pump_delivered_nl`, the pump's own count.
- **L3, pulses from any connector.** `control_loop` accepts pulses from any process that may connect to its channel (`gateway_t` and the shell type, per the policy). A forged `HL_PULSE_SHUTDOWN` stops the loop (QPLMS then restarts it in `IDLE`: inference, not tested); a forged tick pulse runs an early tick. Fix for a release: a private channel for the timer, or a check that the pulse comes from the kernel. Not changed before ship: the tick path is the AC3-proven core.
- **L4, gateway slots.** 4 client slots and no idle timeout: 4 idle TCP clients lock the dashboard out. Availability only; no effect on the infusion (AC8).
- **M3, rest.** TCP 9750 listens on all interfaces and has no authentication. VMware NAT keeps it on this laptop (inference). A release would bind it to one interface and add authentication; ship the `CHAOS=0` build for anything but the demo.
- **M4, rest.** The chaos actions that talk to `ai_advisor` (`burn_ai*`, `ai_pump_write`) still run in the main gateway thread and wait for the advisor. Only a `-DHOLDLINE_CHAOS` build has them.
- **Stale advisory after the advisor dies or stops (Antigravity finding 2).** The gateway keeps the last advisory when reads of `/dev/advisor` fail: a new client is not sent it, and it stays confirmable (a Confirm can only send `STOP`).
- **Check-to-connect race in the H2 exe check (finding 3).** Between `hl_caller_is(ctl_pid)` and `ConnectAttach` the pid could exit and be reused; no post-attach check (`ConnectServerInfo`) is done.
- **Burn semaphore and CPU bounds (full-project review, not fixed to keep the measured binaries).** `ai_advisor` calls `sem_init` on `g_burn_go` for every burn and never `sem_destroy` (undefined behaviour after repeated burns; no fault seen in the demo runs). `sensor_mgr` and `pump_mgr` do not check `-c` >= 32 before `1u << cpu` (the other processes do); `plms.conf` passes only 0 or 1.
- **Malformed `epoch` (finding 5).** A non-integer or out-of-range `epoch` in `confirm`/`dismiss` counts as absent, so only the advisory id is compared.

## 12. Open points to check on the VM (Stage 1 and 3)
Stage 3 status of each point is in `docs/vm-notes.md` ("rt-design.md section 12 checks"): priority ceiling 63, `timer_timeout` through a pool driver, errno after a kill, pulse queueing and runmask inheritance are measured; priority inheritance at a busy server and the lateness floor stay open.
Antigravity's review (2026-12-01) cited QNX 8.0 docs for most of these; they are **sourced, not yet run**.
- Default unprivileged priority ceiling 63 (`procnto -P`).
- `timer_timeout()` with `TIMER_ABSTIME`, re-armed per call, on `open()`, `read()` and `devctl()` to a resource manager; the unblock path through a thread-pool driver (`iofunc_unblock_default` replying `ETIMEDOUT`).
- Errno after the server is killed (`ESRCH` / `EBADF`), and how long `open()` fails during a QPLMS restart.
- Priority inheritance at a busy `sensor_mgr` (the review says the kernel boosts a busy server when a higher-priority client sends). Measure it in the AC3 run.
- That timer pulses queue (not merge) after a stall, and that skipping dup ticks behaves as designed.
- `_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT` covers pool and burn threads (check CPU residency in the trace).
- ~~`SCHED_RR` slice of 4 ms, and that 2 burn threads make the AC4 contrast miss.~~ Done 2026-12-02: RR burners at equal priority did NOT cause misses; FIFO burners did (section 2).
- ~~Whether `tracelogger` shows thread names.~~ Done 2026-12-02 (G4): yes, but only for threads that exist when tracing starts (the state dump at `_NTO_TRACE_START`). Start the whole system before `tracelogger` in every proof run.
- Lateness floor of 0.2–1 ms on every tick even with `TIMER_PRECISE` (G2). Probably the 1 ms clock period (inference); read `ClockPeriod()` in Stage 3. Worst case seen 2.3 ms < `D`.
- ~~The secpol denial errno for `/dev/pump` and the rule syntax for the telemetry shared memory.~~ Done 2026-12-02 (Stage 4): `EPERM`; the shared memory needs no secpol rule (section 12b, `vm-notes.md`).
- ~~Whether VMware on top of Hyper-V keeps lateness under `D`.~~ Done 2026-12-02 (G2): yes at T = 10 ms, 0 misses idle and under load, max lateness 2.3 ms. Keep T = 10 ms.
