#!/bin/sh
# Stage 6 proof runs (AC1 re-check, AC2, AC3, AC4). Runs on the WINDOWS HOST (Git Bash),
# unlike the other vm-proof scripts: it drives the VM over ssh and the gateway over TCP,
# and decodes the trace with the host traceprinter. Do not source qnxsdp-env.sh first.
#   sh scripts/vm-proof-stage6.sh ac1 IP              components, types, args, binary checksums
#   sh scripts/vm-proof-stage6.sh ac2 IP [N]          N chaos kill_sensor during SYN-A (default 10)
#   sh scripts/vm-proof-stage6.sh run IP LABEL ACTION one 34 s traced run; ACTION = none | burn_ai
#                                                     (SCHED_RR 10 x2) | burn_ai_fifo (SCHED_FIFO 50 x2)
#   sh scripts/vm-proof-stage6.sh contrast IP on|off  restart QPLMS with control_loop at priority 10
#                                                     (the AI's priority, AC4) or back to 50
# A run: host on AC power (else stop) -> restart control_loop (fresh counters) -> SYN-A
# 20000 uL/h -> hl_ctl status -> tracelogger (linear, 34 s, as secpol type trace_t) -> 2 s
# later the burn via the gateway (30 s) -> trace ends 2 s after the burn -> hl_ctl status.
# Output: docs/traces/stage6_LABEL.txt (counters + trace summary), stage6_LABEL_trace.json,
# build/s6/stage6_LABEL.kev and the full traceprinter text in build/s6/ (large).
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mode=${1:?mode}
ip=${2:?vm ip}
key=${HOLDLINE_VM_KEY:-$HOME/.ssh/holdline_vm_ed25519}
ssh_() { ssh -q -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -i "$key" "root@$ip" "$@"; }
scp_() { scp -q -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR -i "$key" "$@"; }
# Host traceprinter: HOLDLINE_TRACEPRINTER, else $QNX_HOST (set by qnxsdp-env.sh), else the
# default SDP install folder $HOME/qnx800.
tp=${HOLDLINE_TRACEPRINTER:-${QNX_HOST:-$HOME/qnx800/host/win64/x86_64}/usr/bin/traceprinter.exe}
py="py -3 -I"
export PYTHONIOENCODING=utf-8
B=/data/holdline/bin
L=/data/holdline/log
out=$root/docs/traces
work=$root/build/s6
mkdir -p "$work"

on_ac() {
    s=$(powershell -NoProfile -Command "(Get-CimInstance Win32_Battery).BatteryStatus" | tr -d '\r')
    if [ -z "$s" ]; then
        echo "host has no battery (Win32_Battery empty): counted as AC"
        return 0
    fi
    if [ "$s" != 2 ]; then
        echo "host BatteryStatus=$s (not 2 = AC): stop, battery runs give wake-stall misses (vm-notes Stage 4)" >&2
        exit 2
    fi
    echo "host BatteryStatus=2 (AC)"
}

case "$mode" in
ac1)
    ssh_ "uname -a; /proc/boot/plmsctrl listall; pidin -f an_ | grep -E 'plms|sensor_mgr|pump_mgr|control_loop|ai_advisor|gateway|chaos'; pidin -p control_loop arg; cksum $B/sensor_mgr $B/pump_mgr $B/control_loop $B/ai_advisor $B/gateway $B/chaos"
    echo "--- host build (must match):"
    (cd "$root" && cksum build/qnx/stage3/sensor_mgr build/qnx/stage3/pump_mgr build/qnx/stage3/control_loop build/qnx/stage3/ai_advisor build/qnx/stage3/gateway build/qnx/stage3/chaos)
    ;;
ac2)
    on_ac
    $py "$root/scripts/stage6_client.py" --ip "$ip" ac2 --kills "${3:-10}" --out "$work/stage6_ac2.json"
    ;;
run)
    label=${3:?label}
    action=${4:?none|burn_ai|burn_ai_fifo}
    on_ac
    f=$out/stage6_$label.txt
    {
        echo "# Stage 6 run $label, action $action, $(date -u +%Y-%m-%dT%H:%M:%SZ), host on AC"
        ssh_ "slay control_loop; sleep 3; pidin -p control_loop arg | tail -1; $B/hl_ctl profile 1 >/dev/null; $B/hl_ctl start 20000; sleep 2; echo '--- before'; $B/hl_ctl status"
    } > "$f"
    ssh_ "rm -f $L/stage6_$label.kev; on -T trace_t tracelogger -n 0 -s 34 -k 32 -b 256 -F 1 -F 2 -f $L/stage6_$label.kev > $L/stage6_tl.out 2>&1; cat $L/stage6_tl.out" > "$work/stage6_${label}_tl.out" &
    tl=$!
    sleep 2
    $py "$root/scripts/stage6_client.py" --ip "$ip" burn --action "$action" --seconds 30 --record 33 \
        --out "$work/stage6_${label}_telemetry.jsonl" > "$work/stage6_${label}_gw.txt" 2>&1 || true
    wait $tl || true
    {
        echo '--- after'
        ssh_ "$B/hl_ctl status; $B/hl_ctl pump; $B/hl_ctl stop"
        [ "$action" = none ] || ssh_ "grep -E 'burn' $L/ai_advisor.log | tail -2"
        echo '--- gateway (what the dashboard path saw)'
        cat "$work/stage6_${label}_gw.txt"
    } >> "$f"
    scp_ "root@$ip:$L/stage6_$label.kev" "$work/"
    "$tp" -f "$work/stage6_$label.kev" > "$work/stage6_${label}_trace_full.txt"
    {
        echo '--- loop counters over the run (hl_ctl, before -> after)'
        awk '/^ticks=/{split($1,a,"=");split($2,b,"=");split($6,c,"=");split(c[2],d,"/");n++;T[n]=a[2];M[n]=b[2];MEAN[n]=d[2];MAX[n]=d[3]}
             END{dt=T[2]-T[1]; if (dt <= 0) { print "window ticks=0: no counter difference (status missing or loop restarted)"; exit } printf "window ticks=%d misses=%d lateness mean_us=%.0f (from counters) max_us since loop start=%d\n", dt, M[2]-M[1], (MEAN[2]*T[2]-MEAN[1]*T[1])/dt, MAX[2]}' "$f"
        echo '--- trace summary (scripts/stage6_trace.py)'
        $py "$root/scripts/stage6_trace.py" "$work/stage6_${label}_trace_full.txt" --json "$out/stage6_${label}_trace.json"
        echo '--- trace header and the thread-name records of the HoldLine processes'
        sed -n '/HEADER FILE/,/KERNEL EVENTS/p' "$work/stage6_${label}_trace_full.txt"
        grep -A3 'PROCTHREAD_NAME' "$work/stage6_${label}_trace_full.txt" | grep -E 'name:(control_loop|ai/|sensor/|pump/|gateway|chaos)' | sort | uniq -c
    } >> "$f"
    ls -l "$work/stage6_$label.kev"
    echo "wrote $f"
    ;;
contrast)
    if [ "${3:?on|off}" = on ]; then
        sedx='s|args = "-i -T -c 1 -o /data/holdline/log/control_loop.log"|args = "-i -T -p 10 -c 1 -o /data/holdline/log/control_loop.log"|'
    else
        sedx='s|x|x|'
    fi
    ssh_ "sed '$sedx' /data/holdline/plms.conf > $L/plms_run.conf; grep -n 'control_loop.log' $L/plms_run.conf;
        /proc/boot/plmsctrl shutdown >/dev/null 2>&1; sleep 1;
        for n in plms sensor_mgr pump_mgr control_loop ai_advisor gateway chaos; do slay \$n >/dev/null 2>&1; done; sleep 1;
        on -T plms_t /proc/boot/plms -s all $L/plms_run.conf > $L/plms_run.log 2>&1 &
        sleep 5; /proc/boot/plmsctrl listall; pidin -p control_loop arg | tail -1; tail -1 $L/control_loop.log"
    ;;
*)
    echo "usage: sh $0 ac1|ac2|run|contrast IP ..." >&2
    exit 1
    ;;
esac
