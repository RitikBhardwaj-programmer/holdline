# Build a Self-Healing Real-Time Controller on QNX 8.0

HoldLine is a simulated infusion-pump controller on QNX SDP 8.0 (`x86_64` VM). In this codelab, you walk through the codebase to learn how QNX microkernel primitives protect a real-time control loop from driver crashes, CPU contention, and unsafe commands.

> [!IMPORTANT]
> **Simulation only, not a medical device.** HoldLine uses synthetic drug profiles (`SYN-A`, `SYN-B`, `SYN-C`) and simulated drivers with no physical pump hardware. Every timing result in this tutorial is **measured in a QNX 8.0 VM**, never a hard real-time guarantee.

## What You Build and What You Learn

By following the steps below, you learn how HoldLine combines seven QNX and systems-engineering techniques:

1. **Pure C17 safety core (`qnx/common`)**: Isolate dose math, clamping, state transitions, and jitter histograms from OS calls so you can run over 10 million host unit checks before touching a VM.
2. **Thread-pool resource managers (`sensor_mgr`, `pump_mgr`)**: Serve `/dev/sensor` and `/dev/pump` with lazy, non-blocking handlers, a custom unblock handler (`hl_io_unblock`), and a pump command watchdog (`expire_ns` + `cap_nl`).
3. **Deterministic real-time loop (`control_loop`)**: Run a 10 ms `TIMER_PRECISE` loop at `SCHED_FIFO` 50 pinned to CPU 1, bound IPC calls with one-shot `timer_timeout()`, re-arm onto the absolute tick grid after stalls, publish lock-free seqlock telemetry in shared memory, and fail safe on stalls.
4. **Least-privilege isolation (`secpol`)**: Enforce connection boundaries in `system/secpol.txt` so `ai_advisor` (`ai_t`) gets `EPERM` when it tries to open `/dev/pump`, and inspect a real privilege boundary that remains open (`uid 0`).
5. **Process supervision (`QPLMS`)**: Boot six isolated components with `system/plms.conf` and restart a killed driver in single-digit milliseconds so the loop enters `DEGRADED_SAFE` and recovers cleanly.
6. **Kernel-trace timing proof (`tracelogger`)**: Saturate CPU 1 with AI burn threads, prove 0 missed deadlines at priority 50 (`AC3`), contrast that against priority 10 (`AC4`), and decode trace JSON files in `docs/traces/`.
7. **Human-gated AI (`ai_advisor`, `gateway`)**: Surface occlusion trends as advisories that never execute without an operator `confirm` and can only lower risk.

### Prerequisites

- **QNX SDP 8.0** (tested with QSC 2.0.4; target reports `QNX holdline 8.0.0 2026/10/30`), including `qcc`, `secpolcompile`, `mkqnximage`, `tracelogger`, and host `traceprinter`.
- **An `x86_64` VM with 2 vCPUs and 2 GB RAM** running `procnto-smp-instr` (required for `tracelogger`). Tested on VMware Workstation Pro on Windows 11 with AC power and minimum processor state set to 100% (`docs/vm-notes.md`).
- **Host build and inspection tools**: A C17 compiler (`gcc` or `clang`; MSYS2 `gcc` in Git Bash on Windows) for unit tests, Python 3 (`py -3`) for trace and gateway scripts, and Node 24 if you run the optional bedside dashboard.

For full environment setup, VM image build instructions, and dashboard launch commands, see [README.md](../README.md).

---

## Architecture: Six Isolated Processes

HoldLine splits its controller across six processes instead of one monolithic binary. QPLMS (`plms_t`) starts every process from [system/plms.conf](../system/plms.conf) with its own `secpol` security type (`stype`), and [system/secpol.txt](../system/secpol.txt) restricts which channels each type can connect to.

```mermaid
flowchart LR
    PLMS["QPLMS (plms_t)"] -->|"starts & restarts"| SENS
    PLMS -->|"starts & restarts"| PUMP
    PLMS -->|"starts & restarts"| CTL
    PLMS -->|"starts & restarts"| AI
    PLMS -->|"starts & restarts"| GW
    PLMS -->|"starts & restarts"| CHAOS

    subgraph CPU1["CPU 1 (Real-Time Proof Core)"]
        SENS["sensor_mgr (sensor_t, FIFO 10, /dev/sensor)"]
        PUMP["pump_mgr (pump_t, FIFO 10, /dev/pump)"]
        CTL["control_loop (ctl_t, FIFO 50)"]
        AI["ai_advisor (ai_t, RR 10, /dev/advisor)"]
    end

    subgraph CPU0["CPU 0 (Gateway & Fault Injection)"]
        GW["gateway (gateway_t, RR 12, TCP 9750)"]
        CHAOS["chaos (chaos_t, /dev/chaos)"]
    end

    CTL -->|"read (2 ms budget)"| SENS
    CTL -->|"devctl (4 ms budget)"| PUMP
    CTL -->|"seqlock shm (/holdline_telemetry)"| GW
    AI -->|"read (5 Hz)"| SENS
    AI -.->|"open O_WRONLY blocked: EPERM (AC6)"| PUMP
    GW -->|"read (/dev/advisor)"| AI
    GW -->|"HL_MSG_CMD (fixed-prio channel)"| CTL
    GW -->|"devctl (/dev/chaos)"| CHAOS
    CHAOS -->|"SIGKILL / inject ramp"| SENS
```

| Process | `secpol` type | Policy & Priority | CPU | Path / Role | Source |
|---|---|---|---|---|---|
| `control_loop` | `ctl_t` | `SCHED_FIFO` 50 (`-p 10` for contrast) | 1 | 10 ms loop, state machine, clamp, shm writer | [qnx/control_loop/control_loop.c](../qnx/control_loop/control_loop.c) |
| `sensor_mgr` | `sensor_t` | `SCHED_FIFO` 10 base (boosts to client) | 1 | `/dev/sensor` pressure/flow simulation | [qnx/sensor_mgr/sensor_mgr.c](../qnx/sensor_mgr/sensor_mgr.c) |
| `pump_mgr` | `pump_t` | `SCHED_FIFO` 10 base (boosts to client) | 1 | `/dev/pump` rate, expiry watchdog, volume cap | [qnx/pump_mgr/pump_mgr.c](../qnx/pump_mgr/pump_mgr.c) |
| `ai_advisor` | `ai_t` | `SCHED_RR` 10 | 1 | `/dev/advisor` trend detector (plus chaos burn) | [qnx/ai_advisor/ai_advisor.c](../qnx/ai_advisor/ai_advisor.c) |
| `gateway` | `gateway_t` | `SCHED_RR` 12 | 0 | TCP 9750 JSON-line bridge; stateless | [qnx/gateway/gateway.c](../qnx/gateway/gateway.c) |
| `chaos` | `chaos_t` | Default (`cpu 0`) | 0 | `/dev/chaos` test hooks (`-DHOLDLINE_CHAOS` only) | [qnx/chaos/chaos.c](../qnx/chaos/chaos.c) |

Design rationale and connection rules live in [docs/rt-design.md](rt-design.md) (§2–3).

---

## Step 1: Pure Safety Core on the Host (`qnx/common`)

### Why

You want to test dose limits, rounding remainders, fault recovery, and jitter math millions of times on your host without booting a target VM or risking floating-point rounding bugs. Keeping [qnx/common/](../qnx/common) free of QNX headers lets `gcc` on the host and `qcc` for QNX compile the exact same C17 files.

### Key Code

Every dose unit is an integer (`int32_t` rate in µL/h, `int64_t` volume in nL, `int64_t` time in ns, `int32_t` pressure in Pa) defined in [qnx/common/proto.h](../qnx/common/proto.h#L10-L15). Three synthetic drug profiles live in QNX code—never in the UI—in [qnx/common/druglib.c:6-11](../qnx/common/druglib.c#L6-L11):

```c
static const hl_profile k_lib[] = {
    /* id name        min     max     bolus   maxbol lockout stop */
    { 1, "SYN-A basal",  1000, 100000, 500000,  5000,  60, false },
    { 2, "SYN-B potent",  500,  20000, 100000,  1000, 300, true  },
    { 3, "SYN-C fluid",  10000, 250000, 999000, 20000, 600, false },
};
```

Every rate request passes `hl_clamp_rate()` in [qnx/common/clamp.c:34-49](../qnx/common/clamp.c#L34-L49). Rates at or below zero or below `min_rate_ulh` are rejected (raising a low value could mask a unit mistake); rates above `max_rate_ulh` are clamped and logged:

```c
hl_result hl_clamp_rate(const hl_profile *p, int32_t rate_ulh)
{
    if (!hl_profile_valid(p)) {
        return result(HL_RES_REJECTED, HL_WHY_NO_PROFILE, rate_ulh, 0);
    }
    if (rate_ulh <= 0) {                                   /* C1 */
        return result(HL_RES_REJECTED, HL_WHY_NONPOSITIVE, rate_ulh, 0);
    }
    if (rate_ulh < p->min_rate_ulh) {                      /* C2 */
        return result(HL_RES_REJECTED, HL_WHY_BELOW_MIN, rate_ulh, 0);
    }
    if (rate_ulh > p->max_rate_ulh) {                      /* C4 */
        return result(HL_RES_CLAMPED, HL_WHY_ABOVE_MAX, rate_ulh, p->max_rate_ulh);
    }
    return result(HL_RES_ACCEPTED, HL_WHY_NONE, rate_ulh, rate_ulh); /* C3 */
}
```

The pure state machine ([qnx/common/state.c](../qnx/common/state.c)) and jitter tracker ([qnx/common/jitter.c](../qnx/common/jitter.c)) also live here and use fixed-size structs with zero heap allocation.

### What to Run

Run the host test suite defined in [scripts/test-host.sh](../scripts/test-host.sh) (uses `gcc` or `CC`, `-std=c17 -Wall -Wextra -Werror`):

```sh
sh scripts/test-host.sh
```

On Linux or WSL with UBSan support, you can also enable UndefinedBehaviorSanitizer ([scripts/test-host.sh:8-12](../scripts/test-host.sh#L8-L12)):

```sh
SAN=1 sh scripts/test-host.sh
```

### Expected Result

On the final tree (`docs/vm-notes.md`), [qnx/tests/test_common.c](../qnx/tests/test_common.c) compiles cleanly and passes all unit tests plus 200 randomized fault/stall simulation runs:

- **Host test run (measured on the dev host, `docs/vm-notes.md`)**: `10 027 503 checks, 0 failed`.

---

## Step 2: Thread-Pool Resource Managers (`sensor_mgr`, `pump_mgr`)

### Why

In QNX, drivers are ordinary user-space processes attached to pathname space (`/dev/sensor`, `/dev/pump`). They must never run background loops at base priority 10 that compete with the AI burn, must never block the high-priority control loop if a handler stalls, and must enforce pump safety independently if `control_loop` dies.

### Key Code

Both drivers attach their paths through `secpol_resmgr_attach()` in [qnx/hl_rm.h:24-28](../qnx/hl_rm.h#L24-L28), set `lo_water = 2, hi_water = 4, maximum = 8` pool threads, and compute state lazily on each client request:

- **`/dev/sensor` (`sensor_mgr`)**: `io_read()` calculates synthetic pressure (`15 000..25 000 Pa` triangle wave, or a 5 kPa/s ramp in chaos mode) from `CLOCK_MONOTONIC` on demand and replies directly with `MsgReply()` + `_RESMGR_NOREPLY` ([qnx/sensor_mgr/sensor_mgr.c:63-72](../qnx/sensor_mgr/sensor_mgr.c#L63-L72)):

```c
    hl_sensor_sample s;
    s.t_ns = hl_now_ns();
    s.seq = atomic_fetch_add_explicit(&g_seq, 1, memory_order_relaxed) + 1;
    s.pressure_pa = pressure_at(s.t_ns);
    s.flow_ulh = 0;
    _IO_SET_READ_NBYTES(ctp, (long)sizeof s);
    /* A failed reply (the client was unblocked first) must not be answered
     * again by the resmgr library: always NOREPLY. */
    (void)MsgReply(ctp->rcvid, (int)sizeof s, &s, sizeof s);
    return _RESMGR_NOREPLY;
```

- **Custom unblock (`hl_io_unblock`)**: During VM testing, `iofunc_unblock_default` kept a `timer_timeout()` client REPLY-blocked until a stuck handler returned (300 ms). Both drivers install `hl_io_unblock` ([qnx/hl_qnx.h:92-107](../qnx/hl_qnx.h#L92-L107)), which runs on a free pool thread and checks `_NTO_MI_UNBLOCK_REQ` before failing the client so a late pulse cannot hit a reused `rcvid`:

```c
#ifndef HL_UNBLOCK_ERRNO
#define HL_UNBLOCK_ERRNO (-1) /* kernel-stored unblock errno: measured ETIMEDOUT for a timer_timeout */
#endif
static inline int hl_io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, void *ocb)
{
    (void)msg;
    (void)ocb;
    /* Only fail the client if the kernel still marks this rcvid as having an
     * unblock request: otherwise the worker already replied and the rcvid may
     * belong to a new request. */
    struct _msg_info info;
    if (MsgInfo(ctp->rcvid, &info) != -1 && (info.flags & _NTO_MI_UNBLOCK_REQ) != 0) {
        (void)MsgError(ctp->rcvid, HL_UNBLOCK_ERRNO);
    }
    return _RESMGR_NOREPLY;
}
```

- **`/dev/pump` (`pump_mgr`) watchdog and cap**: `control_loop` sends commands using `HL_DCMD_PUMP_SET` (`devctl`), carrying `rate_ulh`, `expire_ns` (tick time + `2*T` = 20 ms; `pump_mgr` rejects with `EINVAL` an `expire_ns` more than `HL_PUMP_MAX_TTL_NS` = 100 ms ahead), and `cap_nl` (remaining bolus volume, or `-1`). On every `SET` or `GET`, `advance()` ([qnx/pump_mgr/pump_mgr.c:58-78](../qnx/pump_mgr/pump_mgr.c#L58-L78)) integrates flow lazily, carries the integer division remainder `P.rem` across `SET`s, stops at `cap_nl`, and zeroes the rate if `now >= P.expire_ns`:

```c
            int64_t to = now;
            const bool expired = now >= P.expire_ns;
            if (expired) {
                to = P.expire_ns;
            }
            if (to > P.last_ns) {
                __int128 num = (__int128)P.rate_ulh * (to - P.last_ns) * HL_NL_PER_UL + P.rem;
                int64_t v = (int64_t)(num / NS_PER_HOUR_NL);
                P.rem = num % NS_PER_HOUR_NL;
                if (P.cap_left_nl >= 0 && v >= P.cap_left_nl) {
                    v = P.cap_left_nl;
                    stop_pump(HL_PUMP_F_CAPPED);
                }
                P.delivered_nl += v;
                if (P.cap_left_nl >= 0) {
                    P.cap_left_nl -= v;
                }
            }
            if (expired && P.rate_ulh > 0) {
                stop_pump(HL_PUMP_F_EXPIRED);
            }
```

### What to Run

Cross-compile the QNX binaries (see [README.md](../README.md) and [qnx/Makefile](../qnx/Makefile)), deploy to the VM, and probe the pump and unblock handlers on the VM:

```sh
source ~/qnx800/qnxsdp-env.sh && make -C qnx
sh scripts/vm-deploy.sh <vm-ip>
```

On the VM, check pump status and run the `pumpflags` / `lowrate` probes (`qnx/probes/s3_probe.c`):

```sh
/data/holdline/bin/hl_ctl pump
/data/holdline/bin/s3_probe lowrate 100 10
/data/holdline/bin/s3_probe pumpflags
```

### Expected Result

All numbers below are **measured in this VM** (`docs/vm-notes.md`):

- **Unblock timeout (`hl_io_unblock`, pool of 2)**: returns `ETIMEDOUT` (`errno 260`) in **3.7–4.3 ms** for a 2 ms budget (vs 300 ms stuck with `iofunc_unblock_default` or pool of 1).
- **Remainder carry (`pump_mgr`)**: 60 s at 20 000 µL/h delivered **333 369 nL** (expected 333 333 nL); `s3_probe lowrate 100 10` delivered **277 nL** in 1000 `SET`s at 100 µL/h (expected **277 nL**, PASS).
- **Watchdog/cap flags (`s3_probe pumpflags`)**: an expired `SET` reports `flags=0x1` (`HL_PUMP_F_EXPIRED`) once on the next `SET` and clears; a zero-cap `SET` reports `0x2` (`HL_PUMP_F_CAPPED`) once; `GET` does not clear flags.

---

## Step 3: The Real-Time Loop (`qnx/control_loop`)

### Why

A medical infusion controller must hit its 10 ms period on time, avoid priority inversion from lower-priority callers, bound IPC waits, publish live telemetry without blocking, and stop or fail safe if the loop itself stalls.

### Key Code

[qnx/control_loop/control_loop.c](../qnx/control_loop/control_loop.c) coordinates six mechanisms:

1. **Core pinning and fixed priority (`SCHED_FIFO` 50 on CPU 1)**:
   `hl_pin_inherit(cpu)` calls `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, ...)` ([qnx/hl_qnx.h:111-118](../qnx/hl_qnx.h#L111-L118)) *before* creating `control_loop/log` (`SCHED_RR` 5) or the `-i` `control_loop/idle` spinner (`SCHED_FIFO` 1, which prevents vCPU HLT stalls). `ChannelCreate(_NTO_CHF_FIXED_PRIORITY)` ([qnx/control_loop/control_loop.c:446](../qnx/control_loop/control_loop.c#L446)) ensures a `MsgReceive()` from the priority-12 `gateway` never lowers the loop's priority.

2. **10 ms `TIMER_PRECISE` pulse & deadline `D = 5 ms`**:
   `timer_create(CLOCK_MONOTONIC, ...)` sends `HL_PULSE_TICK` at priority 50, armed with `TIMER_ABSTIME | TIMER_PRECISE` ([qnx/control_loop/control_loop.c:468-504](../qnx/control_loop/control_loop.c#L468-L504)). Before every blocking `open()`, `read()`, `devctl()`, or `close()`, the loop re-arms a one-shot `timer_timeout()` ([qnx/hl_qnx.h:78-85](../qnx/hl_qnx.h#L78-L85)):

```c
static inline void hl_arm_timeout(int64_t abs_ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(abs_ns / 1000000000LL);
    ts.tv_nsec = (long)(abs_ns % 1000000000LL);
    (void)timer_timeout(CLOCK_MONOTONIC, TIMER_ABSTIME | _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                        NULL, &ts, NULL);
}
```

   Sensor `open()` + `read()` share a `wake + 2 ms` budget (`HL_SENSOR_BUDGET_NS`), and pump `open()` + `devctl()` share `wake + 4 ms` (`HL_PUMP_BUDGET_NS`), keeping work inside `D = 5 ms` (`HL_DEADLINE_NS`). Note that `open()` does two sends (to `procnto`, then to the driver) and `timer_timeout()` covers only the first one (`docs/rt-design.md` §12a).

3. **Absolute-grid timer re-arm**:
   When a wake arrives 4 ms or more late (`HL_REARM_LATE_NS`), the loop creates a new timer on `t0 + g * period` with `tick_epoch + 1`, deletes the old timer, and drops queued pulses carrying an old `tick_epoch` ([qnx/control_loop/control_loop.c:563-602](../qnx/control_loop/control_loop.c#L563-L602)) so a single VM stall does not leave a lasting 5–8 ms phase shift.

4. **Jitter statistics (`qnx/common/jitter.c`)**:
   `hl_jitter_wake()` ([qnx/common/jitter.c:61-100](../qnx/common/jitter.c#L61-L100)) skips queued duplicate pulses (`lateness < -T/2`) so the loop never reads the same sensor sample twice back to back, counts skipped ticks when `lateness >= T`, and updates 25 µs lateness and period histograms. `hl_jitter_done()` ([line 102](../qnx/common/jitter.c#L102)) counts a miss if `done_ns > expected + D`.

5. **Lock-free seqlock telemetry in shared memory (`/holdline_telemetry`)**:
   `publish()` ([qnx/control_loop/control_loop.c:232-236](../qnx/control_loop/control_loop.c#L232-L236)) increments an `_Atomic uint32_t seq` to odd before copying `hl_telemetry` and to even after, using C17 release fences so `gateway` (`hl_telemetry_read()` in [qnx/hl_qnx.h:314-332](../qnx/hl_qnx.h#L314-L332), max 3 tries) never blocks the loop:

```c
    g_seq_local += 2;
    atomic_store_explicit(&g_shm->seq, g_seq_local - 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy(&g_shm->d, &d, sizeof d);
    atomic_store_explicit(&g_shm->seq, g_seq_local, memory_order_release);
```

6. **Stall alarm rule (`HL_STALL_LATCH_NS` = 100 ms)**:
   In `hl_sm_tick()` ([qnx/common/state.c:137-141](../qnx/common/state.c#L137-L141)), if a wake arrives after the last flowing pump command expired (`now > sm->out_expire_ns`), the pump has already stopped at 20 ms on its own watchdog:

```c
    const bool stalled = sm->have_tick && sm->out_rate_ulh > 0 && now > sm->out_expire_ns;
    const bool latch = stalled && (sm->profile.stop_on_fault || now - sm->last_tick_ns > HL_STALL_LATCH_NS);
    if (stalled) {
        sm->stall_count++;
    }
```

   Every stall increments `stall_count`. Potent `stop_on_fault` drugs (`SYN-B`) latch `ALARM` (`HL_ALARM_STALL`, `0x40`) immediately; basal drugs (`SYN-A`) latch `ALARM` only if the tick gap exceeds **100 ms** (`HL_STALL_LATCH_NS`), otherwise resuming while keeping the stall count visible. Leaving `ALARM` requires an operator `RESUME`.

### What to Run

With QPLMS running on the VM, test steady infusion (`a`), unsafe command clamping (`c`, `AC5`), and the stall rule (`kill -STOP` / `kill -CONT` pattern from [docs/traces/preship_h1_rule.txt](traces/preship_h1_rule.txt)):

```sh
sh /data/holdline/vm-proof-stage4.sh a
sh /data/holdline/vm-proof-stage4.sh c
```

To verify `HL_ALARM_STALL` on the VM, start `SYN-A` at 20 000 µL/h, pause `control_loop` for 1 s with `kill -STOP <pid>`, check `hl_ctl pump`, then send `kill -CONT <pid>` and check `hl_ctl status`.

### Expected Result

All numbers below are **measured in this VM** (`docs/vm-notes.md`):

- **Quiet-host 60 s `SYN-A` infusion (AC power, 100% min CPU, `-i`, CPU 1)**: **5 of 5 runs had 0 misses and 0 re-arms** (`6601` ticks each); worst wake lateness **2393 µs (2.39 ms)** vs `D = 5 ms` (`ClockPeriod()` reads `1000 us`); delivered volume 333 333 nL (model) / 333 367 nL (pump), expected 333 333 nL.
- **Unsafe commands (`AC5`)**: `rate 500000` -> `CLAMPED` to `100000`; `bolus 20000` (source `dashboard`) -> `CLAMPED` to `5000` (bolus total 5 028 060 nL = 5 000 000 nL + basal); second bolus -> `REJECTED` (`why=4`, `HL_WHY_BOLUS_ACTIVE`).
- **Stall rule (`preship_h1_rule.txt`)**:
  - 1 s `SIGSTOP` on `SYN-A` and `SYN-B`: during stop, `hl_ctl pump` reported `cur_rate_ulh=0 flags=0x1`; after `SIGCONT`, `state=ALARM alarms=0x40 rate_ulh=0` until `hl_ctl resume`.
  - Five ~50 ms `SIGSTOP` pauses on `SYN-A` (tick gaps ~56–68 ms < 100 ms): stayed `RUNNING` at 20 000 µL/h with `alarms=0x0`, while `stalls` grew from `2` to `7`.

---

## Step 4: Isolation with `secpol` (`system/secpol.txt`)

### Why

Even if `ai_advisor` or `gateway` has a bug or is compromised, the OS kernel—not application convention—must forbid it from opening `/dev/pump` and bypassing `control_loop`'s clamp.

### Key Code

[system/secpol.txt:5-12](../system/secpol.txt#L5-L12) declares eight HoldLine types (`plms_t`, `sensor_t`, `pump_t`, `ctl_t`, `ai_t`, `gateway_t`, `chaos_t`, `trace_t`). Built with `--secpol=secure`, [system/secpol.txt:577-600](../system/secpol.txt#L577-L600) restricts `channel_connect` abilities by process type (`--secpol=develop` and `--secpol=open` record rules without enforcing denials):

```
allow ctl_t self:ability {
    prot_exec
    map_fixed
    public_channel
    channel_connect:pump_t,sensor_t
};

allow_attach ai_t {
    /dev/advisor
};
allow ai_t self:ability {
    pathspace
    prot_exec
    map_fixed
    public_channel
    channel_connect:sensor_t
};

allow gateway_t self:ability {
    prot_exec
    map_fixed
    channel_connect:io_sock_t,chaos_t,ctl_t,ai_t
    network/jailroot
};
```

Notice that `ai_t` has `channel_connect:sensor_t` and **no** `pump_t` or `ctl_t`; `gateway_t` has no `pump_t`. Shared memory `/holdline_telemetry` requires no extra `secpol` rule under this policy.

At startup (`-W`) or on `ai_advisor -X`, `try_pump()` in [qnx/ai_advisor/ai_advisor.c:164-169](../qnx/ai_advisor/ai_advisor.c#L164-L169) tests `AC6` directly:

```c
    int fd = open(HL_DEV_PUMP, O_WRONLY);
    int e = fd == -1 ? errno : 0;
    if (fd != -1) {
        close(fd);
    }
    printf("ai_advisor: AC6 open(%s, O_WRONLY): %s", HL_DEV_PUMP, e == 0 ? "SUCCEEDED" : "REFUSED");
```

#### Honest Limit: `H2` (Processes Run as `uid 0`)

All six HoldLine processes currently run as `uid 0, gid 0` (`docs/rt-design.md` §12d, `docs/vm-notes.md` "Pre-ship fixes"). Running `on -T ai_t h2_probe check` proved that `ai_t` can still open `/holdline_telemetry` `O_RDWR`, map it writable, and send `kill(ctl_pid, SIGSTOP)`.

- **What is blocked**: `gateway` checks `hl_caller_is(ctl_pid, {"control_loop"})` via `/proc/<pid>/exefile` before `ConnectAttach` ([qnx/gateway/gateway.c:289-294](../qnx/gateway/gateway.c#L289-L294)), stopping `ctl_pid` hijacking (`EPERM`). A `SIGSTOP` on `control_loop` fails safe via the pump watchdog + `HL_ALARM_STALL`, though it still causes denial of therapy.
- **Why not fixed here**: Under `--secpol=secure`, `on -u 1001:1001` fails (`Operation not permitted`) because `plms_t` lacks a `setuid` ability and non-root log/device permissions were not configured. A production release must add per-type non-root UIDs and drop the shell's `user_root_t` diagnostic rules (`ctl_t`, `pump_t`, `sensor_t`, `trace_t`).

### What to Run

To build a secure VM image, see [system/mkqnximage/install.sh](../system/mkqnximage/install.sh) and [README.md](../README.md) (`--secpol=secure --policy=system/secpol.txt --clean`). On the booted secure VM, run `AC6` from the log and test the **exact same binary** under `ai_t` vs the shell type `user_root_t`:

```sh
sh /data/holdline/vm-proof-stage4.sh ac6
on -T ai_t /data/holdline/bin/ai_advisor -X
/data/holdline/bin/ai_advisor -X
```

### Expected Result

All numbers below are **measured in this VM** ([docs/vm-notes.md](vm-notes.md), [docs/traces/stage4_after_review_ac2_ac6.txt](traces/stage4_after_review_ac2_ac6.txt)):

- **Under `ai_t` (QPLMS `-W` and `on -T ai_t ai_advisor -X`)**: `ai_advisor: AC6 open(/dev/pump, O_WRONLY): REFUSED errno=1 (Operation not permitted)`, exit code `1` (`EPERM`).
- **Same binary without `ai_t` (shell `user_root_t` or no-policy image)**: `ai_advisor: AC6 open(/dev/pump, O_WRONLY): SUCCEEDED`, exit code `0`.
- **`H2` probe**: `h2_probe hijack 6` caused `gateway` to reply `ok:false errno 1 (EPERM)` (`refused to connect: pid ... in the shm is not control_loop`).

---

## Step 5: Supervision with QPLMS (`system/plms.conf`)

### Why

If `sensor_mgr` crashes mid-infusion, QNX `control_loop` must detect the dead channel on the very next 10 ms tick (`DEGRADED_SAFE`), cancel any active bolus, and let QPLMS respawn the driver before the 5 s `HL_DEGRADED_MAX_NS` timeout trips `ALARM`.

### Key Code

[system/mkqnximage/post_start.custom](../system/mkqnximage/post_start.custom) launches QPLMS at boot as `plms_t` with an absolute path (`START_P(plms_t) /proc/boot/plms -s all /data/holdline/plms.conf`). Each component in [system/plms.conf:8-21](../system/plms.conf#L8-L21) sets `exec()`, `stype`, one quoted `args` string, and `RESTART` recovery:

```
component "sensor_mgr" {
    task "main" {
        command = "/data/holdline/bin/sensor_mgr"
        args = "-c 1 -o /data/holdline/log/sensor_mgr.log"
        stype = "sensor_t"
        exec()
    }
    task "recovery" {
        repair = "RESTART"
        max_tries = 100000
        wait_time = 0
    }
    start_sequence = ["main"]
}
```

Measured QPLMS rules in this VM (`docs/vm-notes.md`):

- `max_tries` counts **every** restart for the lifetime of `plms` with no reset, so it is set to `100000`.
- `stdout = "..."` in `plms.conf` fails to load, so every binary takes `-o logfile` (`hl_redirect_stdio`).
- Heartbeat threads (`-H`) stay disabled because QPLMS `watchdog` tasks were not proven; process-exit detection drives `AC2`.

When `sensor_mgr` is killed (`SIGKILL`), `control_loop` sees `EBADF` (`errno 9`), transitions to `DEGRADED_SAFE`, and latches `degraded_t_ns` and `sensor_fail_t_ns` at `step_t` (after the read returns) so 50 ms telemetry polling never misses a ~35 ms recovery episode ([qnx/control_loop/control_loop.c:606-642](../qnx/control_loop/control_loop.c#L606-L642)). Once the restarted driver returns `HL_RECOVER_GOOD` (3) consecutive good samples, `SYN-A` resumes `RUNNING` (`SYN-B` holds rate 0 until `RESUME`).

### What to Run

From the Windows host (Git Bash), verify `AC1` boot status and run `AC2` (10 `kill_sensor` faults 4 s apart during a 50 000 µL/h `SYN-A` infusion):

```sh
sh scripts/vm-proof-stage6.sh ac1 <vm-ip>
sh scripts/vm-proof-stage6.sh ac2 <vm-ip>
```

### Expected Result

All numbers below are **measured in this VM** ([docs/traces/stage6_ac1.txt](traces/stage6_ac1.txt), [docs/traces/stage6_ac2.txt](traces/stage6_ac2.txt), [docs/traces/preship_ac2_final.txt](traces/preship_ac2_final.txt), [docs/vm-notes.md](vm-notes.md)):

- **`AC1` cold boot**: all 6 components `STARTED` (`sensor_t`, `pump_t`, `ctl_t`, `ai_t`, `gateway_t`, `chaos_t`), QPLMS as `plms_t`, binary `cksum`s matching `build/qnx/stage3/`.
- **`AC2` (10 kills, final binaries, `preship_ac2_final.txt`)**:
  - Kill to `DEGRADED_SAFE`: **1.81–7.92 ms** (max **7.92 ms** < `T = 10 ms`; `stage6_ac2.txt`: 0.41–8.68 ms).
  - QPLMS restart (new PID serving `/dev/sensor`): **2.67–5.45 ms** (`stage6_ac2.txt`: 2.46–4.68 ms).
  - Kill to `RUNNING` (3 good samples): **31.8–38.3 ms** (`stage6_ac2.txt`: 30.51–39.11 ms).
  - Delivered volume over 42.35 s at 50 000 µL/h: model **588 611 nL**, pump **588 610 nL**, expected **588 196 nL**, profile bound **1 176 392 nL** (within limits).

---

## Step 6: Prove Timing with `tracelogger` (`AC3` vs `AC4`)

### Why

Loop counters tell you *whether* a deadline held; a QNX kernel trace proves *why* by capturing every `THREADY` -> `THRUNNING` schedule change, CPU core residency, and custom user event on CPU 1 while two AI burn threads saturate the core.

### Key Code

When launched with `-T`, `control_loop` injects user events via `TraceEvent()` ([qnx/hl_qnx.h:64-67](../qnx/hl_qnx.h#L64-L67), [qnx/control_loop/control_loop.c:573-575](../qnx/control_loop/control_loop.c#L573-L575)):

```c
static inline void hl_trace(int code, int a, int b)
{
    (void)TraceEvent(_NTO_TRACE_INSERTSUSEREVENT, _NTO_TRACE_USERFIRST + code, a, b);
}
```

```c
        if (g_trace) {
            hl_trace(HL_TE_TICK_START, (int)info.n, (int)(info.lateness_ns / 1000));
        }
```

Every thread registers a readable name via `pthread_setname_np()` (`control_loop/tick`, `control_loop/idle`, `sensor/pool`, `pump/pool`, `ai/burn-1`, `ai/burn-2`, `gateway`, `gateway/adv`). Under `--secpol=secure`, [system/secpol.txt:635-641](../system/secpol.txt#L635-L641) gives `trace_t` the `trace` ability so `on -T trace_t tracelogger -n 0 -s 34 -k 32 -b 256 -F 1 -F 2` captures a 34 s linear trace around the 30 s burn (filtering out noisy kernel-call and interrupt classes `-F 1 -F 2`).

### What to Run

Ensure the Windows host is on **AC power** (`scripts/vm-proof-stage6.sh` aborts if `BatteryStatus` is not 2), then run `AC3` (`control_loop` at `SCHED_FIFO` 50) and the `AC4` contrast (`control_loop -p 10`, at the AI burn's priority 10):

```sh
sh scripts/vm-proof-stage6.sh run <vm-ip> ac3 burn_ai
sh scripts/vm-proof-stage6.sh contrast <vm-ip> on
sh scripts/vm-proof-stage6.sh run <vm-ip> ac4 burn_ai
sh scripts/vm-proof-stage6.sh contrast <vm-ip> off
```

Decode and inspect any single tick excerpt with [scripts/stage6_trace.py](../scripts/stage6_trace.py):

```sh
py -3 -I scripts/stage6_trace.py build/s6/stage6_<label>_trace_full.txt --excerpt <tick>
```

### Reading the Trace JSON Files in `docs/traces/`

`scripts/vm-proof-stage6.sh` runs `scripts/stage6_trace.py --json` to produce the committed `stage6_*_trace.json` files in `docs/traces/`:

- `loop_tick_ready_to_running`: scheduling latency (`THREADY` -> `THRUNNING`) for `control_loop/tick` (`mean_us`, `p99_us`, `max_us`).
- `cpu1_share_burn_window_pct`: CPU 1 time share between the first and last `ai/burn-*` `THRUNNING` events.
- `holdline_thrunning_by_cpu` and `holdline_threads_on_cpu0_unexpected`: confirms CPU-1-pinned HoldLine threads never leaked onto CPU 0 (`{}` = clean).
- `tick_lateness_us` and `deadline_miss_events`: `min`, `mean`, `p99`, `max` wake lateness from `HL_TE_TICK_START`, count of ticks over `5000 µs`, and `HL_TE_DEADLINE_MISS` count.
- `cpu1_holders_while_loop_late_pct`: for missed ticks, who held CPU 1 between expected tick time and `control_loop/tick`'s late wake.

### Expected Result

All numbers below are **measured in this VM** ([docs/traces/stage6_preship_ac3e.txt](traces/stage6_preship_ac3e.txt), [docs/traces/stage6_preship_ac3e_trace.json](traces/stage6_preship_ac3e_trace.json), [docs/traces/stage6_ac4_contrast_rr10.txt](traces/stage6_ac4_contrast_rr10.txt), [docs/traces/stage6_ac4_contrast_rr10_trace.json](traces/stage6_ac4_contrast_rr10_trace.json), [docs/traces/stage6_trace_excerpts.txt](traces/stage6_trace_excerpts.txt), [docs/vm-notes.md](vm-notes.md)):

| Metric (30 s `burn_ai`, 2 × `SCHED_RR` 10 on CPU 1) | `AC3`: Loop `FIFO 50` (`stage6_preship_ac3e`) | `AC4`: Loop `FIFO 10` (`stage6_ac4_contrast_rr10`) |
|---|---|---|
| Window ticks / Misses (counters) | **3539 / 0 misses** (`stalls=0`) | **3424 / 3000 misses** (`skipped=111`) |
| Trace `DEADLINE_MISS` events (ticks > 5 ms late) | **0** (0 ticks > 5 ms) | **2644** (1528 ticks > 5 ms) |
| Wake lateness min / mean / p99 / max (trace) | 793 / 1093 / 1451 / **1776 µs** | 1046 / 4824 / 10431 / **11 066 µs** |
| `control_loop/tick` `READY -> RUNNING` mean / max | 7.5 µs / **90.4 µs** | 6943.2 µs / **12 256.5 µs** |
| CPU 1 burn share (`ai/burn-1` + `ai/burn-2`) | 49.0% + 48.97% (~98%) | 49.23% + 48.78% (~98%) |
| CPU 1 holders while loop late | none (`0.0 ms`) | `ai/burn-2` **79.11%**, `ai/burn-1` **18.64%**, `clock_cpu_1` **1.82%** (13 086.7 ms) |
| End state & fail-safe behavior | `RUNNING` at 20 000 µL/h | **`ALARM` (`0x2`, pump)**, `rate_ulh=0` (`ETIMEDOUT`) |

- **Why `AC3` held**: Across all 3 Stage 6 `AC3` runs (`stage6_ac3_run1..3`) plus final `stage6_preship_ac3e`, `control_loop/tick` preempted the ~98% AI burn within **83–124 µs** (90.4 µs in `ac3e`) and stayed under CPU 1 with `holdline_threads_on_cpu0_unexpected: {}`.
- **Why `AC4` failed safe**: In `stage6_trace_excerpts.txt` (tick 1038), `control_loop/tick` became `THREADY` at `1.547 ms`, lost CPU 1 to `ai/burn-1` and `ai/burn-2` round-robin slices until `10.689 ms` (`TICK_START` at `10.699 ms`), then waited again after the sensor reply until `TICK_END` at `20.314 ms` (against `D = 5 ms`). The pump write timed out (`errno 260`, `ETIMEDOUT`), raising `ALARM` (`0x2`) and stopping flow (`delivered_nl=23360`, `pump_delivered_nl=23334`, `cur_rate_ulh=0`).
- **Host jitter note**: Earlier pre-ship runs (`preship_ac3b` and `preship_ac3d`) hit 19.87–23.5 ms VM wake stalls when `control_loop/idle` or `clock_cpu_1` waited on the host hypervisor, confirming why all claims are "measured in this VM" under AC power.

---

## Step 7: AI Advisor with Confirm Only (`AC7` and `AC8`)

### Why

An advisory AI should warn the operator about rising pressure trends without ever gaining authority to issue autonomous commands or increase patient dose.

### Key Code

1. **Advisory rule (`ai_advisor`)**: Samples `/dev/sensor` at 5 Hz across a 5-sample (`1 s`) ring. When `pressure_pa >= 40000` Pa and `slope >= 3000` Pa/s ([qnx/ai_advisor/ai_advisor.c:216-229](../qnx/ai_advisor/ai_advisor.c#L216-L229)), it updates the snapshot on `/dev/advisor` with `HL_CMD_STOP` and a per-process `epoch_ns`:

```c
    if (!g_adv.active && p[n - 1] >= ADV_PRESSURE_PA && slope >= ADV_SLOPE_PA_S) {
        g_adv.id++;
        g_adv.active = 1;
        g_adv.kind = HL_ADV_OCCLUSION_TREND;
        g_adv.rec_cmd = HL_CMD_STOP; /* a Confirm sends STOP (rule C11 allows it) */
        g_adv.rec_value = 0;
        g_adv.t_ns = t[n - 1];
        logged_id = g_adv.id;
        logkind = 1;
    } else if (g_adv.active && (slope < ADV_CLEAR_SLOPE_PA_S || p[n - 1] < ADV_CLEAR_PRESSURE_PA)) {
        g_adv.active = 0;
        logged_id = g_adv.id;
        logkind = 2;
    }
```

2. **Stateless gateway & separate advisor thread (`gateway`)**: A dedicated thread (`gateway/adv`, [qnx/gateway/gateway.c:186-224](../qnx/gateway/gateway.c#L186-L224)) reads `/dev/advisor` so a stopped advisor cannot block telemetry or operator commands. TCP clients cannot send `"source":"ai_confirmed"` ([qnx/gateway/gateway.c:466](../qnx/gateway/gateway.c#L466)). Only an explicit `{"op":"confirm", ...}` matching the active `(id, epoch)` forwards `HL_CMD_STOP` with source `HL_SRC_AI_CONFIRMED` ([qnx/gateway/gateway.c:479-506](../qnx/gateway/gateway.c#L479-L506)), and only once. Disconnecting all TCP clients changes nothing in QNX state (`AC8`).

3. **Safety clamp rule `C11` ([qnx/common/state.c:240-250](../qnx/common/state.c#L240-L250))**: Even a confirmed AI command can only `STOP` or lower rate—never raise it above `basal_ulh`:

```c
static bool source_allowed(const hl_sm *sm, hl_source src, hl_cmd_kind kind, int32_t value)
{
    switch (src) {
    case HL_SRC_OPERATOR:
    case HL_SRC_DASHBOARD:
        return true;
    case HL_SRC_AI_CONFIRMED:
        return kind == HL_CMD_STOP || (kind == HL_CMD_SET_RATE && value <= sm->basal_ulh);
    }
    return false;
}
```

### What to Run

From the host (`scripts/gw_client.py` and [docs/protocol.md](protocol.md)), start `SYN-A` at 20 000 µL/h and trigger an occlusion ramp—first without confirming, then with `--confirm-advisory`:

```sh
py -3 -I scripts/gw_client.py --ip <vm-ip> --seconds 15 --send '{"op":"cmd","id":"c1","kind":"profile","value":1}' --send '{"op":"cmd","id":"c2","kind":"start","value":20000}' --after 0.5 '{"op":"chaos","id":"o1","action":"occlude"}'
py -3 -I scripts/gw_client.py --ip <vm-ip> --seconds 12 --confirm-advisory --send '{"op":"cmd","id":"c1","kind":"profile","value":1}' --send '{"op":"cmd","id":"c2","kind":"start","value":20000}' --after 0.5 '{"op":"chaos","id":"o2","action":"occlude"}'
```

On the VM, verify `C11` (`HL_WHY_SOURCE`) directly at basal 20 000 µL/h:

```sh
/data/holdline/bin/hl_ctl rate 30000 ai
/data/holdline/bin/hl_ctl rate 15000 ai
```

### Expected Result

All numbers below are **measured in this VM** ([docs/traces/stage4_ac7_secure.txt](traces/stage4_ac7_secure.txt), [docs/vm-notes.md](vm-notes.md)):

- **Without Confirm (`AC7a`)**: `advisory id=1` fired at `40 025 Pa`, slope `4998 Pa/s`; state stayed `RUNNING` at `20 000 µL/h` until `control_loop`'s own `80 kPa` occlusion alarm transitioned `RUNNING->ALARM` (`alarms=0x4`) at ~13 s.
- **With Confirm (`AC7b`)**: `confirm` sent `CMD kind=5 (STOP) -> ACCEPTED`, transitioning `RUNNING->IDLE`. The test client confirmed as soon as the advisory arrived (both at 4.11 s in the trace); the gateway re-sent the advisory with `confirmed:true` 0.25 s later.
- **Rule `C11` (`M1` check)**: `hl_ctl rate 30000 ai` -> `REJECTED why=11` (`HL_WHY_SOURCE`); `hl_ctl rate 15000 ai` -> `ACCEPTED`.
- **Disconnect (`AC8`)**: Stopping a TCP client or the host Node bridge leaves the infusion `RUNNING` and delivering volume unchanged.
- **Advisor freeze (`M4`)**: During a 6 s `SIGSTOP` of `ai_advisor`, operator `stop`/`profile`/`start` commands answered in **0.9–1.1 ms** with longest telemetry gap **78 ms**.

---

## Step 8: Wrap-Up, Known Limits, and Next Steps

### What You Learned

- Separate pure safety rules (`qnx/common`) from QNX IPC so you can exhaustively test dose math on the host.
- Use lazy O(1) resource managers with thread pools and `hl_io_unblock`, paired with one-shot `timer_timeout()` budgets and a pump-side `expire_ns` watchdog.
- Pin the real-time path and the AI load to the same core (`RUNMASK_GET_AND_SET_INHERIT`), protect `MsgReceive()` with `_NTO_CHF_FIXED_PRIORITY`, and prove preemption using `tracelogger`.
- Lock down IPC paths in `secpol`, auto-recover crashed drivers with QPLMS, and keep AI strictly advisory (`C11`).

### Known Limits (Not Fixed for Demo)

These open risks and trade-offs are documented in [docs/rt-design.md](rt-design.md) (§12a, §12d):

- **VM timing jitter**: Hypervisor scheduling stalls (up to 23.5 ms seen on this host) occur on battery or busy hosts; results are **measured in this VM**, never hard real-time guarantees.
- **`uid 0` across HoldLine processes (`H2`)**: Under `system/secpol.txt`, all six processes run as `uid 0`. A probe as `ai_t` could write `/holdline_telemetry` and `SIGSTOP` `control_loop`. Gateway exe checks block `ctl_pid` spoofing and pump expiry fails safe, but a release needs per-type non-root UIDs and `setuid` on `plms_t`.
- **100 ms basal stall latch (`H1`)**: Non-`stop_on_fault` drugs (`SYN-A`) count every stall past the 20 ms expiry (`stalls`) but latch `ALARM` only for gaps over `100 ms`, plus a ~4 ms timing edge where `pump_mgr` expires right as `SET` lands.
- **Two-hop `open()` & hung drivers**: `timer_timeout()` covers only the first send of `open()`, and a `SIGSTOP`ped driver blocks the loop until `SIGCONT` (the pump watchdog still stops flow at 20 ms).
- **Demo/test surfaces (`M2`, `M3`, `L1`, `L3`, `L4`)**: `ai_t` priority is not capped (`M2`), `gateway` listens unauthenticated on all interfaces with 4 slots (`M3`/`L4`), `control_loop` accepts pulses from any connector (`L3`), `delivered_nl` slightly under-bounds on rate decreases (`L1`), and shell `user_root_t` diagnostic rules + `CHAOS=1` hooks exist for proofs. For a release, build with `CHAOS=0` (`qnx/Makefile`) and strip test rules from `system/secpol.txt`.

### Next Steps

- Follow [README.md](../README.md) to launch the host Node bridge (`host/bridge`) and Vite dashboard (`host/dashboard`) to trigger `AC2`, `AC3`, `AC5`, `AC6`, and `AC7` from the UI.
- Read [docs/rt-design.md](rt-design.md) for the full state transition table and review history, [docs/protocol.md](protocol.md) for the TCP/WebSocket JSON schema, and [docs/vm-notes.md](vm-notes.md) for every raw VM measurement.
