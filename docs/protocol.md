# Gateway protocol (Stage 4, for the Stage 5 Node bridge)

The `gateway` process on the QNX VM listens on **TCP 9750** (`gateway -P` changes it; 8765 is refused because the basic-memory writer owns it on the dev host). The wire format is **one JSON object per line** (`\n` ends a message, no pretty printing, UTF-8). Up to 4 clients may connect. There is no login: this is a simulation on a private VMware network (NAT).

The gateway holds **no infusion state**. A client that disconnects, or never connects, changes nothing in the infusion (AC8). The dashboard shows "link lost" when the bridge or the gateway link is down, when no telemetry came for 1 s, or when telemetry is `busy` or `stale`.

## Host bridge (Stage 5, `host/bridge`)
The bridge opens **one gateway connection per browser WebSocket** (so each tab gets the gateway's own `hello` and current advisory) and passes lines both ways unchanged. It adds two kinds of lines of its own:
- `{"t":"bridge","gateway":"up"|"down","ip":"...","port":9750}` on connect and on every link change; it reconnects with backoff (250 ms doubling to 3 s).
- `{"t":"error","id":"...","msg":"bridge: ..."}` for a browser message it will not forward (not one JSON object, over 511 bytes including the newline, binary), while the gateway link is down (`gateway link down`), or when no line came from the gateway for 500 ms (`gateway silent`; also right after connect, before the first line).

Limits: it accepts a WebSocket only from the dashboard's origins (`http://127.0.0.1:5180`, `localhost:5180`, and 5181 for `vite preview`; `--origin` changes the list) or with no `Origin` header (a local non-browser client, which could reach TCP 9750 directly anyway). A frame over 1 KiB closes the socket (1009). A browser that stops reading is dropped once 1 MiB is queued, as the gateway drops slow clients.

**Leftover window (requests during a stall).** A stalled gateway (for example during `burn_ai_fifo`, or a VM stall) keeps its TCP link up, so a request written to it waits in the TCP buffers and runs when the stall ends. Two guards bound this. The dashboard refuses to send, and disables the operator and chaos buttons, while its link is lost (no telemetry for 1 s, `stale`, `busy`, gateway down); it logs `not sent: link lost (<reason>)`. The bridge refuses a request when the gateway sent no line for 500 ms (telemetry is 20 Hz). So a request can still be queued only if it is sent within 500 ms after the last line before a stall began; it then runs when the stall ends, possibly seconds later. The bridge does not close a silent link on a timer: that would churn reconnects during a 30 s burn.

The dashboard shows a Confirm as "sent, waiting" until the `result` for that request id arrives; only an `ok` result that is not `REJECTED` shows as confirmed. An `error` or a failed result shows the refusal. On link loss it drops the shown advisory (the gateway sends the current one again on reconnect).

It never builds a command. Known gateway behaviour the dashboard handles: a `dismiss` also sets the advisory's `confirmed` flag (`gateway.c`), so from another screen `confirmed:true` means "answered", not "confirmed".

## Server to client

| `t` | When | Fields |
|---|---|---|
| `hello` | on connect | `proto` (1) |
| `telemetry` | 20 Hz (every 50 ms) | see below |
| `advisory` | a new advisory, a change of `active`, a `confirmed` change, and once for each new client | `epoch` (when that `ai_advisor` started, ns), `id` (restarts at 1 after an `ai_advisor` restart, so an advisory is the pair `epoch` + `id`), `active` (0/1), `kind` (`occlusion_trend`), `pressure_pa`, `slope_pa_s`, `rec` = `{cmd, value}` (what a Confirm would send: `stop`), `confirmed` (bool) |
| `result` | answer to `cmd` or `confirm` | `id` (your request id), `ok`, then `result` (`ACCEPTED`/`CLAMPED`/`REJECTED`), `why` (`hl_reason`, `proto.h`), `requested`, `applied`; or `ok:false` with `errno`, `errname` when the loop could not be reached |
| `chaos_result` | answer to `chaos` | `id`, `action`, `ok`, `errno`, `t_ns`; for `kill_sensor` `t_ns` is just before `kill()`, plus `back_ns` (when a new `sensor_mgr` pid first served an open of `/dev/sensor`, polled every 1 ms; 0 = not within 200 ms), `old_pid`, `new_pid`; the reply comes after that wait (the gateway's other traffic pauses for it, about 5 ms, at most 200 ms); for `ai_pump_write` also `ai_open` (`REFUSED`/`SUCCEEDED`) and `errname` of the AI's `open()` |
| `error` | bad request | `id`, `msg` |

`telemetry` fields: `busy` (true = the seqlock read failed 3 times or the loop is not up or has exited cleanly; then `stale` is true and there is no other field), **`stale`** (true when `tick` has not advanced for 3 telemetry periods = 150 ms, i.e. `control_loop` died, hung or was stopped: the other fields are then the last snapshot and must not be shown as live; a live loop advances `tick` every 10 ms, also while `IDLE`; QPLMS brings the loop back within milliseconds, so a SIGKILL shows `stale` only if nothing restarts it, while a SIGSTOP shows it for as long as the loop is stopped), `state` (`IDLE`, `RUNNING`, `DEGRADED_SAFE`, `ALARM`), `rate_ulh`, `delivered_nl` (the model, an upper bound except briefly after a rate decrease: rt-design 12d, L1), `pump_delivered_nl` (from the pump's last reply), `pressure_pa`, `profile`, `alarms` (bit mask, `state.h`), `sensor_ok`, `pump_ok`, `bolus_active`, `bolus_left_nl`, `tick`, `ticks`, `misses`, `stalls` (ticks that found a flowing pump command expired: the pump stopped on its own watchdog; it latches alarm 0x40 for a stop-on-fault drug or a gap above 100 ms, rt-design 12d), `skipped`, `dup`, `late_us` and `period_us` (`min`, `mean`, `max`), `last_late_us`, `clamp` (`req`, `applied`, `count` of the last clamp), `fault` (latched by `control_loop`, see below), `t_ns` (the gateway's CLOCK_MONOTONIC when it read the snapshot). Every 10th telemetry line (2 Hz) also has `late_hist` (41 bins of 25 us, the last is overflow) and `period_hist` (bins of 25 us over T +- 500 us, first = underflow, last = overflow).

`fault` = `{degraded_count, degraded_t_ns, running_t_ns, sensor_fail_count, sensor_fail_t_ns, sensor_errno}`: entries into DEGRADED_SAFE and the time of the last one, the time of the last return DEGRADED_SAFE -> RUNNING (by a tick or by RESUME), sensor good -> failed transitions (in any state, also IDLE, where DEGRADED_SAFE is not entered) and the time of the last one, and the errno of the last failed sensor read. A SYN-A kill-to-RUNNING episode (about 35 ms) fits between two 50 ms telemetry lines; these fields keep it. The counters only grow while one `control_loop` lives (after a loop restart they start at 0); times are CLOCK_MONOTONIC ns on the VM (the same clock as `t_ns` and the chaos times), 0 = never. A tick's fault times are taken when its sensor read returned, not at its wake, so a failure that a kill caused is always later than that kill's `t_ns` (a kill can land between the wake and the read). Measured on the Stage 6 image (ac47cd0 loop): in 10 of 10 kills both latched times were at or after the kill's `t_ns` (`docs/vm-notes.md` "Stage 6"). Example: `"fault":{"degraded_count":2,"degraded_t_ns":2190616389585,"running_t_ns":2190646533659,"sensor_fail_count":2,"sensor_fail_t_ns":2190616389585,"sensor_errno":9}`.

Units: rate in uL/h, volume in nL, time in us unless a field name says `_ns`, pressure in Pa.

## Client to server

```
{"op":"cmd","id":"c1","kind":"profile","value":1}
{"op":"cmd","id":"c2","kind":"start","value":20000,"source":"dashboard"}
{"op":"cmd","id":"c3","kind":"stop"}
{"op":"confirm","id":"c4","advisory":7,"epoch":400861583713}
{"op":"dismiss","advisory":7,"epoch":400861583713}
{"op":"chaos","id":"c5","action":"kill_sensor"}
```

- `cmd.kind`: `profile` (value = drug library id), `start`, `rate`, `bolus`, `stop`, `resume`. `source`: `operator` (default) or `dashboard`. A client **cannot** send `ai_confirmed`: that source exists only for a `confirm`.
- The loop applies the clamp to every source (AC5). The `result` line says `CLAMPED` and the applied value when it cut a request.
- `confirm`: valid only for the newest advisory while `active` is 1, and only once. Send the `epoch` you saw: a Confirm whose `epoch` does not match the current advisor is refused (after an `ai_advisor` restart the ids start at 1 again; without `epoch` only the id is compared). The gateway then sends the advisory's recommendation (`stop`) to the loop with source `AI_CONFIRMED`. It forwards only a `stop` recommendation; any other gets `error` "advisory command not allowed". The loop's rule C11 allows only `stop`, or a `rate` not above the current basal rate, from that source. Without a `confirm` the AI's advisory never becomes a command (AC7). `dismiss` marks it as used so a later `confirm` of the same id is refused.
- `chaos` works only when the gateway was built with `-DHOLDLINE_CHAOS` (the default `make -C qnx`). Actions: `kill_sensor` (SIGKILL `sensor_mgr`, AC2), `occlude` / `occlude_off` (pressure ramp 5 kPa/s, the AI advisory demo), `unsafe_bolus` (a 20 mL bolus from `dashboard`: the clamp cuts it, AC5), `burn_ai` / `burn_ai_fifo` / `burn_ai_off` (AI CPU saturation: `SCHED_RR` 10, or `SCHED_FIFO` 50 as an alternative contrast (the Stage 6 AC4 run uses `burn_ai` with `control_loop -p 10`, `docs/rt-design.md` 12c); optional `"seconds":N`, 1 to 30 (a larger value is cut to 30; without it both default to 30 s): the burn stops by itself. `burn_ai_fifo` cannot be stopped from outside, because a FIFO 50 burn starves every lower-priority thread of CPU 1; while it runs the loop misses its deadlines, and the gateway's TCP traffic may stall too (measured: no telemetry and no reply until the burn ended, inference: the network stack's threads on CPU 1 are starved). The answer to `burn_ai_fifo` can therefore reach you late; `ok:false` with `errno` 16 (`EBUSY`) means a burn is already running), `ai_pump_write` (the AI tries `open("/dev/pump", O_WRONLY)`, AC6).

Bad requests get an `error` line and change nothing. A line that is not exactly one complete flat JSON object, or that holds a NUL byte, gets `{"t":"error","id":"","msg":"bad json"}`: values must be strings, integers, `true`, `false` or `null`, the closing `}` is required, and only spaces, a tab or a CR may follow it. Other bad requests: a missing, non-numeric, negative or out-of-range `value` for a command that needs one (`start`, `rate`, `bolus`, `profile`), an unknown `kind`, and a request `id` with characters other than `A-Za-z0-9_-`, longer than 23 characters, or not a string (answered with `"id":""`, `bad request id`; the command does not run). Keys are matched only in key position, so a string value that contains `"value":1` is not a value. A request line is at most 511 bytes including the newline (510 bytes of JSON): the gateway's buffer is 512 bytes and one `recv()` reads at most 511, so a longer line never shows its newline and the client is dropped as "line too long". A client that does not read its socket (send buffer full) is dropped by the gateway, which never waits for a client.

## Quick check from the host

```
py -3 -I scripts/gw_client.py --seconds 5 --send '{"op":"cmd","id":"c1","kind":"profile","value":1}'
```
