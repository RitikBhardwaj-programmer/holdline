#!/bin/sh
# Stage 3 proofs, run ON the QNX VM (sh from the image). Binaries are in
# /data/holdline/bin (scp'd from build/qnx/stage3). Logs go to /data/holdline/log.
#   sh vm-proof-stage3.sh a    60 s SYN-A infusion, expect 0 misses (AC2/AC3 base)
#   sh vm-proof-stage3.sh b    SIGKILL sensor_mgr: DEGRADED_SAFE within one period (AC2)
#   sh vm-proof-stage3.sh c    unsafe rate and bolus are clamped and logged (AC5)
B=/data/holdline/bin
L=/data/holdline/log
cd $B || exit 1

drivers_up() {
    for n in sensor_mgr pump_mgr control_loop; do slay $n >/dev/null 2>&1; done
    sleep 1
    $B/sensor_mgr -c ${CPU:-1} > $L/sensor.log 2>&1 &
    $B/pump_mgr -c ${CPU:-1} > $L/pump.log 2>&1 &
    sleep 1
}

case "$1" in
a)
    drivers_up
    $B/control_loop -i -c ${CPU:-1} -s 66 > $L/proof_a.log 2>&1 &
    LP=$!
    sleep 2
    $B/hl_ctl profile 1
    $B/hl_ctl start 20000
    START=$(date +%s)
    sleep 60
    $B/hl_ctl status
    $B/hl_ctl pump
    $B/hl_ctl stop
    echo "elapsed wall s: $(( $(date +%s) - START ))"
    wait $LP
    cat $L/proof_a.log
    ;;
b)
    drivers_up
    $B/control_loop -i -c ${CPU:-1} -s 25 > $L/proof_b.log 2>&1 &
    LP=$!
    sleep 2
    $B/hl_ctl profile 1
    $B/hl_ctl start 50000
    sleep 2
    $B/hl_ctl bolus 3000
    sleep 2
    $B/hl_ctl status
    $B/s3_probe kill /dev/sensor
    sleep 1
    $B/hl_ctl status
    sleep 2
    echo "--- restart sensor_mgr by hand (QPLMS does this in Stage 4)"
    $B/sensor_mgr > $L/sensor2.log 2>&1 &
    sleep 1
    $B/hl_ctl status
    $B/hl_ctl pump
    $B/hl_ctl stop
    wait $LP
    cat $L/proof_b.log
    ;;
c)
    drivers_up
    $B/control_loop -i -c ${CPU:-1} -s 50 > $L/proof_c.log 2>&1 &
    LP=$!
    sleep 2
    $B/hl_ctl profile 1
    $B/hl_ctl start 20000
    sleep 1
    echo "--- rate 500000 uL/h (profile max 100000)"
    $B/hl_ctl rate 500000
    $B/hl_ctl rate 20000
    echo "--- bolus 20000 uL (profile max 5000), by dashboard"
    $B/hl_ctl bolus 20000 dashboard
    echo "--- second bolus during the first (must be rejected)"
    $B/hl_ctl bolus 1000
    sleep 40
    $B/hl_ctl status
    $B/hl_ctl pump
    $B/hl_ctl stop
    wait $LP
    cat $L/proof_c.log
    ;;
b10)
    # 10 kills 4 s apart (3 per 10 s stays below the flap limit): kill time (probe) vs the STATE log line.
    drivers_up
    : > $L/kills.txt
    $B/control_loop -i -c ${CPU:-1} -s 48 > $L/proof_b10.log 2>&1 &
    LP=$!
    sleep 2
    $B/hl_ctl profile 1
    $B/hl_ctl start 50000
    i=0
    while [ $i -lt 10 ]; do
        sleep 1
        $B/s3_probe kill /dev/sensor >> $L/kills.txt
        sleep 1
        $B/sensor_mgr > /dev/null 2>&1 &
        sleep 2
        i=$((i + 1))
    done
    $B/hl_ctl status
    $B/hl_ctl pump
    $B/hl_ctl stop
    wait $LP
    cat $L/kills.txt
    grep -v MISS $L/proof_b10.log
    ;;
d)
    # SYN-B (stop_on_fault, decision D2): output 0, waits for RESUME.
    drivers_up
    $B/control_loop -i -c ${CPU:-1} -s 20 > $L/proof_d.log 2>&1 &
    LP=$!
    sleep 2
    $B/hl_ctl profile 2
    $B/hl_ctl start 10000
    sleep 2
    $B/s3_probe kill /dev/sensor
    sleep 1
    $B/hl_ctl status | head -1
    $B/hl_ctl pump
    $B/sensor_mgr > /dev/null 2>&1 &
    sleep 2
    echo "--- sensor back, no RESUME yet:"
    $B/hl_ctl status | head -1
    $B/hl_ctl pump
    $B/hl_ctl resume
    sleep 1
    $B/hl_ctl status | head -1
    $B/hl_ctl pump
    $B/hl_ctl stop
    wait $LP
    grep -v MISS $L/proof_d.log
    ;;
*)
    echo "usage: sh $0 a|b|b10|c|d"
    ;;
esac
for n in sensor_mgr pump_mgr control_loop; do slay $n >/dev/null 2>&1; done
