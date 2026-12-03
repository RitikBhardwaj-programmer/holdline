# Plan: HoldLine build

Spec: `.claude/specs/holdline.md` (approved by the user 2026-11-29). The ACs there define done.
Deadline: 2026-12-16 00:30 IST (2026-12-15 14:00 ET). Target finish: 2026-12-14.

## Goal
A simulated infusion-pump controller on QNX 8.0 in a VM, built to show five guarantees live and in traces:
- isolated drivers (resource managers) that restart on their own (QPLMS),
- a fixed-priority control loop pinned to one core next to an AI advisor that cannot affect it,
- a drug-limit clamp on QNX,
- a security policy that stops the AI from writing the pump,
- a host bedside dashboard with a chaos panel.

## User actions needed (Claude cannot do these: they need your accounts or licences)
1. Create or sign in to a myQNX account and get the free non-commercial **QNX SDP 8.0** licence (QNX Everywhere). Install it with QNX Software Center.
2. Install a hypervisor (open question Q1; VMware Workstation Pro, free for personal use, is my recommendation).
3. Approve downloads as they come up. I will name each file and its source first.

## Stack and new dependencies (need approval, part of this plan)
- QNX side: C17 with `qcc`, the QNX SDP 8.0 libraries only (resmgr, iofunc, secpol, tracelog). No third-party C libraries.
- Host bridge: Node 24 plus the `ws` package (MIT). The browser cannot open raw TCP, so the bridge turns the QNX gateway's TCP link into a WebSocket. This is a small host process; the spec said "no backend except gateway", so this is a stated deviation.
- Dashboard: `vite` + `typescript`, with charts drawn by hand on canvas.

## Files
- `qnx/common/`: `clamp.c`, `state.c` (RUNNING / DEGRADED_SAFE / ALARM), `jitter.c`, `proto.h` (message and pulse codes), `log.c`.
- `qnx/pump_mgr/`, `qnx/sensor_mgr/`: resource managers using `secpol_resmgr_attach()`, with simulated physics.
- `qnx/control_loop/`: timer pulse, `SCHED_FIFO`, `ThreadCtl(_NTO_TCTL_RUNMASK)`, sample deadline check, `TraceEvent()` markers.
- `qnx/ai_advisor/`: rule-based occlusion trend (Q2 Recommended); reads `/dev/sensor` only.
- `qnx/gateway/`: TCP server for telemetry out and operator commands in.
- `qnx/chaos/`: demo-only, built only with `-DHOLDLINE_CHAOS`.
- `qnx/tests/`: unit tests for clamp, state and jitter. Run on the host with MSYS2 gcc (`scripts/test-host.sh`, as spec AC9 says); also built with `qcc` and run on the VM once the SDP exists.
- `system/plms.conf` (QPLMS launcher spec), `system/secpol.txt` (compiled with `secpolcompile`), image build files, `scripts/` (deploy over ssh/scp, trace capture).
- `host/bridge/` (Node, `ws`), `host/dashboard/` (Vite).
- `docs/codelab.md`, `docs/evidence-map.md` (where every QNX API, policy and config lives), `README.md`, `LICENSE` (MIT).

## Stages (each ends with checks green and a commit)
0. **Setup.** `git init` and the folder layout. Install the SDP and hypervisor (user actions above). Build the VM image with `mkqnximage` and confirm ssh/scp from Windows to the VM.
1. **Gates G1–G4 (stop if G1 fails).**
   - G1: hello resource manager and a trivial `secpolcompile` policy.
   - G2: 10 ms loop jitter for 60 s, idle and under load.
   - G3: QPLMS restarts a killed process.
   - G4: linear tracelogger capture opens with thread names.
   - Record the numbers in `docs/vm-notes.md`.
2. **Real-time core design** (most important; silent failure). Write down:
   - priorities and the core mask,
   - pulse codes and the deadline window,
   - the state machine table with every transition,
   - the clamp rules and the "stop on fault" drug flag.

   Then write `qnx/common` and its unit tests (AC9).
3. **Drivers + control loop.** `pump_mgr`, `sensor_mgr`, `control_loop`, heartbeat → DEGRADED_SAFE, and the clamp wired in (AC2, AC5 logic).
4. **QPLMS + secpol + AI + gateway + chaos.**
   - `plms.conf` with `repair = RESTART` and monitors (AC1, AC2).
   - Policy rules: per-process types, `channel connect`, `allow_attach`.
   - The AI's denied open of `/dev/pump`, plus the no-policy contrast (AC6).
   - Advisor with Confirm only (AC7), gateway, chaos actions.
5. **Bridge + dashboard.** Rate chart, period histogram, state and restart badges, clamp log, AI banner, chaos panel, "link lost" (AC8). Check it in the browser pane.
6. **Proof runs.** A 30 s saturation run with 0 missed deadlines (AC3), the equal-priority contrast run (AC4), and traces saved in `docs/traces/` with screenshots.
7. **Ship.**
   - README with the QNX version, target, toolchain and evidence map (AC10).
   - `docs/codelab.md`, published (ask before publishing anywhere).
   - Video script for under 3 minutes (AC11) and Devpost text.
   - Ask before creating the public repo and pushing. The user records the video and submits.

## Progress
- 2026-12-01: licence pending (myQNX profile check, about 2 h). Done before it, out of plan order: repo init and layout; Stage 2 design draft `docs/rt-design.md`; `qnx/common` (clamp, druglib, state, jitter) with host tests (8.4 M checks pass; 25 of 25 hand mutants caught). An independent Opus review found 2 high issues (bolus overshoot on a loop stall; limits sent by the UI), now fixed with a pump command expiry + volume cap (pump_mgr must enforce them in Stage 3) and a drug library on QNX.
- 2026-12-01 (later): Antigravity read-only review (QNX 8.0 doc-cited) applied: per-call `TIMER_ABSTIME` re-arm, thread-pool drivers for the unblock pulse, skip duplicate ticks (`hl_jitter_wake`/`hl_jitter_done`), runmask inherit, lazy driver work, `_Atomic` seqlock + shm rules, only `control_loop` connects to `/dev/pump`, named threads, 2+ contrast burn threads. D1, D3, D4, D5 kept; D2 changed (stop-on-fault drugs wait for RESUME, spec FR2 updated). Code: sliding flap window, lockout kept across profile reload, bolus generation numbers. 9.18 M checks, 30/30 mutants killed. Stage 3 must follow rt-design.md sections 2-4 and 7 exactly. Stage 0 installs and Stage 1 gates are next once the licence arrives.
- 2026-12-02: **Stage 0 and Stage 1 done.** Licence deployed; QSC 2.0.4 + SDP 8.0 at `C:\Users\DELL\qnx800`; VMware Workstation Pro 26H1u1 on Hyper-V; VM built with `mkqnximage --type=vmware` (2 vCPU, 2 GB) at `C:\Users\DELL\qnxvm\holdline`, ssh as root with a VM-only key. Gates G1–G4 all pass (numbers in `docs/vm-notes.md`): 0 misses at T = 10 ms idle and under load (max lateness 2.3 ms), QPLMS restart 1.9–4.5 ms, thread names in traces. Findings that change later stages: the AC4 contrast needs FIFO burners (RR at equal priority gave 0 misses); QPLMS `max_tries` counts every restart; start processes before `tracelogger`; `plms`/`secpolpush` must be added to the image. Next: Stage 3 (drivers + control loop) per the routing card, in a new session at sonnet/medium.
- 2026-12-02 (later): **Stage 3 built and run on the VM** (`qnx/{sensor_mgr,pump_mgr,control_loop}`, `qnx/hl_qnx.h`, `qnx/probes/s3_probe.c`, `scripts/vm-proof-stage3.sh`; numbers in `docs/vm-notes.md`). AC2: 10 of 10 SIGKILLs of `sensor_mgr` reached DEGRADED_SAFE in at most 7.8 ms (T = 10 ms), delivered volume inside the profile bound; SYN-B waits for RESUME (D2 holds). AC5: unsafe rate and bolus clamped and logged, bolus delivered exactly the clamped size. **60 s run with 0 misses is only partly met:** 0 misses in 2 of 6 quiet runs, otherwise 1–2 misses, every one a 5–9 ms wake stall of the VM (work time under 100 us); needs an owner decision (see vm-notes). Findings that changed the code: `iofunc_unblock_default` does not unblock a timed-out client (custom `hl_io_unblock` used); a VM stall left a 5–8 ms timer phase shift (loop now re-arms the timer on the grid); restarted driver resets its sequence (check now per connection); idle vCPU wake stalls (optional FIFO 1 spinner `-i`). Open: a hung (SIGSTOP) driver blocks the loop for as long as it hangs (pump expiry still stops the pump); busy-server boost not isolated; the 0.2–1 ms floor (ClockPeriod is 1000 us and cannot be set). Next: independent review of the C diff, then Stage 4.
- 2026-12-02 (review round 1): Antigravity review findings F1–F8 of the Stage 3 code fixed (pump remainder lost per SET, open() second hop documented as a limit, MsgInfo-guarded unblock, devctl length and write checks, stale tick pulse epoch, state-change logging, shm init and size checks, pump_step failure handling). Re-run on the VM: pump total matches the model (333 369 vs 333 402 nL for 333 333 expected), low-rate test passes (277 nL = 277 nL), 10 kills reached DEGRADED_SAFE in at most 9.86 ms (T = 10 ms, small margin), clamp proof unchanged, SYN-B waits for RESUME. 60 s run: 8 misses this time, all wake stalls; D and the stall handling untouched, the owner decision is still open. Findings 9–11 not done.

- 2026-12-02 (Stage 4): **QPLMS + secpol + `ai_advisor` + `gateway` + `chaos` built and proven on the VM** (code in `qnx/{ai_advisor,gateway,chaos}`, `qnx/hl_rm.h`; config in `system/{plms.conf,secpol.txt,mkqnximage/}`; protocol in `docs/protocol.md`; numbers in `docs/vm-notes.md` "Stage 4"; decisions in `docs/rt-design.md` 12b). Met: AC1 (a cold boot of the `--secpol=secure` image starts all six components under QPLMS, each as its own type); AC2 restart (10 of 10 SIGKILLs: QPLMS restart 4.1–7.1 ms, kill to DEGRADED_SAFE max 9.87 ms, volume inside the bound); AC6 (`open(/dev/pump, O_WRONLY)` is `EPERM` under the policy and succeeds for the same binary under another type and on the no-policy image); AC7 (advisory reaches TCP, only Confirm makes a STOP, an unconfirmed one changes nothing); AC8 (client closed mid-infusion, infusion unchanged); Stage 3 proofs a, b, c, d re-run under QPLMS + policy; gateway telemetry 20 Hz and commands from the Windows host. Findings that changed the plan: `develop`/`open` secpol never deny (only `secure` does; policy built from secpolgenerate output); a VMware snapshot does not survive a mkqnximage rebuild; `plmsctrl shutdown` leaves the processes running; QPLMS `args` is one string and `stdout` does not load. **Host was on battery** (user away): 1 miss in 60 s and 5 in 5028 ticks, all wake stalls; the AC3 smoke (30 s AI burn) had 0 misses, but its no-burn baseline had 2, so Stage 6 needs the quiet host. Open: QPLMS heartbeat not proven (off), hung-driver blocking, Stage 3 review finding 11. Next: independent review of the C diff, then Stage 5 (Node bridge, dashboard).
- 2026-12-02 (Stage 4 review): **8 findings of the independent Opus review fixed and re-proved on the VM** (numbers in `docs/vm-notes.md` "Review fixes", decisions in `docs/rt-design.md` 12b item 12). Chaos hooks only with `-DHOLDLINE_CHAOS` plus a caller check (CHAOS=0 and CHAOS=1 both build; CHAOS=0 hooks answer ENOTTY); `burn_ai_fifo` hang confirmed and fixed (reply first, starter thread, self-stopping FIFO burn); gateway `stale` flag and `ready` cleared on exit; advisory `epoch`; stricter gateway parsing; chaos thread pool with timeouts. AC2 re-run: restart 4.4-9.9 ms, kill to DEGRADED_SAFE max 10.24 ms (battery host, 3 misses). Open: FIFO 50 burn stalls the gateway's TCP (starved network threads, inference); heartbeats; hung driver.
- 2026-12-02 (Stage 5): **Host bridge + bedside dashboard built and checked against the live VM** (`host/bridge`: Node 24 + `ws`, WebSocket 127.0.0.1:8790, one gateway connection per tab; `host/dashboard`: Vite + TypeScript, hand-drawn canvas, port 5180; README "Run the dashboard"; numbers in `docs/vm-notes.md` "Stage 5"; screenshots `docs/screenshots/stage5_*.jpg`). Deps only `ws`, `vite`, `typescript`; tests with `node:test` (bridge 14, dashboard 34). Independent Opus review: fixed Confirm shown before QNX answered, old advisory kept after link loss, timing window after a loop restart, bridge origin/size/backpressure limits, histogram label offset; the restart-card findings are solved by the latched telemetry fields below. From the dashboard with no terminal: start, unsafe bolus CLAMPED 20 -> 5 mL (AC5), AI pump write REFUSED EPERM (AC6), advisory -> Confirm -> STOP and Reject -> no command (AC7), bridge stopped -> LINK LOST while the VM kept infusing (AC8), RR AI burn 0 misses in 1000 ticks (smoke). **AC2/AC11 gap closed (owner decision: latched fields):** with SYN-A the kill-to-RUNNING episode (about 35 ms) falls between two 50 ms telemetry samples, so `control_loop` now latches DEGRADED_SAFE entries/times, the return to RUNNING, sensor failures and errno in the telemetry snapshot, and `chaos` reports the kill time and when a new `sensor_mgr` pid serves `/dev/sensor`. The dashboard badge shows kill -> DEGRADED_SAFE 3.6-6.4 ms, -> RUNNING 33.3-36.5 ms, restart 3.9-4.6 ms (QNX clock, measured in this VM; `docs/vm-notes.md` "Latched fault events", screenshot `stage5_syna_kill_latched.jpg`). Deployed to the running VM, image not rebuilt (Stage 6 rebuild picks them up). Gateway quirk: `dismiss` sets `confirmed:true` (dashboard handles it). Preview: the workspace `.claude/launch.json` could not be edited from this session, so the servers ran as background shells; `holdline/.claude/launch.json` has the entries for a session opened in the repo.
- 2026-12-03 (Stage 5 review fixes, Antigravity review `.handoff/2026-12-02-stage5-review-return.md`): requests can no longer queue during a stall (dashboard refuses and disables request buttons while the link is lost; bridge refuses with `gateway silent` after 500 ms without a gateway line; the leftover window is in `docs/protocol.md`); `control_loop` stamps fault times after `sensor_step`, so a kill between wake and read is no longer dropped (built with `qcc -Werror` CHAOS=1/0, **not deployed**: the VM still runs the 3093155 loop until Stage 6); request limit 510 bytes of JSON + newline; oversize gateway line dropped also when its newline is in the same chunk; backoff reset only after the first gateway line; `lastTelAt` cleared on WebSocket loss; real gateway port in the pill; `pending` only for sent requests. Tests: bridge 18, dashboard 36, host 9180924 checks. Deferred: summary text for DEGRADED_SAFE -> ALARM -> RESUME -> RUNNING, the ~50 ms "loop saw no sensor failure" flash after the kill reply, `gateway.c` `poll_advisor` id 0 after an advisor restart, hard-coded "STOP" strings.
- 2026-12-03 (Stage 6): **Proof runs done on a rebuilt secure image (ac47cd0 binaries, CHAOS=1), host on AC** (numbers in `docs/vm-notes.md` "Stage 6", evidence `docs/traces/stage6_*`, runner `scripts/vm-proof-stage6.sh` + `stage6_client.py` + `stage6_trace.py`, screenshot `docs/screenshots/stage6_ac3_dashboard_burn.jpg`). AC1: six components STARTED under QPLMS with their types, VM binaries = build cksums. AC2 re-check: 10 of 10 kills, kill -> DEGRADED_SAFE 0.41–8.68 ms, -> RUNNING 30.5–39.1 ms, restart 2.5–4.7 ms, latched times never before the kill. **AC3 met:** 3 of 3 runs of a 30 s 2 x RR 10 burn on CPU 1 (burners held ~98% of the core) with 0 misses in ~3540 window ticks each, trace max lateness 1.6/4.0/2.3 ms, loop READY -> RUNNING max 124 us; baseline 0 misses; thread names in the traces. **AC4 met:** loop at the AI's priority (`-p 10`, decision rt-design 12c): 3000 misses in 3424 ticks, max 11.1 ms; trace: burners held CPU 1 for 98% of the late time, READY -> RUNNING mean 6.9 ms; the loop failed safe (pump timeout -> ALARM, rate 0). Config changes: `control_loop -T` in `plms.conf`, secpol type `trace_t` for `tracelogger` (the secure image refused tracing; the policy is immutable, so the image was rebuilt twice). Not done: the FIFO 50 burn contrast was not re-run; raw `.kev` (3.3–3.6 MB each) not committed. Next: Stage 7 (ship).
- 2026-12-03 (pre-ship fixes): **Opus + Codex + Antigravity reviews fixed in `f0788ab`, `652cbe2`, `8c2b823`** (details rt-design 12d, vm-notes "Pre-ship fixes"). H1 loop stall now latches ALARM `STALL` (0x40): at once for stop_on_fault drugs, after a 100 ms gap for others (owner decision: one VM wake delay must not stop a basal infusion in the demo); every stall counted in telemetry. M1 the AI may only STOP or lower the rate. M3 burns capped at 30 s. M4 a second gateway thread reads the advisor (STOP with a stopped advisor 4051 ms -> 1 ms). L2 pump expiry limit. H2 gateway checks the loop's exe; uid 0 for all processes stays a known limit (needs an image rebuild). Strict JSON lines, long request ids refused, pump flags reported once. Final binaries (measured in this VM): AC2 10/10, max 7.92 ms; AC3 run e 0 misses, max lateness 1.78 ms. Owner decision: raw `.kev` traces stay local, not committed. Next: Stage 7 (ship).

## Risks
- **G1 fails** (SDP or licence install, VM networking, Windows toolchain). Fallback: QEMU in WSL2, as in QNX's blog. If that fails too, decide with the user.
- **VM jitter too high for 10 ms.** Raise the period, and state the measured numbers honestly.
- **Secpol grammar errors are easy to make.** Mitigation: start from the doc examples, and test denial and allowance separately.
- **QPLMS ignores processes not started by `exec` in its main task.** All processes must be started that way, never through `daemon()`.
- **Overlap with Lockout (due Dec 12) and HackOdisha (Dec 11–13).** Plan: Stage 0–1 by Dec 1 (so the VM risk shows early), Stages 2–4 Dec 2–8, Stage 5 Dec 9–10, Stages 6–7 Dec 13–14. Cut first: the codelab page, then the contrast-run polish.

## Verification
- Unit tests on the VM (`qnx/tests`), `qcc` builds with `-Wall -Werror`.
- Scripted chaos runs with log checks for AC2–AC8.
- Trace files for AC3 and AC4.
- At the end, go through AC1–AC11 one by one.

## Routing card
| Phase | Agent | Model | Effort | Why |
|---|---|---|---|---|
| Setup + gates (Stages 0–1) | main session, with the user in the loop | opus | medium | licences, installs and VM debugging need the user and fast judgement |
| Real-time core design (Stage 2 design) | main session | opus | high | priorities, deadlines and safety states fail silently |
| Build Stages 2–5 from the design | new session from this plan | sonnet | medium | clear spec, C and terminal work, failures are loud (tests, logs) |
| Dashboard UI (Stage 5) | Antigravity (optional) | n/a | n/a | separate module with a short brief, outside the Claude quota |
| Review of the C diff before ship | subagent + Codex `exec -s read-only` | opus / n/a | high | concurrency and safety logic: two independent sets of eyes |
Codex handoffs: read-only review before Stage 7.
Antigravity handoffs: optional dashboard build (Stage 5).
Switch needed: build in a new session at sonnet/medium after the Stage 2 design.
