# VM notes (Stage 0 and gates G1–G4)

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

## rt-design.md section 12 checks
Done here: VMware on Hyper-V keeps lateness under D; RR vs FIFO contrast; thread names in traces. The rest are Stage 3 and Stage 4 checks.
