# HoldLine

**A simulated infusion-pump controller on QNX SDP 8.0, where the operating system enforces the safety rules.**
Built for the QNX Global Hackathon 2026 (category Robotics & Medical). MIT licence.

**[Watch the demo video (2:45)](https://youtu.be/vUVEdxhlSis)**

> **Safety disclaimer.** HoldLine is a simulation for a hackathon. It is **not a medical device**, it has no certification and no safety case, and it must never control a real pump or a patient's therapy. The drug profiles (SYN-A, SYN-B, SYN-C) are synthetic.

## What it is
An infusion pump must keep the prescribed rate when parts of its software fail. It must also never let a convenience feature, such as an AI advisor or a remote screen, command an unsafe dose. HoldLine splits the controller into six QNX processes. QNX itself enforces the guarantees: the control loop is `SCHED_FIFO` 50 on its own core with a timer pulse every 10 ms; the drivers are resource managers that QPLMS restarts in milliseconds; a secpol policy stops the AI process from even opening the pump; and every command, from any source, passes a drug-limit clamp on QNX. A bedside dashboard on the Windows host shows all of it live, and a chaos panel breaks things on purpose.

Every timing number in this README was **measured in this VM** (VMware on a Windows laptop). They are not a hard real-time guarantee. The raw numbers are in [`docs/vm-notes.md`](docs/vm-notes.md).

## Architecture

```mermaid
flowchart LR
  subgraph VM["QNX SDP 8.0 VM (x86_64, VMware, 2 vCPUs)"]
    PLMS["QPLMS (plms)<br/>starts + restarts all six<br/>secpol type plms_t"]
    subgraph CPU1["CPU 1 (proof core)"]
      LOOP["control_loop<br/>SCHED_FIFO 50, T = 10 ms<br/>timer pulse, clamp, state machine<br/>ctl_t"]
      SENS["sensor_mgr<br/>resource manager<br/>sensor_t"]
      PUMP["pump_mgr<br/>resource manager<br/>pump_t"]
      AI["ai_advisor<br/>SCHED_RR 10, trend rule<br/>ai_t"]
    end
    subgraph CPU0["CPU 0"]
      GW["gateway<br/>RR 12, TCP 9750<br/>gateway_t"]
      CHAOS["chaos (demo only)<br/>chaos_t"]
    end
    DS[/"/dev/sensor"/]
    DP[/"/dev/pump"/]
    DA[/"/dev/advisor"/]
    DC[/"/dev/chaos"/]
    SHM[("shm /holdline_telemetry<br/>seqlock snapshot")]
  end
  subgraph HOST["Windows host"]
    BR["host/bridge<br/>Node, WS 127.0.0.1:8790"]
    DASH["host/dashboard<br/>Vite, port 5180"]
  end
  SENS --- DS
  PUMP --- DP
  AI --- DA
  CHAOS --- DC
  LOOP -->|read sample| DS
  LOOP -->|devctl rate, expiry, cap| DP
  LOOP -->|writes| SHM
  AI -->|read sample| DS
  AI -. "open() refused: EPERM" .-> DP
  GW -->|reads 20 Hz| SHM
  GW -->|reads advisories| DA
  GW -->|commands| LOOP
  GW -->|chaos actions| DC
  CHAOS -->|SIGKILL, pressure ramp| DS
  PLMS -.->|spawn with stype| LOOP
  GW <-->|JSON lines, TCP 9750| BR
  BR <-->|WebSocket| DASH
```

- `control_loop` is the only process that may connect to `/dev/pump` (secpol). The AI only reads `/dev/sensor` and publishes advisories at `/dev/advisor`.
- An advisory becomes a command only after an operator Confirm on the dashboard, and that command still passes the clamp.
- The gateway and the bridge keep no infusion state. If they die, the infusion on QNX goes on unchanged.
- Design: [`docs/rt-design.md`](docs/rt-design.md). Wire protocol: [`docs/protocol.md`](docs/protocol.md). Spec with AC1–AC11: [`.claude/specs/holdline.md`](.claude/specs/holdline.md).

## Platform and requirements
| Item | Value |
|---|---|
| QNX | QNX SDP 8.0 (QNX Software Center 2.0.4, free non-commercial licence). Target reports `QNX holdline 8.0.0`. |
| Target | x86_64 VM made by `mkqnximage --type=vmware`, 2 vCPUs, 2 GB RAM, NAT. Kernel `procnto-smp-instr` (needed by `tracelogger`). |
| Hypervisor | VMware Workstation Pro 26 on Windows 11 (with Hyper-V on: set `vhv.enable = "FALSE"`, see below). |
| Toolchain | `qcc -Vgcc_ntox86_64`, C17 (`-std=gnu17 -Wall -Wextra -Werror`), from Git Bash with `qnxsdp-env.sh` sourced. |
| Host tools | Git Bash, Node 24 (bridge and dashboard), Python 3 (proof clients in `scripts/`), any C17 gcc on `PATH` for the host unit tests (MSYS2 gcc was used), an SSH key for the VM (see below). |

Host gotchas, all from [`docs/vm-notes.md`](docs/vm-notes.md):
- On a Hyper-V host the mkqnximage VMware template does not start until `vhv.enable = "FALSE"` is set in `local/vmware_files/vmware.vmx`. Check it again after every `--clean`.
- `mkqnximage --getip` does not work here. Use `sh scripts/vm-wait.sh`, which tries the VMnet8 DHCP addresses over ssh and prints the IP.
- **The VMware NAT subnet differs between installs.** The scripts default to `192.168.195.128`–`.131` (this laptop). On another host, set `HOLDLINE_VM_IPS` (space-separated list) for `vm-wait.sh`, and pass `--ip <vm-ip>` to the bridge. VMware's DHCP leases are in `C:\ProgramData\VMware\vmnetdhcp.leases`.
- **SSH key.** The image trusts the public key given to `mkqnximage --ssh-ident`. The scripts use the private key `~/.ssh/holdline_vm_ed25519`, or the path in `HOLDLINE_VM_KEY`. Make one with `ssh-keygen -t ed25519 -f ~/.ssh/holdline_vm_ed25519`. After an image rebuild on the same IP, remove the old host key from `~/.ssh/known_hosts`, or ssh fails quietly.
- Timing proofs need a quiet host: laptop on AC power and minimum processor state 100%. On battery the VM shows wake stalls of 6–14 ms.

## Build and run

**1. Build the QNX binaries** (Git Bash):
```
source ~/qnx800/qnxsdp-env.sh
make -C qnx                                        # output build/qnx/stage3/ (chaos hooks on)
make -C qnx CHAOS=0 OUT=../build/qnx/nochaos       # optional: no chaos code at all
```

**2. Make the image** (VM powered off). `install.sh` creates the image folder if needed (default `~/qnxvm/holdline`, or `HOLDLINE_IMG_DIR`; keep it outside the repo), copies the snippets from `system/mkqnximage/` into its `local/snippets/`, and prints the exact `mkqnximage` lines for your paths:
```
sh system/mkqnximage/install.sh [image-folder]
CHAOS=0 sh system/mkqnximage/install.sh [image-folder]   # instead: an image without the chaos hooks (needs the CHAOS=0 build)
```
Then, from **cmd** (not Git Bash), run what it printed:
```
call <sdp>\qnxsdp-env.bat
cd /d <image-folder>
mkqnximage --type=vmware --hostname=holdline --cpu=2 --ram=2G --ssh-ident=<key>.pub --noprompt --secpol=secure --policy=<repo>/system/secpol.txt --clean
```
Run `mkqnximage` inside the image folder, never in the repo (it writes `local/` and `output/` where it runs). `--policy` and `--ssh-ident` need Windows paths such as `C:/Users/<you>/holdline/system/secpol.txt`, because cmd does not understand Git Bash paths like `/c/...`.

The image carries `plms`, the binaries, `system/plms.conf` and the secure policy `system/secpol.txt`. At boot, `post_start.custom` starts QPLMS as type `plms_t`, and QPLMS starts all six processes with their own types. Nothing is started by hand.

**3. Boot and find the VM.** On a Hyper-V host, first check that `<image-folder>/local/vmware_files/vmware.vmx` has `vhv.enable = "FALSE"`. Then open that `vmware.vmx` in VMware Workstation (or run `mkqnximage --run` in the image folder from cmd). Power the VM on (the first boot can take a few minutes), then:
```
sh scripts/vm-wait.sh          # prints e.g. 192.168.195.131
```
To update a running VM without a rebuild: `sh scripts/vm-deploy.sh <vm-ip>`.

**4. Run the dashboard.** The browser cannot open raw TCP, so a small Node bridge turns the gateway's TCP link (port 9750, JSON lines) into a WebSocket. The bridge only forwards what the operator clicked. All limits and safety decisions stay on QNX.
```
cd host/bridge     && npm ci && node src/server.js --ip <vm-ip>
cd host/dashboard  && npm ci && npm run dev
```
Then open http://127.0.0.1:5180. In the Claude desktop app, `.claude/launch.json` has the two servers (`bridge`, `dashboard`).

| Port | What |
|---|---|
| 9750 | QNX `gateway` (TCP, in the VM) |
| 8790 | bridge WebSocket, `127.0.0.1` only (`--ws-port` or `HOLDLINE_BRIDGE_PORT`) |
| 5180 | Vite dev server (`host/dashboard/vite.config.ts`) |

Without `--ip` (or `HOLDLINE_VM_IP`) the bridge tries 192.168.195.128 to .131 in turn. It accepts only the dashboard's own page (ports 5180 and 5181); `--origin` or `HOLDLINE_DASH_ORIGINS` (comma list) changes that.

**5. Tests.**
```
sh scripts/test-host.sh                  # qnx/common unit tests on the host (AC9). Do NOT source qnxsdp-env.sh first.
cd host/bridge && npm test               # node:test
cd host/dashboard && npm test            # node:test
```

**6. Proof runs** (optional, they reproduce the numbers below): `sh scripts/vm-proof-stage6.sh ac1|ac2|run|contrast <vm-ip> ...` from the host. It refuses to run timing proofs on battery. Older stage scripts (`scripts/vm-proof-stage3.sh`, `vm-proof-stage4.sh`) run on the VM. A quick gateway check: `py -3 -I scripts/gw_client.py --seconds 5`.

## QNX evidence map
One row per acceptance criterion of the spec. "Trace" files are in `docs/traces/`, screenshots in `docs/screenshots/`. The raw `.kev` kernel traces (3.3–3.6 MB each) stay local and are not in the repo; the decoded summaries are.

| AC | Claim | QNX feature / API | Source | Config | Result (measured in this VM) | Evidence |
|---|---|---|---|---|---|---|
| AC1 | The system boots from the repo's build and all processes start under QPLMS, each as its own secpol type. | QPLMS (`plms`, `plmsctrl`), `stype` per task, `mkqnximage --secpol=secure` | `system/mkqnximage/install.sh`, `system/mkqnximage/post_start.custom`, `system/mkqnximage/ifs_files.custom` | `system/plms.conf` (six `component` blocks, `stype`); `system/secpol.txt` types `sensor_t`, `pump_t`, `ctl_t`, `ai_t`, `gateway_t`, `chaos_t`, `plms_t` | Cold boot of the final image: all six `STARTED`, each in its own type; VM binaries match the build checksums. | `stage6_ac1.txt`, `stage4_ac1_boot.txt` |
| AC2 | Killing `sensor_mgr` puts the loop in DEGRADED_SAFE at the next tick, QPLMS restarts the driver, and the volume stays inside the profile. | Resource manager (`secpol_resmgr_attach`), QPLMS `repair = "RESTART"`, `timer_timeout()` with a custom unblock handler, `CLOCK_MONOTONIC` latched stamps | `qnx/sensor_mgr/sensor_mgr.c`, `qnx/control_loop/control_loop.c` (`timer_timeout` budgets, latched fault stamps), `qnx/hl_rm.h:27`, `qnx/hl_qnx.h` (`hl_io_unblock`), `qnx/common/state.c`, `qnx/chaos/chaos.c` (`do_kill_sensor`) | `plms.conf` `recovery` task, `max_tries = 100000`; secpol `allow_attach sensor_t` (`secpol.txt:557`) | Final build, 10 of 10 kills: kill -> DEGRADED_SAFE 1.81–7.92 ms (max 7.92 ms, T = 10 ms), -> RUNNING 31.8–38.3 ms, restart 2.67–5.45 ms. Volume: model 588 611 nL, pump 588 610 nL, expected 588 196 nL. | `preship_ac2_final.txt`, `stage6_ac2.txt`, `stage5_syna_kill_latched.jpg`, `stage5_kill_synb_resume.jpg` |
| AC3 | With the AI saturating the loop's core for 30 s, the loop misses no deadline. | `SCHED_FIFO` 50, `ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT)`, `timer_create` + `SIGEV_PULSE_INIT`, `ChannelCreate(_NTO_CHF_FIXED_PRIORITY)`, `TraceEvent()`, `tracelogger` linear mode, `pthread_setname_np` | `qnx/control_loop/control_loop.c` (lines 404, 446, 469–471), `qnx/hl_qnx.h:111` (`hl_pin_inherit`), `qnx/ai_advisor/ai_advisor.c` (burn), `qnx/common/jitter.c`, `scripts/vm-proof-stage6.sh`, `scripts/stage6_trace.py` | `plms.conf` `control_loop -i -T -c 1`; secpol type `trace_t` (`secpol.txt:635`) | Final build, run e: 0 misses in 3539 window ticks, 0 `DEADLINE_MISS` in the trace, loop READY -> RUNNING max 90 us, burners 49.0% + 49.0% of CPU 1. Stage 6 runs 1–3: 0 misses in about 3540 ticks each, trace max lateness 1.6 / 4.0 / 2.3 ms. Thread names in every trace. Two other final-build runs (b, d) had 2 misses each from VM wake stalls outside or not caused by the burn (see vm-notes). | `stage6_preship_ac3e.txt`, `stage6_ac3_run1.txt`–`run3.txt`, `stage6_trace_excerpts.txt`, `stage7_ac3_dashboard_burn_1920.jpg` |
| AC4 | The same burn with the loop at the AI's priority misses deadlines, and the trace shows why. | Same as AC3; `control_loop -p 10` | `scripts/vm-proof-stage6.sh contrast` | `plms.conf` `control_loop` args (changed only for the run) | 3000 misses in 3424 ticks, max lateness 11.1 ms. Trace: `ai/burn-1` and `ai/burn-2` held CPU 1 for 98% of the late time; READY -> RUNNING mean 6.9 ms (vs max 0.12 ms at priority 50). The loop failed safe: pump timeout -> ALARM, rate 0. | `stage6_ac4_contrast_rr10.txt`, `stage6_trace_excerpts.txt` |
| AC5 | An unsafe bolus from the dashboard is clamped to the profile maximum on QNX and logged. | Drug library and clamp on QNX, `TraceEvent` `HL_TE_CLAMP` | `qnx/common/clamp.c`, `qnx/common/druglib.c`, `qnx/common/state.c`, `qnx/gateway/gateway.c` (`unsafe_bolus`) | none (the library is compiled in; the dashboard sends only a profile id) | 20 mL requested -> 5 mL applied (CLAMPED); `rate 500000` -> 100000 uL/h; log line, trace event and telemetry `clamp_count`. | `stage4_stage3_proofs_secure.txt`, `stage5_burn_clamp_eperm.jpg` |
| AC6 | The AI's `open("/dev/pump", O_WRONLY)` is refused by the security policy; the same binary without it succeeds. | secpol `channel_connect` rules, `--secpol=secure` | `qnx/ai_advisor/ai_advisor.c:164` and `:186` | `secpol.txt:587` (`ai_t`: `channel_connect:sensor_t` only), `:577` (`ctl_t`: `pump_t,sensor_t`) | Under `ai_t`: `EPERM` (errno 1), logged. Same binary from the shell type: SUCCEEDED; `on -T ai_t ai_advisor -X`: refused. | `stage4_after_review_ac2_ac6.txt`, `stage5_burn_clamp_eperm.jpg` |
| AC7 | An AI advisory reaches the dashboard, and only an operator Confirm turns it into a command. | Resource manager `/dev/advisor` (snapshot server), command source `AI_CONFIRMED` with rule C11 | `qnx/ai_advisor/ai_advisor.c`, `qnx/gateway/gateway.c`, `qnx/common/state.c` (`HL_SRC_AI_CONFIRMED`) | `secpol.txt:595` (`gateway_t` may connect to `ai_t`) | Advisory at 40.6 kPa, 5.0 kPa/s; Confirm -> STOP ACCEPTED, RUNNING -> IDLE; Reject -> no command. The AI may only STOP or lower the rate (`why=11` for a raise). | `stage4_ac7_secure.txt`, `preship_gateway_checks.txt`, `preship_h1_m1.txt`, `stage5_advisory_active.jpg`, `stage5_advisory_confirmed_stop.jpg`, `stage5_advisory_rejected.jpg` |
| AC8 | A dashboard disconnect does not change the infusion. | Gateway keeps no state; loop is independent of clients | `qnx/gateway/gateway.c`, `host/bridge/src/bridge.js` | none | Bridge stopped: dashboard "LINK LOST", VM kept RUNNING at 20000 uL/h, delivered 6 593 734 -> 6 615 956 nL in 3.98 s (22 111 nL expected). | `stage5_ac8_bridge_stopped.txt`, `stage5_link_lost_ac8.jpg` |
| AC9 | Host unit tests cover the clamp, the state machine and the jitter statistics. | Pure C17 `qnx/common` built by host gcc and by `qcc` | `qnx/tests/test_common.c`, `scripts/test-host.sh` | none | 10 027 503 checks, 0 failed (re-run for this commit, 2026-12-03). Bridge 18/18, dashboard 36/36 (last run on 8c2b823; no host code changed since). | `docs/vm-notes.md` "Antigravity review fixes" |
| AC10 | MIT licence, build and run steps, this evidence map, a codelab. | — | `LICENSE`, this README, [`docs/codelab.md`](docs/codelab.md) | — | Licence, README and codelab: done. The codelab is published on GitHub at [`docs/codelab.md`](https://github.com/RitikBhardwaj-programmer/holdline/blob/main/docs/codelab.md). | — |
| AC11 | A video under 3 minutes shows AC2, AC3, AC5 and AC6 from the dashboard. | — | [demo video](https://youtu.be/vUVEdxhlSis), [`docs/video-script.md`](docs/video-script.md) | — | **Met:** 2:45, two live runs joined at 1:57. During the AI burn the video shows 1 miss in 3505 ticks (a live run, separate from the AC3 proof runs). | — |

More checks with their numbers (G1–G4 gates, priority ceiling, `timer_timeout` behaviour, errno after a kill, runmask inheritance, pulse queueing): [`docs/vm-notes.md`](docs/vm-notes.md).

### The AC3 dashboard screenshot
![Dashboard during a 30 s AI burn](docs/screenshots/stage7_ac3_dashboard_burn_1920.jpg)

`docs/screenshots/stage7_ac3_dashboard_burn_1920.jpg` (1920x1080): SYN-A RUNNING at 20 mL/h, about 10 s into "Saturate AI CPU" (2 x `SCHED_RR` 10 on CPU 1, 30 s). "0 missed deadlines in 1530 ticks in window". The loop's miss counter stayed at 40 from the infusion start to after the burn ended (tick 58 490). The "since loop start" numbers (40 misses, max 296.8 ms, 1 pump-expiry stall) include a deliberate 300 ms `SIGSTOP` of the loop made just before, to check the "loop stall" alarm. See [`docs/vm-notes.md`](docs/vm-notes.md) "Stage 7".

## Known limits
Full list with measurements: [`docs/rt-design.md`](docs/rt-design.md) sections 12b and 12d.
- **It is a VM, not hardware.** VMware on Hyper-V adds wake stalls (seen up to 23.5 ms on a quiet host, more on battery). The numbers above are measured in this VM, not a hard real-time guarantee.
- **H2: every HoldLine process runs as uid 0.** Under `ai_t` a probe could map the telemetry shm writable and `SIGSTOP` the loop. The gateway checks the loop's executable before it connects, and a stopped loop fails safe (pump watchdog, ALARM `STALL`). A real fix needs a uid per type and an image rebuild.
- **M2: the policy does not cap `ai_t`'s priority.** The AI's burn starter runs at FIFO 55.
- **The 100 ms stall rule for basal drugs (owner decision).** A drug that is not stop-on-fault latches ALARM `STALL` only for a tick gap above 100 ms, so a single VM wake delay does not stop the demo infusion. The pump's own watchdog still stops flow after 2T, and every stall is counted. Stop-on-fault drugs latch on any stall.
- **L1:** the model's `delivered_nl` can under-count briefly after a rate decrease (the pump's own count is reported too).
- **L3:** the loop accepts pulses from any process allowed to connect to its channel (gateway, shell).
- **L4:** the gateway has 4 client slots and no idle timeout. Port 9750 has no authentication (private NAT only).
- **Findings 2, 3, 5 (Antigravity review):** a stale advisory stays confirmable after the advisor dies (it can only send STOP); a check-to-connect race in the H2 exe check; a malformed `epoch` counts as absent.
- **Demo policy is wider than a release policy:** the ssh shell type keeps `channel_connect` to the sensor, pump and loop for the test tools.

## Repository map
| Path | What |
|---|---|
| `qnx/` | QNX processes (`sensor_mgr`, `pump_mgr`, `control_loop`, `ai_advisor`, `gateway`, `chaos`), shared pure C in `qnx/common/`, host tests in `qnx/tests/`, probes, Day-1 gates in `qnx/gates/` |
| `system/` | `plms.conf`, `secpol.txt`, mkqnximage snippets |
| `host/` | `bridge` (Node + `ws`) and `dashboard` (Vite + TypeScript, canvas) |
| `scripts/` | build helpers, deploy, proof runners, gateway clients |
| `docs/` | design, VM measurements, protocol, traces, screenshots, video script, Devpost text |

## Licence
MIT, see [`LICENSE`](LICENSE).
