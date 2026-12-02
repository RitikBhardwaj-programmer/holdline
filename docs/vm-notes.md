# VM notes (Stage 0, gates G1–G4, Stage 3)

Measured numbers from the QNX 8.0 VM. Every timing claim in the demo cites this file.

## Host and VM
| Item | Value |
|---|---|
| Host | Windows 11, AMD CPU, 16 logical CPUs, 23 GB RAM, Hyper-V on (Docker Desktop WSL2) |
| Hypervisor | VMware Workstation Pro 26.0.1 build 25688693 (26H1u1), running on Hyper-V (log: "Monitor Mode: ULM") |
| QNX | SDP 8.0 (QSC 2.0.4), target reports `QNX holdline 8.0.0 2026/10/30` |
| SDK path | `C:\Users\DELL\qnx800` (env: `qnxsdp-env.bat` / `qnxsdp-env.sh`) |
| Image | `mkqnximage --type=vmware --hostname=holdline --cpu=2 --ram=2G --ssh-ident=<key>.pub` in `C:\Users\DELL\qnxvm\holdline` (outside the repo) |
| Kernel | `procnto-smp-instr` (mkqnximage default, needed by tracelogger) |
| VM | 2 vCPUs (AMD, 1996 MHz), 2 GB RAM, NAT (VMnet8) |
| VM IP / ssh | DHCP `192.168.195.128`; `ssh -i ~/.ssh/holdline_vm_ed25519 root@192.168.195.128` (key made only for this VM) |

## Setup gotchas (all hit on 2026-12-02)
- **Nested virtualization:** the mkqnximage VMware template sets `vhv.enable = "TRUE"`. On a Hyper-V host the VM then refuses to start ("Feature 'hv.capable' was 0, but must be at least 0x1"). Fix: `vhv.enable = "FALSE"` in `local/vmware_files/vmware.vmx` (backup `vmware.vmx.orig`). The change survives `mkqnximage --run`. Recheck it after `--clean` or `--wipe`.
- **First power-on is slow:** VMware's monitor setup on Hyper-V took about 190 s the first time.
- **`mkqnximage --getip` fails** (it uses multicast DNS). Read the lease instead: `C:\ProgramData\VMware\vmnetdhcp.leases`, MAC `52:54:00:cb:ca:bc`.
- **mkqnximage wants an empty or existing image folder:** do not write logs into it.
- **Not in the image:** `plms`, `plmsctrl`, `secpolpush`. Copy them from `qnx800/target/qnx/x86_64/usr/sbin/`. `plmsctrl` also needs `libplms.so.1` (`usr/lib`, run with `LD_LIBRARY_PATH=/data/holdline/lib`). Stage 4 adds them to the image with `local/snippets/*.custom`.
- **`plms` needs an absolute config path.** A relative one fails with "Config file path was not absolute".
- **QNX 8.0 `SETIOV()` takes `void *`:** a `const` buffer fails under `-Werror`.
- Build from Git Bash: `source /c/Users/DELL/qnx800/qnxsdp-env.sh && make -C qnx/gates`.

## Results (2026-12-02)
| Gate | Result | Numbers |
|---|---|---|
| G1 | **pass** | `hello_rm` serves `/dev/hl_hello` via `resmgr_attach` and via `secpol_resmgr_attach` (no policy loaded); the path goes away when the process dies. `secpolcompile` built `g1_policy.bin`. All gate code builds with `qcc -Wall -Wextra -Werror`. |
| G2 idle | **pass** | 6001 ticks, 0 misses, 0 dup pulses. Lateness min/mean/max 470/852/2305 µs. Period min/max 8423/11466 µs. |
| G2 load | **pass** | 2 × `SCHED_RR` 10 burners pinned to CPU 1: 6001 ticks, 0 misses. Lateness 626/914/1775 µs. Period 9020/10763 µs. |
| G3 | **pass** | QPLMS `repair = "RESTART"`: SIGKILL to the path being served again by a new pid: 1.873, 3.623, 3.939, 4.146, 4.507 ms (5 restarts). The 6th kill left the component in **FAULT** (`max_tries = 5`): QPLMS counts every restart, even successful ones 1 s apart. |
| G4 | **pass** | `tracelogger -s 4` (linear) decoded with host `traceprinter`: `PROCTHREAD_NAME ... name:g2_tick`, 800 user events (ticks × 2), all on CPU 1. Thread names appear only if the thread exists when tracing starts. |

T = 10 ms, D = 5 ms, loop `SCHED_FIFO` 50 on CPU 1, `TIMER_PRECISE`, `CLOCK_MONOTONIC` absolute first expiry.

## Contrast preview (AC4, not the final run)
| Burners on CPU 1 (2 threads) | Ticks | Misses | Lateness mean / max |
|---|---|---|---|
| `SCHED_RR` 50 (equal priority) | 2001 | 0 | 613 / 1736 µs |
| `SCHED_FIFO` 50 (equal priority) | 1000 | 736 | 5696 / 16252 µs |

So the contrast run uses FIFO burners at the loop's priority (rt-design.md section 2).

## Demo implications
- QPLMS `max_tries` is a lifetime budget. Set it high enough for rehearsals plus the recording, or restart `plms` between takes. AC2 can also show FAULT on purpose (spec edge case).
- Start every HoldLine process before `tracelogger` in the AC3/AC4 proof runs.

## Stage 3: sensor_mgr, pump_mgr, control_loop (2026-12-02)
Build: `make -C qnx` (output `build/qnx/stage3/`). Run: `sh /data/holdline/vm-proof-stage3.sh a|b|b10|c|d` on the VM (`scripts/vm-proof-stage3.sh`). Every number below is "measured in this VM", T = 10 ms, D = 5 ms, loop `SCHED_FIFO` 50 on CPU 1, drivers `SCHED_FIFO` 10 pool of 2..8, all pinned with `RUNMASK_GET_AND_SET_INHERIT`. `ClockPeriod()` reads **1000 us**; setting it fails with "Not supported" even as root.

### Proof 1: 60 s SYN-A infusion (`a`, `START 20000` uL/h, profile 1) — PARTLY MET
| Run (60 s of infusion, 6601 ticks) | Misses | Lateness max | Note |
|---|---|---|---|
| host busy (pytest used 8 cores), CPU 1 | 390, then 742 | 34 ms | first build, no timer re-arm: one stall shifted the timer phase 5–8 ms for about 400 ticks |
| host quiet, CPU 1, re-arm + idle spinner | 1 / **0** / 2 | 8.7 / 3.8 / 5.7 ms | run 2 met 0 misses |
| host quiet, CPU 0 | **0** / 1 / 1 | 2.6 / 6.3 / 5.5 ms | not better than CPU 1 |
Delivered over 60 s (first build): model 333 391 nL, pump 330 063 nL; expected 20000 uL/h × 60 s = 333 333 nL. **The earlier explanation here ("pump status read 2 s before the model") was wrong.** The 3.3 µL gap was a pump bug found in review (F3): `pump_mgr` cleared the division remainder at every SET (every 10 ms, each worth under 1 nL of volume at the low end), so it lost about 1% at 20000 µL/h. Fix: the remainder is carried across SETs and cleared only when the pump stops. Re-run after the fix (review round 1): pump 333 369 nL vs model 333 402 nL vs expected 333 333 nL (the status calls sit a few ms apart). F3 test: `s3_probe lowrate 100 10` (1000 SETs at 100 µL/h over 10 s): delivered 277 nL, expected 277 nL, PASS. The pre-fix code was not re-run on this test (inference that it fails: each SET adds under 0.3 nL and the old code dropped it).
Re-run after the review fixes (6199 ticks of that 60 s run): **8 misses**, max lateness 18.9 ms, every miss again a wake stall (`work_us` 31–302 us, lateness 5.6–18.9 ms). Same open decision on D as before; not changed.
- **Every miss was a late wake, not slow work:** the miss lines show `work_us` 16–93 us and wake lateness 5.1–8.7 ms. The control `g2_tick` (no drivers, no logger) shows the same: 5 misses and a 30.8 ms stall in 66 s, 3 of 5 runs of 30 s with a 15–22 ms stall on CPU 1 and 4 clean runs on CPU 0, then 1469 misses in another CPU 1 run (phase shift). Cause: VM or host scheduling (inference). Host CPU load from another job made it worse (measured: 390 misses while 8 host cores were busy).
- Two mitigations are in `control_loop`: (1) after a wake later than 4 ms it re-arms the timer on the absolute grid `t0 + g*T` (measured: a stall now costs 1–2 misses instead of hundreds); (2) `-i` adds a `SCHED_FIFO` 1 spinner thread so the vCPU never halts (4 runs, none above 5.9 ms, against 3 of 5 runs with a 15 ms or longer stall without it; small sample, inference that waking a halted vCPU is slow). The AI burn does the same job in the AC3 run.
- **0 misses in a 60 s run is reached only some of the time on a busy or battery-powered host.** Owner decision (2026-12-02): use a quieter host. D = 5 ms was not changed.

### Proof 1 on a quiet host (2026-12-02) — MET
Host changes, all three together: laptop on AC power (it had been on battery, `BatteryStatus` 1), Balanced plan with minimum processor state on AC raised from 5% to 100% (`powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR PROCTHROTTLEMIN 100`), and Chrome, Docker Desktop and Antigravity closed (host CPU load 7%). Not changed: `vmware-vmx` priority (setting it to High gave "Access is denied" without admin). The High performance plan is not available on this laptop (`powercfg -duplicatescheme` fails).

| Run (`a`, 6601 ticks, CPU 1, `-i`) | Misses | Lateness min / mean / max |
|---|---|---|
| 1 | **0** | 291 / 597 / 2393 us |
| 2 | **0** | 853 / 1147 / 2208 us |
| 3 | **0** | 257 / 547 / 1355 us |
| 4 | **0** | 878 / 1173 / 1866 us |
| 5 | **0** | 202 / 499 / 1494 us |

5 of 5 runs had 0 misses and 0 re-arms; the worst lateness was 2.39 ms against D = 5 ms. Delivered (run 1): model 333 333 nL at the status call, pump 333 367 nL, expected 333 333 nL. Which of the three changes matters most was not isolated (inference: CPU power states on battery slow the wake of a halted vCPU). **Demo and proof runs (AC3, AC4, AC11 video) must use these host conditions.** Undo: `powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR PROCTHROTTLEMIN 5` then `powercfg /setactive SCHEME_CURRENT`.

### Proof 2: SIGKILL `sensor_mgr` (AC2) — MET
- `b10`: 10 kills 4 s apart at different tick phases (3 kills per 10 s stays below the flap limit). Kill-to-DEGRADED_SAFE time (kill time from `s3_probe kill`, state time from the loop log, same `CLOCK_MONOTONIC`): 6.27, 6.97, 6.76, 0.75, 0.92, 3.29, 7.82, 1.27, 7.41, 0.95 ms. **Max 7.82 ms < T.** Each restart (by hand, 1 s after the kill) gave RUNNING again 1.03 s after DEGRADED_SAFE, about 30 ms after the path came back (3 good samples).
- With kills 3 s apart the 4th entry inside 10 s went to ALARM, as the flap rule says (rt-design section 9).
- `b` (final binaries): SYN-A at 50000 uL/h, a 3000 uL bolus (500 mL/h) started 2 s later, kill 2 s after that. Kill at 3697211.313 ms, DEGRADED_SAFE at 3697220.381 ms: 9.07 ms. The bolus stopped, the pump kept the basal 50000 uL/h (SYN-A holds basal). Delivered over the 8.04 s run: model 362 938 nL, pump 362 393 nL. Limit from the profile: 100000 uL/h × 8.04 s = 223 250 nL basal plus the accepted bolus 3 000 000 nL = 3 223 250 nL. Inside the limit. Expected from the commands: basal 6.02 s + bolus 2.02 s at 500 mL/h = about 364 000 nL.
- `d`: SYN-B (`stop_on_fault`): kill gave DEGRADED_SAFE and pump rate 0; the sensor came back and the state stayed DEGRADED_SAFE with rate 0 until `RESUME`, then RUNNING at 10000 uL/h (decision D2 holds on the VM).
- Recovery bug found and fixed: a restarted `sensor_mgr` counts its sequence from 1 again; the loop's "sequence grew" check made recovery wait about 3 s. The check is now per connection.
- QPLMS restart is Stage 4; the restarts here are by hand.

Re-run after review fixes F1–F8 (same VM, `b10` 10 kills, `b`, `d`): kill-to-DEGRADED_SAFE 2.27, 5.56, 2.38, 8.23, 4.07, 2.43, 9.37, 5.77, 3.46, 9.86 ms. **Max 9.86 ms, still under T = 10 ms but with 0.14 ms of margin** (measured, 10 samples; the ones near 10 ms are kills just after a tick, the next tick detects them). All 10 restarts gave RUNNING again. `b`: DEGRADED_SAFE kept the basal and stopped the bolus; final model 364 138 nL, pump 364 219 nL. `d` (SYN-B): DEGRADED_SAFE, rate 0 until RESUME, then RUNNING at 10000; 0 misses in 2001 ticks. STATE lines now appear for START, STOP and RESUME (F7: `IDLE->RUNNING`, `RUNNING->IDLE`, `DEGRADED_SAFE->RUNNING` after RESUME), each with a trace event.

### Review round 1 (2026-12-02): findings F1–F8 fixed
- **F1** unblock handler: `hl_io_unblock` now calls `MsgInfo` and fails the client only if `_NTO_MI_UNBLOCK_REQ` is set, so a late unblock cannot hit a reused rcvid. `sensor_mgr` replies with `MsgReply` and `_RESMGR_NOREPLY`. **`MsgError(rcvid, -1)` measured:** with the probe, a `timer_timeout` client gets errno `ETIMEDOUT` (260), same as passing `ETIMEDOUT` directly. The EINTR (signal) path is not tested.
- **F2** `open()` second hop: **not fixed, documented limit.** `open()` is two sends (procnto, then the driver) and `timer_timeout` covers only the next one. A driver that hangs inside `open` can block the loop. Chosen option: keep it as an open risk (rt-design 12a). A helper thread or fd hand-off would add concurrency and timing risk to the 10 ms loop for a rare case. What changed: `close()` is skipped after `ETIMEDOUT` and armed with a timeout otherwise.
- **F3** pump remainder carried (above). **F4** devctl: SET needs a write-mode open (`EBADF`) and a full `hl_pump_io` (`EMSGSIZE`); GET needs room for the reply. **F5** stale tick pulse after re-arm: the re-arm makes a new timer whose pulse value is a new epoch; pulses of the old epoch are dropped. **F6** shm: `seq` odd during init, `ready` checked by readers, `fstat` size check before `mmap` (`hl_shm_map_ro`). **F8** a failed pump call no longer zeroes `pump_delivered_nl`; failures are logged per errno.
- Unchanged by this round: D = 5 ms, the wake-stall handling, findings 9–11.

### Proof 3: unsafe commands clamped and logged (AC5) — MET
Re-run after review fixes: same results (CLAMPED 100000, CLAMPED 5000, REJECTED why 4, clamp count 2, 5001 ticks, 0 misses, bolus total 5 028 060 nL = 5 000 000 nL + basal). Original run: `c`, SYN-A (max rate 100000 uL/h, max bolus 5000 uL): `SET_RATE 500000` gave CLAMPED, applied 100000; `BOLUS 20000` (source dashboard) gave CLAMPED, applied 5000; a second bolus during the first gave REJECTED (why 4 = bolus active). Each clamp is a log line (`CLAMP requested=20000 applied=5000`), a `HL_TE_CLAMP` trace event, and telemetry fields `clamp_req`, `clamp_applied`, `clamp_count` (=2). The bolus delivered exactly the clamped size: total 5 027 951 nL = 5 000 000 nL bolus plus 27 951 nL basal over the last 5 s. No pump or loop misses in this 50 s run (5001 ticks).

### rt-design.md section 12 checks
| Check | Result |
|---|---|
| `timer_timeout()` with `TIMER_ABSTIME` through a pool driver | **Measured, design changed.** `timer_timeout` returns 0 and is accepted for absolute and relative time. With `iofunc_unblock_default` the client stayed blocked until the stuck handler returned (300 ms), with a pool of 2 and of 1. With a custom unblock handler that calls `MsgError(rcvid, ETIMEDOUT)`, a pool of 2 returned `ETIMEDOUT` (errno 260) after **3.7–4.3 ms for a 2 ms budget**; a pool of 1 stayed blocked (300 ms), as designed. Both drivers now use `hl_io_unblock` (hl_qnx.h). The overshoot of about 2 ms (1 ms clock tick plus the pulse hop, inference) means a 4 ms pump budget can end at 6 ms, above D. Keep handlers non-blocking so the path is never used. |
| A hung driver process | **Open risk, measured.** `kill -STOP` on `sensor_mgr`: the loop blocked 3 s (299 ticks skipped, 301 misses), because a stopped process cannot answer the unblock pulse. The pump's own expiry stopped the pump (pump delivered 13 973 to 14 250 nL during 3 s), and after `SIGCONT` the loop went ALARM. Safety holds, timing does not. Options for Stage 4: accept (QPLMS restarts a crashed driver, a hung one is rare), or read the sensor from a helper thread. |
| errno and `open()` time after a driver kill | **Measured.** `read()` on the old fd: first call `ESRCH` (3), then `EBADF` (9); the loop saw `EBADF`. `open()` after the kill: `ENOENT` (2) in 7 us, no restart. Manual respawn: `open()` fails with `ENOENT` for 2.7 ms (49 tries, longest single `open()` 587 us), then works; 2.8 ms from kill to a working path. QPLMS restart is 1.9–4.5 ms (G3); QPLMS itself is Stage 4. |
| Priority inheritance at a busy `sensor_mgr` | **Partly measured.** H (FIFO 50) got its reply in 30.0 ms while L (FIFO 10) was inside a 30 ms CPU spin and a FIFO 20 burner ran: the server served H at H's priority. The test did not isolate the boost of an already-busy thread (the pool made a second thread, inference), so the "kernel boosts a busy server" claim stays open. The AC3 run (Stage 4) is the real check. |
| Pulse queueing after a stall | **Measured.** 105 ms stall with a 10 ms timer: 11 pulses were ready at once (the first plus 10 queued), so pulses queue and are not merged. After the stall the grid stayed unchanged in that test (a process stall). A VM-level stall instead kept a 5–8 ms phase shift for hundreds of ticks (proof 1); the re-arm fixes it. |
| Runmask inheritance in a trace | **Measured.** `tracelogger` run with `control_loop -T -i`, `sensor_mgr`, `pump_mgr` started first: every HoldLine thread ran only on CPU 1: `control_loop/tick` 1596, `control_loop/idle` 1162, `control_loop/log` 194, `pump/pool` 400, `sensor/pool` 210 `THRUNNING` events, none on CPU 0. User events: 400 TICK_START, 400 TICK_END, 1 STATE, 1 CLAMP. Summary: `docs/traces/stage3_runmask.txt`. |
| Priority ceiling 63 | **Measured.** After `setuid(1000)`: `SCHED_FIFO` 62 and 63 succeed, 64 and 65 fail with `EPERM`. |
| 0.2–1 ms lateness floor | **Open.** `ClockPeriod()` = 1000 us; the floor matches a 1 ms clock tick (inference), but the period cannot be changed (Not supported), so it was not tested. |
| secpol denial errno for `/dev/pump`, shm rule syntax | Stage 4. |
