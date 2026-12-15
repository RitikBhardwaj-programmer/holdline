# Devpost submission text: HoldLine

Paste-ready text for the Devpost form. Every timing number is measured in a QNX 8.0 VM on a Windows laptop (VMware), and is labelled that way. Source of each number: `docs/vm-notes.md`.

**Tagline:** A simulated infusion-pump controller where QNX 8.0, not luck, keeps the dose safe when software fails.

**Category:** Robotics & Medical.

---

## Inspiration
An infusion pump runs for hours next to a patient. Its software has to keep the prescribed rate when a driver crashes, and it must never let a convenience feature give an unsafe dose. Pumps now gain features such as remote screens and AI advice. Each new feature is a new way for the safety-critical part to be delayed or bypassed. We wanted to see how far the operating system itself can enforce the safety rules, so that they do not depend on every feature being bug-free. QNX 8.0 gives exactly the tools for that: priority scheduling, resource managers, a process lifecycle manager and a security policy.

## What it does
HoldLine is a simulated infusion-pump controller on QNX SDP 8.0 with a bedside dashboard. It is a simulation, not a medical device, and the drug profiles are synthetic.

- A control loop runs every 10 ms and commands a simulated pump. It reads a simulated flow and pressure sensor.
- If the sensor driver dies, the loop goes to a safe state at the next tick, QPLMS restarts the driver, and the loop recovers on its own.
- Every command, from the nurse, the dashboard or the AI, passes a drug-limit clamp on QNX. An unsafe bolus is cut to the profile maximum.
- An AI advisor watches the pressure trend and suggests a stop when it sees a possible line blockage. It can only advise: a command needs a nurse's Confirm, and the AI may only stop or lower the rate.
- The AI process cannot open the pump at all. The QNX security policy refuses it.
- A chaos panel on the dashboard breaks things on purpose: kill the sensor driver, saturate the AI's CPU, request an unsafe bolus, make the AI try to write the pump.

## How we built it with QNX
- **Six processes** on QNX 8.0 in an x86_64 VMware VM: `sensor_mgr` and `pump_mgr` (resource managers at `/dev/sensor` and `/dev/pump`), `control_loop`, `ai_advisor` (serves `/dev/advisor`), `gateway` (TCP link to the host) and `chaos` (demo-only, compiled in with a build flag).
- **Real-time loop:** `SCHED_FIFO` priority 50, a `CLOCK_MONOTONIC` timer that delivers a pulse every 10 ms, a channel with `_NTO_CHF_FIXED_PRIORITY`, and `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT)` to pin the loop, the drivers and the AI to the same core on purpose. Every driver call has a `timer_timeout()` budget, and the drivers answer the unblock pulse, so a hung call cannot hold the loop.
- **Fail-safe pump:** every pump command carries an expiry. If the loop stalls, the pump stops on its own after two periods.
- **QPLMS** starts all six processes at boot, each with its own secpol type, and restarts any that dies.
- **secpol** (`--secpol=secure`): each process has its own type. Only `control_loop` may connect to the pump. The AI may connect only to the sensor. Drivers attach their paths with `secpol_resmgr_attach()`.
- **Tracing:** `TraceEvent()` markers in every tick, and `tracelogger` in linear mode around each 30 s proof run, with named threads (`control_loop/tick`, `ai/burn-1`, ...).
- **Telemetry** goes through shared memory with a sequence lock, so the loop never waits for a reader.
- **Host side:** a small Node bridge turns the gateway's TCP JSON lines into a WebSocket, and a Vite + TypeScript dashboard draws the charts on a canvas. The host keeps no infusion state.
- The safety logic (clamp, state machine, jitter statistics) is pure C17 in `qnx/common`, built by `qcc` for QNX and by gcc for the host unit tests.

## Challenges we ran into
- **VM timing.** VMware on a Hyper-V host adds wake stalls. On battery power we saw stalls of 6–14 ms. On AC power with the minimum processor state at 100%, 5 of 5 runs of 60 s had 0 misses (measured in this VM). We state every timing number as "measured in this VM", never as a guarantee.
- **A 30 ms episode between 50 ms frames.** A sensor kill and full recovery took about 35 ms, shorter than one telemetry frame, so the dashboard never saw it. We made the loop latch the fault times on QNX, using the VM's own clock.
- **`timer_timeout()` does not free a client by itself.** With the default unblock handler, a timed-out call stayed blocked until the driver replied. A custom unblock handler that replies `ETIMEDOUT` fixed it.
- **A secure policy for a whole system.** `develop` and `open` modes never deny. We generated a full system policy, replaced the HoldLine parts with hand-written least-privilege rules, and rebuilt the image with `--secpol=secure`. The policy cannot be changed at run time, so tracing needed its own type and an image rebuild.
- **Choosing a stall rule.** After a loop stall the pump has already stopped on its own expiry. We latch an alarm at once for stop-on-fault drugs, and after a 100 ms gap for basal drugs, so a single VM wake delay does not stop a basal infusion.

## Accomplishments that we're proud of
All numbers are measured in this VM, in the proof runs recorded in `docs/vm-notes.md`. The demo video shows separate live runs on a noisier host: 1 missed deadline in 3505 ticks during the AI burn, and a 12.6 ms driver restart with RUNNING again after 30.5 ms.
- **AI saturating the loop's core for 30 s: 0 missed deadlines.** The trace shows the two burn threads holding about 98% of the core, and the loop running within about 0.1 ms of becoming ready (at most 0.17 ms in the reported runs). Final build: 0 misses in 3539 ticks.
- **The contrast run proves it is the design.** The same burn with the loop at the AI's priority gave 3000 misses in 3424 ticks, and the pump stopped safely.
- **Sensor driver killed 10 times:** safe state at the next tick in at most 7.92 ms (period 10 ms), restart by QPLMS in 2.67–5.45 ms, back to RUNNING in 31.8–38.3 ms. The model and the pump agree on the delivered volume within 1 nL.
- **The AI's attempt to open the pump is refused with `EPERM`** under the policy, and the same binary succeeds without it.
- **A 20 mL unsafe bolus becomes 5 mL** on QNX, and the clamp is logged.
- **A dashboard disconnect changes nothing:** the infusion kept running at the same rate.
- Host unit tests: over 10 million checks on the clamp, the state machine (including 200 random runs with faults and stalls) and the jitter statistics.
- Independent code reviews before shipping, with the open findings listed honestly in the README.

## What we learned
- On QNX, "the AI cannot touch the pump" is one line in a security policy that the kernel enforces, not a code review promise.
- Priority alone is not enough: every thread must be pinned before it is created, every blocking call needs a time budget, and the drivers must be able to answer an unblock.
- A process manager that restarts drivers in milliseconds changes the design: the loop has to recover from a short fault, not only detect it.
- Measuring in a VM is honest only with the host conditions written down.

## What's next for HoldLine
- Give each process its own non-root user ID, so the policy also closes the shared memory and signals to the AI (today all processes run as root; a known limit).
- Cap the AI's scheduling priority in the policy.
- Prove the QPLMS heartbeat (watchdog) for hung, not only dead, drivers.
- Run on real hardware with a hardware timer, and measure again.
- Authentication for the gateway, and a release build without the chaos hooks.

## Built with
QNX SDP 8.0, QNX Neutrino RTOS, QPLMS, secpol, tracelogger, qcc (GCC), C17, VMware Workstation, Node.js, ws, Vite, TypeScript, HTML canvas, Python.

## Links
- Repository: https://github.com/RitikBhardwaj-programmer/holdline
- Video: https://youtu.be/vUVEdxhlSis
- Codelab: https://github.com/RitikBhardwaj-programmer/holdline/blob/main/docs/codelab.md
