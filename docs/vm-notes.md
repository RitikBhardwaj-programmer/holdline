# VM notes (Stage 0, gates G1–G4, Stages 3 to 6)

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
- **Not in the Stage 0 image:** `plms`, `plmsctrl`, `secpolpush`. The Stage 4 image has them (`system/mkqnximage/ifs_files.custom`: `/proc/boot/plms`, `/proc/boot/plmsctrl`, `/proc/boot/libplms.so.1`). On an old image copy them from `qnx800/target/qnx/x86_64/usr/sbin/` and run with `LD_LIBRARY_PATH=/data/holdline/lib`.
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
| secpol denial errno for `/dev/pump`, shm rule syntax | **Measured in Stage 4:** `EPERM`; no secpol rule is needed for the shared memory (see "secpol facts" below). |

## Stage 4: QPLMS, secpol, ai_advisor, gateway, chaos (2026-12-02)
Build: `make -C qnx` (output `build/qnx/stage3/`, all targets with `qcc -Werror`; `CHAOS=0` drops the chaos hooks). Image: `sh system/mkqnximage/install.sh`, then the `mkqnximage ... --secpol=secure --policy=system/secpol.txt --clean` line it prints (cmd, SDP env). Deploy to a running VM: `sh scripts/vm-deploy.sh <ip>`; proofs: `scripts/vm-proof-stage4.sh` (on the VM) and `scripts/gw_client.py` (on the host). Raw outputs: `docs/traces/stage4_*.txt`. All numbers are "measured in this VM". **The host was on battery for all Stage 4 runs** (`BatteryStatus` 1; the user was away), so wake stalls of 6–14 ms still happen (rt-design 12a); the miss counts below are not the quiet-host numbers.

### Results
| Check | Result |
|---|---|
| AC1 boot | **met.** After a `--clean` image build and a cold boot, `plmsctrl listall` shows `sensor_mgr`, `pump_mgr`, `control_loop`, `ai_advisor`, `gateway`, `chaos` all `STARTED`, each as its own secpol type (`pidin -f an_`: `sensor_t`, `pump_t`, `ctl_t`, `ai_t`, `gateway_t`, `chaos_t`, QPLMS as `plms_t`). Nothing was started by hand (`docs/traces/stage4_ac1_boot.txt`). The first 2.4 s of the loop after boot show 7 misses, max lateness 33 ms: the system is still starting (inference). |
| AC2, QPLMS restart | **met.** 10 SIGKILLs of `sensor_mgr`, 4 s apart, during a 50000 uL/h infusion, QPLMS restarting it (`repair = "RESTART"`, no hand restart). Restart (kill to a new pid serving `/dev/sensor`, polled every 1 ms): **no-policy VM 4.94–6.73 ms, secure image 4.09–7.09 ms (mean 4.88)**. The G3 `hello_rm` took 1.9–4.5 ms; `sensor_mgr` is bigger (pool threads, more libraries) (inference). Kill to `DEGRADED_SAFE`: no-policy 0.35–9.51 ms (max 9.51, mean 5.20); secure 0.42–9.87 ms (max 9.87, mean 5.47), all inside T + wake lateness. After each restart the loop reached `RUNNING` again about 30 ms later (3 good samples). Volume of the secure run: model 586 538 nL, pump 586 540 nL over about 42 s at 50000 uL/h (about 583 000 nL expected; profile bound 100000 uL/h x 42 s = 1.17 M nL). 5 misses in 5028 ticks (wake stalls, battery). Raw: `stage4_ac1_ac2_secure.txt`. |
| AC6 denial | **met.** `ai_advisor`'s `open("/dev/pump", O_WRONLY)` under the policy: **`EPERM` (errno 1)**, logged at start (`-W`) and again on the chaos trigger `ai_pump_write`. Same binary, same VM, same moment: `ai_advisor -X` from the shell (type `user_root_t`) **succeeds**; `on -T ai_t ai_advisor -X` is refused. The earlier VM image **without any policy** (no `--secpol`) also gave `SUCCEEDED` for the first `ai_advisor` build (`-W`, same log line). The spec accepts `EPERM` or `EACCES`; the measured one is `EPERM`. |
| AC7 | **met.** `occlude` ramps the pressure 5 kPa/s. The AI rule (5 samples at 5 Hz, at least 40 kPa and at least 3 kPa/s) published advisory 1 at 40.0 kPa, slope 4998 Pa/s. Not confirmed: the state stayed `RUNNING` at 20000 uL/h until the loop's own occlusion alarm at 80 kPa (`ALARM` at about 13 s). Confirmed over TCP (`op:confirm`): `CMD kind=5 (STOP) -> ACCEPTED`, source `AI_CONFIRMED`, state `IDLE`. The client confirmed as soon as the advisory arrived (same 4.11 s line in `stage4_ac7_secure.txt`); the 0.25 s after it is the advisory re-sent with `confirmed:true`, not the Confirm. A client cannot send `ai_confirmed` itself. |
| AC8 | **met.** A TCP client started 30000 uL/h, raised it to 40000 and closed the socket. The infusion kept running: 40000 uL/h, `RUNNING`, delivered volume growing (6 812 552 to 6 863 105 nL over 4 s) while no client was connected. A closed or reset client is only a log line in the gateway (`stage4_ac8_ac3smoke_secure.txt`). |
| Gateway | Telemetry 20.0–20.8 Hz measured on the host over TCP 9750 (a 20 s run: 402 lines in 20.05 s). Commands, clamp results (`CLAMPED`, 500000 to 100000), chaos actions and advisories all went through. Protocol: `docs/protocol.md`. |
| Stage 3 proofs under QPLMS + secpol | **met, re-run as `b`, `c`, `d`, `a`** (`stage4_stage3_proofs_secure.txt`). `b`: kill during a bolus: bolus stopped, basal 50000 kept, `RUNNING` again. `c`: `rate 500000` `CLAMPED` to 100000, `bolus 20000` `CLAMPED` to 5000, second bolus `REJECTED` (why 4). `d` (SYN-B): `DEGRADED_SAFE`, rate 0 until `RESUME`, then 10000. `a`: 60 s at 20000 uL/h: pump delivered 333 343 nL (expected 333 333), 6002 ticks, **1 miss** (battery host; the Stage 3 quiet-host result of 0 misses in 5 of 5 runs needs AC power). A first run of `c` was `REJECTED why=10` (the bolus lockout of `b` survives `STOP`, rule C10): the lockout working; it passed once the lockout had expired. |
| AC3-style smoke, 30 s AI burn | 2 `SCHED_RR` 10 burn threads in `ai_advisor` on CPU 1, infusion running: 3147 ticks, **0 misses**. A 30 s baseline right after it, no burn: 2 misses (wake stalls, battery). On the no-policy VM: burn 3 misses in 31 s, baselines 3 and 1. So the burn is not distinguishable from host noise in these small samples; the real AC3 run is Stage 6 on a quiet host. |

### QPLMS facts (measured)
- `command` is one path; arguments go in `args = "-c 1 -o /file"` (ONE quoted string; a list is a parse error). `stdout = "..."` fails to load even for an existing file, so every process takes `-o logfile`. The key `stype = "sensor_t"` sets the secpol type the task runs as. Other task keywords found in the binary: `runmask`, `priority`, `spawn_priority`, `user`, `groups`, `aslr`, `waitfor_pathname`, `monitor` and `watchdog` tasks with `interval`, `max_miss`, `start_delay`.
- A non-executable `command` ends in `FAULT` (a failed spawn is retried at once with `wait_time = 0`). `scp` from Windows gives new files mode 0644; `vm-deploy.sh` runs `chmod +x`.
- `plmsctrl shutdown` does **not** kill the started processes. Stop them with `slay` (one name per call; `slay -f a b c` stopped only the first).
- `max_tries` counts every restart and has no reset (`-D max_tries`, range 0 to INT_MAX). `plms.conf` uses 100000.
- QPLMS and `plmsctrl` are in the image (`/proc/boot/plms`, `/proc/boot/plmsctrl`, `/proc/boot/libplms.so.1`). `plms` threads run at priority 10 and are not pinned to a CPU.
- Heartbeat (`-H` on `sensor_mgr`, `pump_mgr`, `ai_advisor`): **not proven.** `fsp_plms_Connect("plms", FSP_PLMS_SETUP_PROCESS_HB)` failed for a process that QPLMS had not started; started by QPLMS without a `watchdog` task the thread printed nothing, so the result is unknown. `plms.conf` leaves `-H` off. Restart on exit works without it (AC2).

### secpol facts (measured)
- **`--secpol=develop` and `--secpol=open` never deny.** In develop mode `on -T ai_t hl_ctl pump` opened `/dev/pump` although `ai_t` had no rule for it (secpolgenerate allows and records). Only `--secpol=secure` enforces, and then the policy must cover the whole system.
- Procedure that worked: build `develop` with a stub policy that declares the HoldLine types; run every feature once (boot, ssh, scp, TCP, chaos, kills); read `/dev/secpolgenerate/policy` (a complete policy, including the types it learned); keep it, replace the HoldLine sections by hand-written ones, remove the rules the tests added by trying forbidden things (`ai_t` to `pump_t`, `sensor_t` to `pump_t`); build `secure` with it. Result: `system/secpol.txt`. The secure image booted, kept sshd and scp working, and ran every proof above.
- `on -T x` needs `x` in the loaded policy (a type that no rule mentions is dropped by the compiler: "Security type invalid"). Types must be declared before a rule names them. `secpolcompile` fails unless `gain_priv` names what `settypeid` types gain (the final policy needed none, because the hand-written rules already give the types their abilities).
- Abilities the HoldLine types need (from the generator): all: `prot_exec`, `map_fixed`; servers: `pathspace`, `public_channel` plus `allow_attach` for their path; `ctl_t`: `channel_connect:pump_t,sensor_t`; `ai_t`: `channel_connect:sensor_t`; `chaos_t`: `channel_connect:sensor_t`; `gateway_t`: `channel_connect:io_sock_t,chaos_t,ctl_t,ai_t` and `network/jailroot` (sockets); `plms_t`: `spawn`, `child_newapp`, `able_create`, `settypeid:<the six types>`, `channel_connect:slogger_t`. **No rule is needed for the telemetry shared memory:** `control_loop` creates `/holdline_telemetry` and `gateway` maps it read-only under the enforced policy (this closes the open point in rt-design 12).
- The denial errno for an `open()` of a path served by a type you may not connect to is `EPERM`. A refused `ls` of `/dev/advisor` from the shell type also says "Operation not permitted". `plmsctrl restart control_loop` from the shell type is refused too (no `plms/control` ability).
- The shell type `user_root_t` (the ssh login) can still connect to `/dev/sensor` and `/dev/pump`: the generator learned that from the diagnostic tools (`hl_ctl pump`, `g3_restart_time`). A release policy would drop these two rules; the demo keeps them for the test tools. "Only `control_loop` writes the pump" holds for every HoldLine process type.

### VM and build process facts
- **A VMware snapshot does not survive `mkqnximage --clean`.** mkqnximage rewrites the base `disk-vmware.vmdk`; the snapshot's delta disk then has the wrong parent id and the VM refuses to start ("The operation was canceled" in `vmrun start`). The snapshot `pre-stage4-nopolicy` taken before Stage 4 was therefore lost: I moved its files to `C:\Users\DELL\qnxvm\holdline-snapshot-backup`, pointed `ide0:0.fileName` back to `..\..\output\disk-vmware.vmdk` and started the rebuilt image. Rollback means rebuilding without `--secpol`.
- mkqnximage does not notice changed `.custom` snippets: use `--clean`. `vhv.enable = "FALSE"` was still set after every rebuild.
- Implicit destinations in `ifs_files.custom` (`usr/sbin/plms`) land in `/proc/boot` (on the default library path); an explicit `bin/plms=...` lands in `/proc/boot/bin` and `libplms` then fails to load.
- The DHCP address changed with each rebuild or reset (.128, .129, .130): `scripts/vm-wait.sh` finds it. A `vmrun reset` boot once took 14 min before ssh answered; a rebuilt image booted in 1 to 3 min.
- The data partition lists `local/snippets/data_files.custom` before the secpol entries, and duplicates are ignored (first wins), so a custom `var/secpol/config` would win.

### Review fixes of the Stage 4 diff (2026-12-02, same VM, battery host)
Raw outputs: `docs/traces/stage4_after_review_*.txt`, `stage4_stale_telemetry.txt`, `stage4_gateway_bad_requests.txt`, `stage4_nochaos_probe.txt`. Decisions: `rt-design.md` 12b item 12. `BatteryStatus` was 1 (battery), so the miss counts are not quiet-host numbers.

| Check | Result |
|---|---|
| Build | `make -C qnx` (chaos) and `make -C qnx CHAOS=0 OUT=../build/qnx/nochaos` both build with `qcc -Wall -Wextra -Werror`; host tests 9 180 924 checks, 0 failed (clean shell). |
| `burn_ai_fifo` hang (finding 2) | **Confirmed before the fix:** the gateway froze (no reply, no telemetry), 1 FIFO 50 thread instead of 2, `kill -9` of `ai_advisor` had no effect, the loop's ticks stopped, and the VM was reset (`vmrun reset`). After the fix: reply sent, `burn on, 2 of 2 threads, SCHED_FIFO 50, 8 s`, `burn off` by itself, 1601 loop misses in that 8 s (contrast works), and everything served again afterwards. The gateway's telemetry and the reply to the request still arrived only after the burn (inference: starved network threads). |
| CHAOS=0 (finding 1) | Under QPLMS with the CHAOS=0 `sensor_mgr` and `ai_advisor`: `adv-try` and `sensor-off` return **25 (`ENOTTY`)**, no hook. Chaos build, caller not the gateway/chaos executable: `EPERM` (1). Through the gateway the chaos actions still work (`ai_pump_write` gave `REFUSED`, `EPERM`; `occlude` and the rest). |
| Stale telemetry (finding 3) | SIGSTOP of `control_loop` at t = 2 s: `stale:true` from 2.30 s (state still `RUNNING`, tick frozen), `false` again at 6.70 s after SIGCONT. SIGKILL with QPLMS stopped: `stale:true` from 3.31 s and it stays. |
| Advisory epoch (finding 4) | See `rt-design.md` 12b: new epoch and id 1 after an `ai_advisor` restart, shown unconfirmed; a Confirm with the old epoch refused; a Confirm with the new epoch gave `STOP` accepted. |
| Gateway input (findings 5, 6) | 6 malformed requests answered `error` (missing, string, too large, negative value; key text inside a value; id with a quote), a valid `stop` and a `profile` rejected with why 7 (bad state) as before. |
| AC1 / AC6 | All six components `STARTED` (QPLMS up with the new binaries). `ai_advisor` log: `REFUSED errno=1 (EPERM)`; `ai_advisor -X` under `ai_t` rc=1 (refused), from the shell rc=0 (succeeded). |
| AC2 | 10 SIGKILLs, QPLMS restart 4.40–9.85 ms (mean 5.84); kill to `DEGRADED_SAFE` 8.98, 4.30, 0.85, 3.60, 8.79, 6.91, 3.14, 2.05, **10.24**, 0.73 ms (max 10.24 ms, 0.24 ms above T, inside T + wake lateness; the run had 3 misses in 4925 ticks and a 16.5 ms max lateness, wake stalls on battery); all 10 back to `RUNNING`; pump 586 733 nL, model 586 737 nL over about 42 s at 50000 uL/h. |
| AC7 | Advisory 1 at 40.2 kPa, Confirm with the epoch: `CMD kind=5 (STOP) -> ACCEPTED`, `RUNNING->IDLE`; the Confirm was sent as soon as the advisory arrived (4.09 s), and the 0.25 s later line is the advisory re-sent with `confirmed:true` (`stage4_after_review_ac7_ac8.txt`). |
| AC8 | Client closed after `rate 40000`: `RUNNING`, 40000 uL/h, delivered 729 897 then 755 345 nL 2 s later. |

## Stage 5: bridge and dashboard against the live VM (2026-12-02)
Bridge `node host/bridge/src/server.js --ip 192.168.195.130`, Vite on 5180, dashboard in the desktop app's browser pane at 1920x1080. Every action below was a dashboard click (page script clicked the Confirm/Reject buttons where tool round trips were slower than the 8 s between advisory and alarm). Screenshots: `docs/screenshots/stage5_*.jpg`. Timing numbers are "measured in this VM"; the loop's own counters were already at about 5100 misses since its start (41 s max lateness: a VM pause earlier in the day), so the dashboard's timing window starts when the page first sees the histograms.

| Check | Result |
|---|---|
| Start | Load SYN-A, Start 20 mL/h: both `ACCEPTED`, `RUNNING`, chart and volume live. |
| AC5 unsafe bolus | "Unsafe bolus 20 mL: requested 20.000 mL -> applied 5.000 mL (CLAMPED, above profile maximum)"; bolus ran at 500 mL/h until 5 mL. |
| AC2 kill, SYN-A | **The DEGRADED_SAFE episode is not visible in telemetry.** 3 of 3 kills (2 from the dashboard, 1 from a Python client polling 20 Hz): every 50 ms sample stayed `RUNNING`, `sensor_ok` 1 (QPLMS restarts the driver in 4-10 ms and the loop is back about 30 ms later, Stage 4). Solved by the latched fault fields (next section). |
| AC2 kill, SYN-B (stop-on-fault) | `DEGRADED_SAFE` shown at the first sample, "kill -> DEGRADED_SAFE <= 94 ms, sensor_mgr back (QPLMS) <= 94 ms" (host clock from the click, 50 ms samples: upper bounds), rate 0; RESUME -> `RUNNING` 10 mL/h. Without RESUME the loop went `ALARM` (degraded timeout) about 9 s later, as designed. |
| AC6 | "AI write attempt REFUSED · EPERM", `ai_advisor open("/dev/pump", O_WRONLY)` errno 1. |
| AC7 Confirm | Advisory #4 at 40.9 kPa, 5.0 kPa/s while `RUNNING` (46.5 kPa); Confirm -> `Confirm advisory #4 (STOP): ACCEPTED`, `IDLE`. |
| AC7 Reject | Advisory #5 at 40.6 kPa; Reject sends `dismiss`, "no command sent"; 1.5 s later still `RUNNING` 20 mL/h at 53.3 kPa (the loop's own occlusion alarm at 80 kPa is separate). **Gateway quirk:** a dismissed advisory is re-sent with `confirmed:true`, so the dashboard trusts only its own Confirm/Reject and shows "answered on another screen" otherwise. |
| AC8 | Bridge process stopped: dashboard "LINK LOST · bridge not reachable", values greyed. A separate TCP client then saw `RUNNING`, 20000 uL/h, delivered 6 593 734 -> 6 615 956 nL in 3.98 s (22 111 nL expected) (`docs/traces/stage5_ac8_bridge_stopped.txt`). Bridge restarted: the page reconnected by itself. |
| RR AI burn | `burn_ai` (SCHED_RR 10, 30 s) from the chaos panel: 0 misses in 1000 ticks in the window. A smoke check only; AC3 is Stage 6 on a quiet host. |
| Layout | One screen, no scrolling, at 1920x1080 and 1440x810 (no element overflows). |

### Latched fault events (Stage 5, 2026-12-02)
`control_loop` now latches fault events in the telemetry snapshot (seqlock as before): `degraded_count`, `degraded_t_ns` (last entry into DEGRADED_SAFE), `running_t_ns` (last return DEGRADED_SAFE -> RUNNING, by tick or RESUME), `sensor_fail_count`, `sensor_fail_t_ns`, `last_sensor_errno`. `chaos` records the kill time and polls `/dev/sensor` every 1 ms until a new pid serves it (`back_ns`, at most 200 ms, because the single-threaded gateway waits for this reply). All times are the VM's CLOCK_MONOTONIC, so no host clock is involved. Built with `qcc -Werror` for CHAOS=1 and CHAOS=0; host tests 9180924 checks, 0 failed; deployed with `scripts/vm-deploy.sh` and restarted under QPLMS with the secure policy (`POLICY=1 vm-proof-stage4.sh up`).

| Kill (measured in this VM) | kill -> DEGRADED_SAFE | kill -> RUNNING | sensor_mgr restart (new pid serves) | telemetry samples |
|---|---|---|---|---|
| SYN-A, Python client | 3.4 ms | 33.3 ms | 3.9 ms | every sample `RUNNING` |
| SYN-A, Python client | 4.8 ms | 34.9 ms | 4.2 ms | every sample `RUNNING`, `degraded_count` 1 -> 2 |
| SYN-A, dashboard (pane) | 6.4 ms | 36.5 ms | 4.6 ms | every sample `RUNNING` |
| SYN-A, dashboard (headless Edge, screenshot `stage5_syna_kill_latched.jpg`) | 3.6 ms | 33.9 ms | 4.4 ms | every sample `RUNNING` |
| SYN-B, Python client | 4.2 ms | 2.50 s (RESUME sent by the client) | 4.9 ms | `DEGRADED_SAFE` seen, then `RUNNING` after RESUME |

The loop sees the kill as `EBADF` (9). The DEGRADED_SAFE-to-RUNNING time for SYN-A is about 30 ms, as in Stage 4. Screenshot method: the browser pane's capture tool showed only the top-left 800x450 CSS px of a 1920x1080 viewport at DPR 1.5, so this one came from headless Edge driven over the DevTools protocol (Node built-ins only), clicking the same Kill button.

**Image note:** the VM image was NOT rebuilt. The running VM's `/data/holdline/bin` has the new `control_loop`, `chaos` and `gateway` (and the other binaries) from `vm-deploy.sh`. The built image (its data partition, filled from `build/qnx/stage3` by `system/mkqnximage/data_files.custom` at the last mkqnximage run) still holds the old binaries until the next image rebuild (Stage 6), which takes the current `build/qnx/stage3`. A VM reset to the old image, without a redeploy, brings back the old telemetry (no `fault` field): the dashboard then shows "no kill yet" instead of times. (Stage 6 rebuilt the image: see below.)

## Stage 6: proof runs AC2, AC3, AC4 (2026-12-03)
Runner: `sh scripts/vm-proof-stage6.sh ac1|ac2|run|contrast <ip> ...`. It runs on the Windows host (Git Bash), drives the VM over ssh and the gateway over TCP, and stops if the host is not on AC. Helpers: `scripts/stage6_client.py` (gateway client) and `scripts/stage6_trace.py` (trace summary, `--excerpt TICK`). Raw outputs: `docs/traces/stage6_*.txt` and `stage6_*_trace.json`. The 3.3–3.6 MB `.kev` files and the full `traceprinter` text stay in `build/s6/` (not committed; a re-run makes new ones). **Host:** on AC (`BatteryStatus` 2, checked by the runner before each timing run), minimum processor state 100% on AC, the VM running; other host apps were not closed. All numbers are "measured in this VM", not a hard real-time guarantee.

### Image rebuild
- `make -C qnx clean` then `make -C qnx` (CHAOS=1, `qcc -Wall -Wextra -Werror`) at ac47cd0, plus two config changes: `control_loop -T` in `system/plms.conf` (tick markers in the trace) and a new secpol type `trace_t` (rt-design 12c).
- `sh system/mkqnximage/install.sh`, then `mkqnximage ... --secpol=secure --policy=system/secpol.txt --clean`, twice. The first image refused `tracelogger` from the shell (`tracelog_start: Operation not permitted`). The image policy cannot be replaced at run time (`secpolpush`: "Operation not permitted"), so `trace_t` was added and the image rebuilt. `vhv.enable = "FALSE"` stayed set both times.
- **Snapshot:** the VM had no snapshot (`vmrun listSnapshots`: 0), so `--clean` broke none, and there is none now. `vmrun stop soft` hangs on this VM (no VMware Tools in QNX); `stop hard` was used, with the VM idle.
- DHCP gave `192.168.195.128` to the first image and `192.168.195.131` to the second (`scripts/vm-wait.sh`). `.claude/launch.json` now points the bridge at .131.

### AC1 re-check — met
Cold boot of the final image: `plmsctrl listall` shows all six components `STARTED`, each as its own type (`sensor_t`, `pump_t`, `ctl_t`, `ai_t`, `gateway_t`, `chaos_t`; QPLMS `plms_t`). Nothing was started by hand. `control_loop` runs as `control_loop -i -T -c 1 -o ...`. The six binaries on the VM have the same `cksum` as `build/qnx/stage3` built from ac47cd0 (`control_loop` 3250186474 33040), so the deployed loop is the ac47cd0 one. Raw: `docs/traces/stage6_ac1.txt` (taken after the runs below, hence the new pids). AC6 with the new policy: `ai_advisor`'s `open(/dev/pump, O_WRONLY)` is still `REFUSED errno=1 (EPERM)` (its log at start).

### AC2 re-check of the ac47cd0 fault stamps — met
`vm-proof-stage6.sh ac2`: SYN-A 50000 uL/h, 10 chaos `kill_sensor` actions 4 s apart through the gateway. The times are the latched `fault` fields and the chaos reply (all VM `CLOCK_MONOTONIC`). Raw: `docs/traces/stage6_ac2.txt`.

| Kill | kill -> DEGRADED_SAFE | kill -> RUNNING | restart (new pid serves) | latched >= kill |
|---|---|---|---|---|
| 1 | 8.68 ms | 39.11 ms | 4.02 ms | yes |
| 2 | 5.74 | 35.57 | 4.21 | yes |
| 3 | 5.67 | 35.38 | 4.19 | yes |
| 4 | 5.50 | 35.67 | 4.09 | yes |
| 5 | 0.41 | 30.51 | 3.91 | yes |
| 6 | 0.88 | 30.90 | 4.36 | yes |
| 7 | 5.72 | 35.70 | 4.45 | yes |
| 8 | 3.17 | 32.99 | 4.68 | yes |
| 9 | 5.81 | 36.01 | 4.40 | yes |
| 10 | 6.03 | 35.86 | 2.46 | yes |

- Max kill -> DEGRADED_SAFE 8.68 ms (< T = 10 ms). `degraded_t_ns` and `sensor_fail_t_ns` were at or after the kill `t_ns` in 10 of 10 kills (the ac47cd0 fix: stamp after the sensor read). The loop saw `EBADF` (9) each time.
- Volume over the 42.25 s infusion: model 586 805 nL, pump 586 805 nL; expected at 50000 uL/h 586 807 nL; profile bound (100000 uL/h) 1 173 615 nL. 0 misses in 13 204 ticks, max lateness 4.59 ms.

### AC3: 30 s AI saturation of CPU 1 — met
`vm-proof-stage6.sh run <ip> <label> burn_ai` does: restart the loop (fresh counters), SYN-A 20000 uL/h, `hl_ctl status`, `tracelogger` (linear, 34 s, as `trace_t`), and 2 s later the chaos `burn_ai` (2 x `SCHED_RR` 10 threads in `ai_advisor`, pinned to CPU 1, 30 s). The loop is `SCHED_FIFO` 50 on CPU 1. "Window" = the counters' difference between the status before the trace and the one after it (about 35.4 s, the 30 s burn inside). Lateness = wake lateness, from the loop's own counters (window mean derived from the two means and counts) and from the per-tick `TICK_START` events in the trace.

| Run | Window ticks | Misses | Lateness mean (counters) | Trace: ticks, lateness min / mean / p99 / max | CPU 1 in the 30 s burn window | Loop READY -> RUNNING (trace) mean / max |
|---|---|---|---|---|---|---|
| baseline, no burn | 3540 | **0** | 1252 us | 3387, 948 / 1252 / 1610 / 3093 us | `control_loop/idle` spinner 98.2% (no burn) | 7.4 / 119 us |
| 1 | 3541 | **0** | 576 us | 3387, 226 / 576 / 916 / 1572 us | `ai/burn-1` 49.0%, `ai/burn-2` 49.0% | 7.3 / 124 us |
| 2 | 3541 | **0** | 453 us | 3387, 137 / 453 / 828 / 4037 us | `ai/burn-2` 49.0%, `ai/burn-1` 48.9% | 7.3 / 123 us |
| 3 | 3538 | **0** | 886 us | 3387, 584 / 886 / 1230 / 2263 us | `ai/burn-1` 49.0%, `ai/burn-2` 49.0% | 7.3 / 83 us |

- 3 of 3 burn runs and the baseline: **0 missed deadlines in the window**, and 0 `DEADLINE_MISS` events in the traces. The burn threads held about 98% of CPU 1 for the whole 30 s (trace), so the AI really saturated the core. The loop still ran within about 0.12 ms of becoming READY.
- **Thread names in the trace:** `control_loop/tick`, `control_loop/idle`, `control_loop/log`, `sensor/pool`, `pump/pool`, `ai/sampler`, `ai/pool`, `ai/burn-start`, `ai/burn-1`, `ai/burn-2`, `gateway` (each `stage6_*.txt` lists the name records). The burn threads start after the trace starts and are still named. (G4 said names appear only for threads that exist at the start; a later `pthread_setname_np` is recorded too.)
- **Core pinning:** no HoldLine thread except `gateway` and `chaos` ran on CPU 0 in any trace (`holdline_threads_on_cpu0_unexpected` is empty).
- **The worst wake (run 2, 4.04 ms) was the timer, not the AI.** The kernel's `clock_cpu_1` thread ran only 3.8 ms after the tick's expected time. The loop became READY 0.15 ms later and RUNNING 41 us after that, ahead of the burners (`docs/traces/stage6_trace_excerpts.txt`). Same VM wake-stall mechanism as Stage 3 (inference).
- **One miss outside the window:** run 1 had 1 miss 1.0 s after its infusion start, before the "before" status, the trace and the burn (`TIMER_REARM tick=400 lateness_us=7856`, `work_us=33`). That is a wake stall with no burn running. It is in the "before" counters, not in the window. The baseline and runs 2 and 3 had none.
- The gateway kept 20 Hz telemetry through every RR burn (661 lines in 33 s, longest gap 72 ms).
- The trace's stated cycle rate (1 996 194 000/s) makes 3386 tick intervals last 33.99 s, about 0.36% more than 10 ms each. So trace-derived durations are about 0.36% long. The tick numbers are consecutive: no events were lost.

### AC4: contrast, loop at the AI's priority — met
`vm-proof-stage6.sh contrast <ip> on` restarts QPLMS with `control_loop -p 10` (`SCHED_FIFO` 10, equal to the AI burn's priority 10). Then the same `run ... burn_ai`; `contrast <ip> off` restores 50. Raw: `docs/traces/stage6_ac4_contrast_rr10.txt`, excerpt in `stage6_trace_excerpts.txt`.

| Run | Window ticks | Misses (counters) | Skipped | Lateness mean / max (counters) | Trace: `DEADLINE_MISS` events, ticks over 5 ms late | Loop READY -> RUNNING mean / p99 / max | CPU 1 while the loop was late |
|---|---|---|---|---|---|---|---|
| contrast | 3424 | **3000** | 111 | 4683 / 11 066 us | 2644, 1528 | 6943 / 10 300 / 12 257 us | `ai/burn-2` 79.1%, `ai/burn-1` 18.6%, kernel clock 1.8% (13.1 s of late time) |

- **Why (from the trace):** at the worst miss (tick 1038) the loop's tick thread became READY 1.5 ms after the expected time. `ai/burn-1` and then `ai/burn-2` kept CPU 1 in round-robin slices until 10.69 ms. The loop then sent its sensor request, became READY again at 10.73 ms after the reply, and waited for the burners until 20.31 ms. TICK_END came 20.3 ms after the expected time, against D = 5 ms. With the loop at 50 (AC3), the same READY -> RUNNING step took at most 0.12 ms.
- One `DEADLINE_MISS` event is emitted per late tick. Skipped ticks add to the counter without their own event, so the counter (3000) is higher than the event count (2644).
- **The fail-safe acted:** about when the burn started (4.2 s after the infusion start) the pump write timed out (`PUMP_FAIL errno=260`, `ETIMEDOUT`). The loop went `RUNNING->ALARM` (alarm 0x2, pump) and commanded rate 0; after that most sensor reads came back stale (`ESTALE`, 122). Delivered: model 23 360 nL, pump 23 334 nL, rate 0 at the end. So the starved loop failed safe (pump stopped), not silently.
- The gateway (RR 12 on CPU 0) kept 20 Hz telemetry here too (661 lines, longest gap 57 ms), because the burn is at priority 10. The numbers above come from the loop counters and the trace, not from the gateway.
- Not re-run in Stage 6: the `burn_ai_fifo` contrast (FIFO 50 burners next to the FIFO 50 loop; Stage 4 review: 1601 misses in 8 s, gateway stalled).

### Dashboard during an AC3-style burn
Bridge `node host/bridge/src/server.js --ip 192.168.195.131` (a background shell, as in Stage 5) and the Stage 5 Vite server on 5180, in the browser pane. From the dashboard: Load SYN-A, Start 20 mL/h, Reset window, "Saturate AI CPU" (RR, 30 s). Screenshot `docs/screenshots/stage6_ac3_dashboard_burn.jpg`, about 13 s into the burn: `RUNNING` 20.0 mL/h, "0 missed deadlines in 1630 ticks in window". After the burn ended: 0 misses in 4279 window ticks (the whole 30 s burn inside); `hl_ctl`: 0 misses in 8486 ticks since that loop's start, max lateness 1580 us. The screenshot shows no secrets (only the private VM IP). It was taken at 800x600 (the pane's size), so the timing histograms are cut off at the bottom.

## Pre-ship fixes (2026-12-03)
Fixes of the pre-ship reviews (`.handoff/2026-12-03-preship-*-review.txt`); decisions and known limits: `rt-design.md` 12d. Same image as Stage 6 (no rebuild; the policy did not change). The new binaries were deployed with `sh scripts/vm-deploy.sh 192.168.195.131`, and QPLMS was restarted with `vm-proof-stage6.sh contrast <ip> off`; the six binaries on the VM had the same `cksum` as `build/qnx/stage3`. The VM IP stayed 192.168.195.131. Host on AC (`BatteryStatus` 2). All numbers are "measured in this VM". Raw: `docs/traces/preship_*.txt`, `stage6_preship_ac3b*` and `stage6_preship_ac3c*`.

| Check | Result |
|---|---|
| Build and host tests | `make -C qnx` and `make -C qnx CHAOS=0 OUT=../build/qnx/nochaos`: clean with `qcc -Wall -Wextra -Werror`. `scripts/test-host.sh` (a shell without `qnxsdp-env.sh`): 9 227 793 checks, 0 failed (final tree, after the review fixes below). Dashboard `npm test` 36 of 36 and `tsc --noEmit` clean; bridge `npm test` 18 of 18. |
| H1, loop stall | SYN-A 20000 uL/h, `kill -STOP` of `control_loop` for 1 s (100 T). During the stall `hl_ctl pump`: `cur_rate_ulh=0 flags=0x1` (the pump's own expiry). After `kill -CONT`: `state=ALARM alarms=0x40 rate_ulh=0`, log `STATE RUNNING->ALARM` on the first tick (lateness 1 001 668 us; 101 misses, 100 skipped). 1 s and 4 s after SIGCONT: still `ALARM`, pump rate 0, delivered unchanged (11 333 nL): **no silent restart**. `hl_ctl resume`: `ACCEPTED`, `RUNNING` at 20000. Volume during the stall: 148 nL (pump 11 185 to 11 333 nL; 20000 uL/h for 2 T is 111 nL, plus the time between the status read and the SIGSTOP). Model and pump agree (11 333 nL). |
| M1, AI rate raise | From the shell (`hl_ctl rate N ai`, source `AI_CONFIRMED`) at basal 20000: `rate 30000 ai` `REJECTED why=11`; `rate 15000 ai` `ACCEPTED`. |
| H2, probe as `ai_t` | `on -T ai_t h2_probe check`: uid 0, gid 0. `shm_open("/holdline_telemetry", O_RDWR)` **SUCCEEDED**, `mmap(PROT_WRITE)` **SUCCEEDED**, `kill(ctl_pid, 0)` **SUCCEEDED**, `kill(ctl_pid, SIGSTOP)` **SUCCEEDED** (SIGCONT 49 us later). Same as the shell type. `ls -l`: the shm is `rw-r-----` root root; QPLMS starts `ai_advisor` as uid 0 (`pidin`). `on -T ai_t -u 1001:1001 ...` and `on -u 1001:1001 ...` (shell type): "Operation not permitted" (no setuid ability under the secure policy), so a per-type uid needs a policy change and an image rebuild: documented as a known limit (rt-design 12d). |
| H2, gateway check | `on -T ai_t h2_probe hijack 6` wrote its own pid into `ctl_pid`. A gateway `stop` in that window: `ok:false errno 1 (EPERM)`, gateway log `refused to connect: pid 4644888 in the shm is not control_loop`. After the probe restored the pid: `stop` `ACCEPTED`. |
| M4, advisor stopped | **Before the fix:** `kill -STOP ai_advisor` for 6 s; a `stop` sent 2 s into it got its reply **4051 ms** later (at SIGCONT), a `profile` 3095 ms; telemetry gap **6.0 s**. **After the fix** (`gateway/adv` thread): same 6 s stop; `stop`, `profile`, `start`, `stop` each answered in **0.9–1.1 ms**; longest telemetry gap 78 ms (240 lines in 12 s). `pidin`: gateway threads 1 and 2, both RR 12. |
| Request lines (Codex Low) | `{"op":"cmd","id":"bad1","kind":"start","value":1000` (no `}`) and `{...} junk`: both `{"t":"error","id":"","msg":"bad json"}`, state stayed `IDLE`; valid lines in the same session answered as before. Final binaries: a valid `stop` line followed by a NUL byte and `junk`: `bad json`. |
| M3, burn cap | `burn_ai` with `"seconds":300`: `ai_advisor: burn on, 2 of 2 threads, SCHED_RR 10, 30 s`; `burn_ai_off` 1 s later stopped it. Final binaries: `burn_ai` without `seconds` also logs `30 s`. |
| AC7 re-check | `occlude`: advisory 1 at 40.6 kPa, slope 5004 Pa/s, 4.1 s after the ramp start; `confirm` with epoch: `STOP` `ACCEPTED`, `RUNNING->IDLE`; the advisory resent with `confirmed:true`. |
| AC2 re-check | `vm-proof-stage6.sh ac2`: 10 kills. Kill to `DEGRADED_SAFE` 5.49–7.93 ms (max **7.93 ms** < T), to `RUNNING` 35.66–38.06 ms, QPLMS restart 3.91–6.00 ms; latched stamps at or after the kill in 10 of 10; errno 9 (`EBADF`). Volume over 42.35 s at 50000 uL/h (the loop's counters started at 57 500 nL): model 588 610 nL, pump 588 609 nL, expected 588 194 nL (+0.07%, the host-timed `infusion_s`; inference), bound 1 176 388 nL. 2 misses since that loop started, both outside the kill windows: tick 4757 (9.4 ms late, before the AC2 run) and tick 5666 (5.5 ms late, 0.9 s after the infusion start, before the first kill). Wake stalls (inference). |
| AC3 runs | `vm-proof-stage6.sh run <ip> LABEL burn_ai`, three runs. **a** (binaries before the reviewer fixes; same state machine): window 3553 ticks, **0 misses**; lateness mean 1307 us, max 2412 us; trace 3387 ticks, 0 `DEADLINE_MISS`; READY to RUNNING max 168 us; burners 48.9% + 48.8% of CPU 1; `gateway/adv` on CPU 0 only; telemetry longest gap 66 ms. Its raw files were overwritten by run b (same label). **b** (final binaries, `stage6_preship_ac3b*`): **2 misses** in 3540 window ticks (2 skipped ticks: `misses=2 skipped=2`; the late wake itself finished inside D). Inside the 34 s trace (the whole burn): 0 `DEADLINE_MISS`, max lateness 3.68 ms. The miss was a single **23.5 ms wake** at tick 3961, about 2 s after the burn ended and after the trace stopped. It latched **ALARM `STALL`** (alarms 0x40, rate 0; the H1 rule; rt-design 12d trade-off). **c** (final binaries, `stage6_preship_ac3c*`): window 3536 ticks, **0 misses**, max lateness 2.50 ms, state `RUNNING` at the end; trace 0 `DEADLINE_MISS`, READY to RUNNING max 106 us; burners 48.9% + 48.8%; telemetry longest gap 57 ms. |

Final binaries (after the reviewer fixes: RR burn default, NUL check, `-t` bound): `cksum` on the VM matches `build/qnx/stage3`, all six components `STARTED`; the H1 sequence above repeated with the same result (ALARM 0x40, no restart, RESUME to `RUNNING`), and M1 again `why=11`. AC2 was not re-run on the final binaries (the state machine did not change after it).

Not verified: the dashboard's new alarm name "loop stall" (bit 0x40) was checked only by its unit test, not in the browser against the live VM.

### H1 rule "100 ms for basal" (2026-12-03, second commit)
Owner decision after AC3 run b (rt-design 12d): a drug that is not `stop_on_fault` latches ALARM `STALL` only for a tick gap above `HL_STALL_LATCH_NS` = 100 ms; a `stop_on_fault` drug latches on any stall past the expiry. Every stall is counted: `stall_count` in the telemetry shm, `stalls` in the gateway JSON, `stalls=` in `hl_ctl status`, and on the dashboard next to the miss counts. Same image, IP .131, host on AC. Raw: `docs/traces/preship_h1_rule.txt`, `preship_ac2_rule.txt`, `stage6_preship_ac3d*`.

| Check | Result |
|---|---|
| Build and tests | `qcc -Werror` clean with CHAOS=1 and CHAOS=0; host tests 10 027 495 checks, 0 failed (the random test now checks the stall count on every tick and saw the short, non-latching case); dashboard 36/36 and `tsc` clean; bridge 18/18. Deployed binaries match `build/qnx/stage3` (`cksum`), all six `STARTED`. |
| 1 s SIGSTOP, SYN-A (basal) | pump `cur_rate_ulh=0 flags=0x1` during the stop; after SIGCONT `ALARM alarms=0x40 rate 0`, `stalls=1`; RESUME to `RUNNING` 20000. |
| 1 s SIGSTOP, SYN-B (`stop_on_fault`) | same: `ALARM alarms=0x40`, `stalls=2`; RESUME to `RUNNING` 10000. |
| Short stops, SYN-A | 5 x (`kill -STOP`, `sleep 0.05`, `kill -CONT`): wakes 46–58 ms late (log), so gaps of about 56–68 ms. No alarm, state `RUNNING` 20000 throughout, `stalls` 2 -> 7. |
| AC2 | 10 kills: kill to `DEGRADED_SAFE` 1.73–6.74 ms (max **6.74 ms**), to `RUNNING` 32.0–36.5 ms, restart 2.5–5.0 ms, latched stamps at or after the kill 10/10, `EBADF`. Volume over the infusion (counters started at 50 888 nL): model 587 500 nL, pump about 587 498 nL, expected 587 504 nL. 2 misses during the run (wakes 10.3 and 10.1 ms late); both gaps stayed inside the 20 ms expiry, `stalls` unchanged. |
| AC3, one run (`preship_ac3d`) | window 3541 ticks, **2 misses** (1 skipped), state `RUNNING` at the end, `stalls=0`. Trace: 1 `DEADLINE_MISS` event, 2 ticks over 5 ms late, both about 6.8 s after the infusion start. While the loop was late, CPU 1 was held by `control_loop/idle` (98.3%) and the kernel clock thread, not by the burners: a VM wake stall, not the AI. The two wakes (ticks 681 and 683) were **19.87 ms** apart (trace timestamps), inside the 20 ms expiry, so the pump never expired and no stall was counted (correct). Rest of the run: lateness p99 1.46 ms, READY to RUNNING max 122 us, burners 48.9% + 48.8% of CPU 1, telemetry longest gap 57 ms. |

Lateness of tick 683 (corrected after the Antigravity review): the 14.16 ms is right. `hl_jitter_wake` (`common/jitter.c`) measures lateness against the tick after the last one handled (`e_682`, because tick 681 was the last), and numbers the wake `682 + skipped` = 683. Tick 681 woke 4.29 ms late and re-armed the timer onto the grid (`control_loop.c`, next pulse at `e_682`). The next wake came 19.87 ms after tick 681's wake, so it was at `e_681 + 24.16 ms` = `e_682 + 14.16 ms`. That counts tick 682 as skipped and the wake as tick 683. An earlier version of this note guessed that `jitter.c` over-states lateness after a re-arm; that guess was wrong.

Not verified: the dashboard text "N pump-expiry stalls" in the browser (unit-tested parse only).

### Antigravity review fixes (2026-12-03, third commit)
Review: `.handoff/2026-12-03-preship-fixes-review-return.md` (findings 1-8 on f0788ab..652cbe2). Fixed in code: 1 (pump flags) and 4 (request ids); docs: 6, 7, 8; known limits: 2, 3, 5 (rt-design 12d). Same image, IP .131, host on AC; deployed binaries match `build/qnx/stage3` (`cksum`), all six `STARTED`. Raw: `docs/traces/preship_review2_checks.txt`, `preship_ac2_final.txt`, `stage6_preship_ac3e*`.

| Check | Result |
|---|---|
| Build and tests | `qcc -Werror` clean with CHAOS=1 and CHAOS=0; host tests 10 027 503 checks, 0 failed; dashboard 36/36 and `tsc` clean; bridge 18/18. |
| Finding 1, pump flags | `s3_probe pumpflags` with `control_loop` stopped (IDLE, so no stall): a SET that expires at once replies `flags=0x1` and the next SET `0x0`; a SET with cap 0 replies `0x2`, the next `0x0`; a command that expires while idle: two GETs both show `0x1` (GET does not clear), the next SET reports `0x1` once, the one after `0x0`. **PASS.** |
| Finding 4, request ids | A 30-character `id` and a numeric `id`: `{"t":"error","id":"","msg":"bad request id"}`, no command run (the loop log shows only the accepted ones). A 23-character `id` and a request without `id`: `ACCEPTED` as before. |
| AC2 | 10 kills: kill to `DEGRADED_SAFE` 1.81-7.92 ms (max **7.92 ms**), to `RUNNING` 31.8-38.3 ms, restart 2.67-5.45 ms, latched stamps at or after the kill 10/10. Volume (loop counters from 0): model 588 611 nL, pump 588 610 nL, expected 588 196 nL. 1 miss in the run: tick 5059 woke 11.7 ms late; it was counted as a stall (`stalls=1`, a gap of about 21.7 ms past the 20 ms expiry), did not latch (basal, under 100 ms), and the infusion stayed `RUNNING`: the new rule working as decided. The other misses since that loop started were the startup (ticks 9 and 54) and the deliberate stop of the `pumpflags` probe (tick 1171). |
| AC3, run e (final binaries) | window 3539 ticks, **0 misses**, `stalls=0`, state `RUNNING`; lateness mean 1093 us, max 1776 us since the loop start; trace 0 `DEADLINE_MISS`, 0 ticks over 5 ms late, READY to RUNNING max 90 us; burners 49.0% + 49.0% of CPU 1; no HoldLine thread on CPU 0 that should not be; telemetry longest gap 59 ms. One run was needed. |

## Stage 7: dashboard check and AC3 screenshot (2026-12-03)
Same image and binaries as the Antigravity review fixes (8c2b823), IP 192.168.195.131 (`scripts/vm-wait.sh`), host on AC (`BatteryStatus` 2). Bridge from `.claude/launch.json`; the Vite server on 5180 was already running from Stage 6. All numbers are "measured in this VM".

| Check | Result |
|---|---|
| Alarm 0x40 in the browser | SYN-A RUNNING 20 mL/h from the dashboard, then `kill -STOP` of `control_loop` for 0.3 s over ssh, then `kill -CONT`. `hl_ctl status`: `ALARM alarms=0x40 rate_ulh=0 stalls=1` (lateness 296 812 us). The dashboard showed **"alarm: loop stall"** under the ALARM badge and **"1 pump-expiry stalls"** next to the miss counts. Resume on the dashboard: `Resume: ACCEPTED 20.0 mL/h`, RUNNING. This closes the two "Not verified" notes above (alarm name and stall text in the browser). |
| AC3 screenshot | Headless Edge over the DevTools protocol at 1920x1080 (the pane's capture is smaller), page script clicks Load, Start, Reset window, Saturate AI CPU. Screenshot about 10 s into the 30 s RR burn: `docs/screenshots/stage7_ac3_dashboard_burn_1920.jpg`, "0 missed deadlines in 1530 ticks in window", RUNNING 20 mL/h. The loop's miss counter was 40 before the infusion start and still 40 after `burn off` (tick 58 490): 0 misses in the whole burn. The "since loop start" figures in the image include the 0.3 s SIGSTOP above. The image shows only the private VM IP. |
| First screenshot attempt (discarded) | Edge was started while the infusion ran. About 1 s after the page load (3 s before the burn), one pump write timed out (`PUMP_FAIL errno=260`, `ETIMEDOUT`, tick 47242, wake 3.1 ms late, work 6.3 ms), the loop latched `ALARM` pump (0x2) and rate 0, with 4 misses at ticks 47242–47277. The burn window itself had 0 misses. On the second attempt Edge started while the loop was IDLE and caused a 12.2 ms wake miss (tick 52856) with no pump flowing. Inference: the browser start's host CPU spike stalls the VM. **For the video: open the browser and let the host settle before starting the infusion.** |
