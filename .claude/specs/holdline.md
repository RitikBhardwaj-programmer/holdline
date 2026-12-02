# Spec: HoldLine (QNX Global Hackathon 2026)

Status: draft, 2026-11-29. Not approved yet.
Working name: HoldLine. It replaces "DoseGuard", which is B. Braun's ™ drug-library name. A web search found no product called HoldLine, but a real trademark search was not done.
Deadline: 2026-12-15 14:00 ET = 2026-12-16 00:30 IST (qnx.devpost.com/rules, Section 1).
Category: Robotics & Medical. Bonus prize to target: Best Use of QNX-specific Technologies. A project can win only **one** bonus prize, so the codelab is a second chance at a bonus, not a second prize.

## Problem
An infusion pump's software must keep delivering the prescribed rate when parts of it fail. It must also never let a convenience feature, such as an AI advisor or a remote dashboard, command an unsafe dose. On a monolithic design, a driver fault or a busy feature can stall or corrupt the control loop. HoldLine shows a pump controller on QNX 8.0 where the operating system itself enforces these guarantees: isolation, priority, restart and access rules.

Simulation only: no real pump hardware, synthetic drugs and limits, not a medical device.

## Users
- Primary: an embedded or medical-device engineer who judges whether this architecture is credible.
- Shown in the demo: a nurse at a bedside screen (the host dashboard).

## Functional requirements
FR1. **Processes on QNX 8.0 (x86_64 VM).**
- `pump_mgr`: a resource manager at `/dev/pump`, with a simulated motor and a rate command.
- `sensor_mgr`: a resource manager at `/dev/sensor`, with simulated flow and occlusion (line-blockage) pressure.
- `control_loop`: a fixed-period loop driven by a timer pulse, at the highest application priority, `SCHED_FIFO`.
- `ai_advisor`: low priority; reads telemetry and proposes advisories.
- `gateway`: TCP link to the host dashboard (telemetry out, operator commands in).
- `chaos`: demo-only fault injector, compiled in only with a build flag.
FR2. **Heartbeat and degraded mode.**
- `sensor_mgr` must deliver a fresh sample every period. If one deadline window is missed, `control_loop` enters `DEGRADED_SAFE` on the next tick: it holds the last safe rate, or stops for drugs marked "stop on fault", and raises an alarm.
- When samples return and pass checks, the loop goes back to `RUNNING`. Exception (decision D2, 2026-12-01): a drug marked "stop on fault" stays stopped until an operator RESUME.
FR3. **Restart.** QPLMS (`plms`) launches all processes with `repair = RESTART` and a heartbeat monitor for `sensor_mgr` and `pump_mgr`. A killed driver comes back on its own, and the restart time is measured and shown.
FR4. **Drug-limit library (dose error reduction).**
- The dashboard chooses a synthetic drug profile with hard min and max mL/h and a maximum bolus.
- `control_loop` clamps every command (from the operator, the dashboard or the AI) to the profile and logs each clamp.
- Clamping happens on QNX, not in the UI.
FR5. **Least privilege, enforced by QNX security policy.**
- Each process runs as its own non-root type under `secpol`.
- `ai_advisor` may connect only to the telemetry (sensor) channel. A policy rule forbids it from connecting to the `/dev/pump` channel.
- Drivers attach their paths with `secpol_resmgr_attach()`, and `allow_attach` rules permit each path.
- The demo shows the AI's attempt to open `/dev/pump` failing (`EACCES`/`EPERM`) and the denial being logged.
FR6. **AI advisor.**
- A small occlusion-trend model or rule set proposes advisories, for example "pressure rising, possible occlusion, suggest pause".
- Advisories appear on the dashboard with Confirm and Reject buttons.
- Only an operator Confirm sends a command, and that command still passes the FR4 clamp.
FR7. **Determinism proof.**
- `control_loop` and `ai_advisor` are pinned to the same CPU core (`ThreadCtl(_NTO_TCTL_RUNMASK)`).
- A chaos action saturates the AI at 100% of that core.
- The loop measures its own period jitter and counts missed deadlines.
- `tracelogger` in linear mode, with a clean start and stop around a 30 s chaos window, captures the proof, including thread names.
FR8. **Contrast run.** The same chaos run with `control_loop` deliberately at the same priority as the AI shows missed deadlines. That shows the guarantee comes from the design, not from luck.
FR9. **Host dashboard (bedside screen, Windows).**
- A live rate chart, loop-period histogram, state badge (RUNNING / DEGRADED_SAFE / ALARM), restart timer badge, clamp events and the AI advisory banner.
- A chaos panel: Kill `/dev/sensor` (SIGKILL), Saturate AI CPU, Command unsafe bolus, AI tries to write the pump.
FR10. **Codelab.** `docs/codelab.md`, also published as a page (URL for the bonus field): "A self-healing resource manager on QNX 8.0 in a VM". It covers writing a resource manager, running it under QPLMS, adding `TraceEvent()` markers, and checking deadlines with `tracelogger`.

## Constraints
- QNX SDP 8.0 under the free non-commercial licence. Target: x86_64 VM (VMware or VirtualBox on Windows, or QEMU in WSL2). No board.
- C for the QNX side. The host dashboard has no backend apart from `gateway`.
- **VM timing caveat:** a VM adds hypervisor jitter. All timing claims are "measured in this VM" with the numbers shown, never "hard real-time guaranteed". The period is chosen with margin (start at 10 ms, tune after gate G2).
- Rules: a public repo with a detectable open-source licence (MIT) in the About section; build and run steps that name the QNX version, target and toolchain; a YouTube video under 3 minutes showing it running on the target; the QNX evidence files named in the description.

## Edge cases
- Sensor killed during a bolus → the bolus stops, the loop goes to DEGRADED_SAFE, no overdose.
- Pump driver killed → the loop alarms and commands nothing until the driver is back and reports a safe state.
- QPLMS reaches `max_tries` → the component goes to FAULT and the dashboard shows a permanent alarm.
- Gateway or dashboard disconnected → the infusion continues on QNX unchanged; the dashboard shows "link lost".
- Invalid or out-of-range command → clamped or refused, and logged.
- AI process hangs or crashes → no effect on the loop; the advisory banner shows "advisor offline".

## Acceptance criteria
- AC1. The system boots in the VM from the repo's build steps, and all processes start under QPLMS.
- AC2. Killing `sensor_mgr` with SIGKILL during an infusion: the loop enters DEGRADED_SAFE at the next tick (at most one period T plus that tick's wake lateness after the kill; the measured times are shown), the driver restarts on its own, and the restart time is shown. The delivered volume stays within the profile's limits (checked from the log).
- AC3. During a 30 s run with the AI saturating the same core, there are 0 missed control deadlines. The trace shows thread names, and the jitter numbers are measured, not assumed.
- AC4. The contrast run (equal priority) shows missed deadlines, and the trace shows why.
- AC5. An unsafe bolus from the dashboard is clamped to the profile maximum by `control_loop`, and the clamp is logged.
- AC6. `ai_advisor`'s attempt to open `/dev/pump` for writing is refused under the security policy. The same binary started without the policy succeeds, which shows the policy is what blocks it.
- AC7. An AI advisory reaches the dashboard, and only Confirm turns it into a command.
- AC8. A dashboard disconnect does not change the infusion.
- AC9. Unit tests on the host cover the clamp, the state machine and the jitter statistics.
- AC10. The repo has an MIT licence, the build and run steps, a QNX evidence map (files, APIs, policy, QPLMS config), and the codelab page.
- AC11. A YouTube video under 3 minutes shows AC2, AC3, AC5 and AC6 from the dashboard, with no terminal needed.

## Out of scope
Real pump hardware, a certified safety case, a networked hospital system, a trained medical model, the QNX Hypervisor.

## Day-1 gates (before the full build)
- G1. QNX 8.0 VM runs on this laptop, with cross-compiling from Windows (or WSL2), a hello resource manager, and `secpolcompile` with a trivial policy.
- G2. Timing: a 10 ms timer-pulse loop in the VM, with jitter measured for 60 s idle and under load. If the jitter is too large, raise the period and record why.
- G3. QPLMS restarts a killed test process, and the restart time is measurable.
- G4. `tracelogger` linear-mode capture opens with thread names (Momentics or the VS Code QNX Toolkit).
If G1 fails: stop and decide with the user (drop QNX, or try QEMU in WSL2).

## Open questions
- Q1. Decided 2026-12-01: VMware Workstation Pro (free for personal use). VirtualBox and QEMU in WSL2 stay as fallbacks.
- Q2. AI advisor: a rule-based trend detector (Recommended; deterministic, easy to verify) or a tiny trained model.
- Q3. Final name after a trademark check.
