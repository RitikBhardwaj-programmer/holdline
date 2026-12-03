# HoldLine demo video script (AC11)

Target length: **2:45** (hard limit: under 3:00). Everything happens on the bedside dashboard. No terminal is shown. The QNX VM runs in the background; the dashboard talks to it through the bridge.

Must show (spec AC11): **AC2** sensor kill and recovery, **AC3** AI burn with 0 misses and the histograms, **AC5** unsafe bolus clamped, **AC6** AI pump write refused with `EPERM`. AC7 (advisory, Confirm) is an optional extra if time allows.

## Before you record
- **Host conditions** (`docs/vm-notes.md`): laptop on AC power, minimum processor state 100%, other heavy apps closed. On battery the VM shows wake stalls, and the miss counter may move.
- **Open the browser first and wait about 15 s before you start the infusion.** In the Stage 7 check, a browser start during an infusion stalled the VM long enough for one pump write to time out, and the loop went to `ALARM` pump (it fails safe, but it spoils the take). See `docs/vm-notes.md` "Stage 7".
- Boot the VM, run `sh scripts/vm-wait.sh`, start the bridge (`--ip <vm-ip>`) and the dashboard. Load http://127.0.0.1:5180 and check the pill in the top right says "live · gateway ...".
- Start each take from a clean state: state `IDLE` or `RUNNING`, no alarm. If the loop's "since loop start" numbers show earlier tests, that is fine; the window numbers are what you point at.
- Rehearse once. QPLMS `max_tries` is 100000, so kills during rehearsals are no problem.

## Recording tips
- **Window:** browser at **1920x1080** (full screen, browser zoom 100%). The dashboard fits on one screen with no scrolling at 1920x1080 and 1440x810 (`docs/vm-notes.md` Stage 5). Record at 1080p, 30 fps.
- **Zoom in the editor, not in the browser.** Plan these zooms (crop and scale to about 150–200%):
  - top-left: "Loop state" badge and the "Sensor kill → recovery" card (AC2);
  - bottom: "Control loop timing" panel with "Missed deadlines" and both histograms (AC3);
  - right: "Events" list (AC5, AC6) and the "AI tries to write the pump" result;
  - right top: "AI advisor" panel (AC7).
- Keep the mouse still while a number is on screen. Move it away from the values you talk about.
- Record the voice separately if you can, and cut the video to the voice. Spoken lines below are about 150 words per minute.
- Say "measured in this VM" for timing. Never say "guaranteed".

## Shot list
| # | Time | Shot | Proves |
|---|---|---|---|
| 1 | 0:00–0:15 | Full dashboard, simulation badge | intro |
| 2 | 0:15–0:30 | Load SYN-A, Start 20 mL/h | running infusion |
| 3 | 0:30–1:10 | Reset window, Saturate AI CPU, timing panel | AC3 |
| 4 | 1:10–1:40 | Kill /dev/sensor, recovery card | AC2 |
| 5 | 1:40–1:58 | Command unsafe bolus, Events | AC5 |
| 6 | 1:58–2:15 | AI tries to write the pump | AC6 |
| 7 | 2:15–2:35 | Occlusion ramp, advisory, Confirm STOP (optional) | AC7 |
| 8 | 2:35–2:45 | Full dashboard, closing line | wrap-up |

If a take runs long, cut shot 7 first.

## Shots

### Shot 1 — 0:00–0:15 — intro
- **Dashboard action:** none. The infusion is `IDLE`.
- **On screen:** the full dashboard. Header "HoldLine · infusion controller on QNX 8.0", the yellow "SIMULATION — not a medical device" badge, the green "live · gateway" pill.
- **Spoken:** "This is HoldLine, a simulated infusion-pump controller on QNX 8.0. It is a simulation, not a medical device. The point: when parts of the software fail or misbehave, QNX itself keeps the pump safe."

### Shot 2 — 0:15–0:30 — start an infusion
- **Dashboard action:** Profile "SYN-A basal", click **Load**. Rate 20, click **Start**.
- **On screen:** Events show "Load SYN-A basal: ACCEPTED 1" and "Start: ACCEPTED 20.0 mL/h". Loop state turns green **RUNNING**, rate 20.0 mL/h, the rate chart steps up.
- **Spoken:** "I load a synthetic drug profile and start 20 millilitres per hour. The limits live on QNX: this screen only sends requests and shows what the control loop applied."

### Shot 3 — 0:30–1:10 — AC3: the AI saturates the loop's core
- **Dashboard action:** click **Reset window**, then **Saturate AI CPU** (SCHED_RR 10, 30 s). Zoom to the "Control loop timing" panel.
- **On screen:** Events "Saturate AI CPU (RR, 30 s) requested". "Missed deadlines **0** in N ticks in window", N growing by about 100 per second. The period histogram stays centred on 10 ms; the wake-lateness histogram stays under about 1–2 ms. Loop state stays **RUNNING**.
- **Spoken:** "Now the AI process burns 100 percent of CPU 1, the same core as the control loop, for 30 seconds. The loop is SCHED_FIFO priority 50 with a 10 millisecond timer pulse; the AI is priority 10. QNX's priority scheduling means the loop still wakes on time: zero missed deadlines, measured in this VM. A kernel trace of the same run shows the burn threads holding 98 percent of the core, and the loop running within a fraction of a millisecond of becoming ready. With the loop at the AI's priority, the same burn causes thousands of misses."
- **Note:** the burn stops by itself after 30 s. Wait until Events show the burn ended before shot 4, or keep talking over the tail of it.

### Shot 4 — 1:10–1:40 — AC2: kill the sensor driver
- **Dashboard action:** click **Kill /dev/sensor** (SIGKILL sensor_mgr). Zoom to the top-left cards.
- **On screen:** the "Sensor kill → recovery" card shows "RUNNING again in about 30–40 ms" and the line "kill → DEGRADED_SAFE x ms", with the sensor_mgr restart time. Stage 6 values: kill → DEGRADED_SAFE 0.4–8.7 ms, restart 2.5–4.7 ms. Loop state is back to **RUNNING** at 20 mL/h.
- **Spoken:** "Now I kill the sensor driver with SIGKILL. At the next 10 millisecond tick the loop sees the failed read and enters DEGRADED_SAFE: here it took a few milliseconds. QPLMS, QNX's process lifecycle manager, restarts the driver in about 4 milliseconds, and after three good samples the loop is back to RUNNING. The episode is shorter than one telemetry frame, so the loop latches the times on QNX and the screen shows them."
- **Optional, if you want the DEGRADED SAFE badge itself on screen:** Stop infusion, Load "SYN-B potent", Start 10, Kill /dev/sensor. The badge shows **DEGRADED SAFE**, rate 0, and it stays there: a stop-on-fault drug never restarts by itself. Click **Resume** within about 5 s (else it goes to ALARM by design). Adds about 20 s; cut shot 7 to make room.

### Shot 5 — 1:40–1:58 — AC5: unsafe bolus clamped
- **Dashboard action:** click **Command unsafe bolus** (20 mL request). Zoom to Events.
- **On screen:** "Unsafe bolus 20 mL: requested 20.000 mL -> applied 5.000 mL (CLAMPED, above profile maximum)". The rate chart jumps to the bolus rate, 500 mL/h, for about 36 s (5 mL at 500 mL/h), then returns to 20 mL/h.
- **Spoken:** "Someone asks for a 20 millilitre bolus. SYN-A allows 5. The clamp runs inside the control loop on QNX, for every command source, so the pump gets 5, and the clamp is logged."

### Shot 6 — 1:58–2:15 — AC6: the AI tries to write the pump
- **Dashboard action:** click **AI tries to write the pump** (open /dev/pump O_WRONLY).
- **On screen:** the button result "**REFUSED · EPERM**" and the Events line `AI open("/dev/pump", O_WRONLY): REFUSED EPERM (errno 1) by the security policy`.
- **Spoken:** "What if the AI is compromised and tries to drive the pump directly? It runs under its own QNX security policy type. The policy lets it read the sensor and nothing else, so the kernel refuses the open with EPERM. The same binary without the policy succeeds: the policy is what blocks it."

### Shot 7 — 2:15–2:35 — AC7: advice, not commands (optional)
- **Dashboard action:** click **Occlusion ramp**. Wait about 4 s. When the advisory appears, click **Confirm STOP**. Then **Clear occlusion**.
- **On screen:** the "AI advisor" panel shows an occlusion-trend advisory (about 40 kPa, 5 kPa/s, recommends STOP). After Confirm: "Confirm advisory #N (STOP): ACCEPTED" and the state goes to **IDLE**.
- **Spoken:** "The AI can only advise. Here it sees the line pressure rising and suggests a stop. Nothing happens until the nurse confirms, and even then the AI may only stop or lower the rate."
- **Note:** without a Confirm, the loop's own occlusion alarm fires at 80 kPa, about 8 s later. Confirm before that.

### Shot 8 — 2:35–2:45 — close
- **Dashboard action:** none.
- **On screen:** the full dashboard.
- **Spoken:** "Fixed-priority scheduling, resource managers, QPLMS restarts and a security policy: QNX enforces each guarantee, and every number you saw was measured in this VM. The code, traces and build steps are in the repo."

## Upload checklist
- Length under 3:00 (check the exported file).
- No terminal, no ssh window, no personal data on screen. The private VM IP in the pill is fine.
- YouTube title idea: "HoldLine: a self-healing infusion-pump controller on QNX 8.0 (simulation)".
- Put the YouTube link into `docs/devpost.md` and the README AC11 row once it is uploaded.
