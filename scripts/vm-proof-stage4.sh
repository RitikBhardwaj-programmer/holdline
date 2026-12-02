#!/bin/sh
# Stage 4 proofs, run ON the QNX VM (sh). The processes run under QPLMS.
#   sh vm-proof-stage4.sh up        start QPLMS (all components); NOPOLICY=1 uses plms_nopolicy.conf,
#                                   POLICY=1 starts it as type plms_t (secure image)
#   sh vm-proof-stage4.sh ac1       list components and paths (AC1)
#   sh vm-proof-stage4.sh ac2 [N]   N SIGKILLs of sensor_mgr, 4 s apart, during an infusion (AC2)
#   sh vm-proof-stage4.sh ac6       what ai_advisor logged when it opened /dev/pump (AC6)
#   sh vm-proof-stage4.sh down      stop QPLMS and every HoldLine process
B=/data/holdline/bin
L=/data/holdline/log
export LD_LIBRARY_PATH=/data/holdline/lib
# The image has plms in /proc/boot (system/mkqnximage); the no-policy VM had copies in $B.
if [ -x /proc/boot/plms ]; then PLMS=/proc/boot/plms; PLMSCTRL=/proc/boot/plmsctrl; else PLMS=$B/plms; PLMSCTRL=$B/plmsctrl; fi
# With a policy QPLMS runs as secpol type plms_t, like post_start.custom does at boot.
ONT=""
[ -n "$POLICY" ] && ONT="on -T plms_t"

case "$1" in
up)
    cd $L && rm -f control_loop.log ai_advisor.log gateway.log chaos.log sensor_mgr.log pump_mgr.log plms.log
    CONF=/data/holdline/plms.conf
    [ -n "$NOPOLICY" ] && CONF=/data/holdline/plms_nopolicy.conf
    ($ONT $PLMS -s all $CONF > $L/plms.log 2>&1 &)
    sleep 5
    $PLMSCTRL listall
    ;;
ac1)
    $PLMSCTRL listall
    ls -l /dev/sensor /dev/pump /dev/advisor /dev/chaos
    pidin -f anp | grep -E "sensor_mgr|pump_mgr|control_loop|ai_advisor|gateway|chaos|plms"
    $B/hl_ctl status
    ;;
ac2)
    N=${2:-10}
    $B/hl_ctl profile 1
    $B/hl_ctl start 50000
    sleep 2
    : > $L/kills.txt
    i=0
    while [ $i -lt $N ]; do
        sleep 2
        $B/g3_restart_time -p /dev/sensor >> $L/kills.txt
        sleep 2
        i=$((i + 1))
    done
    cat $L/kills.txt
    grep -E "STATE|SENSOR_FAIL|SENSOR_OK" $L/control_loop.log | tail -$((N * 5))
    $B/hl_ctl status
    $B/hl_ctl pump
    $PLMSCTRL listall
    ;;
ac6)
    cat $L/ai_advisor.log
    ;;
a)
    # Stage 3 proof 1 under QPLMS: 60 s SYN-A infusion; misses are the difference of the counters.
    $B/hl_ctl stop > /dev/null; $B/hl_ctl profile 1
    $B/hl_ctl status | tail -1
    $B/hl_ctl start 20000
    sleep 60
    $B/hl_ctl status
    $B/hl_ctl pump
    $B/hl_ctl stop
    ;;
c)
    # Stage 3 proof 3 under QPLMS: unsafe rate and bolus are clamped and logged (AC5).
    $B/hl_ctl stop > /dev/null; $B/hl_ctl profile 1; $B/hl_ctl start 20000; sleep 1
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
    grep -E "CLAMP|REJECTED" $L/control_loop.log | tail -6
    ;;
d)
    # Stage 3 proof 2b under QPLMS: SYN-B (stop_on_fault) waits for RESUME after the restart.
    $B/hl_ctl stop > /dev/null; $B/hl_ctl profile 2; $B/hl_ctl start 10000; sleep 2
    $B/g3_restart_time -p /dev/sensor
    sleep 2
    echo "--- sensor back, no RESUME yet:"
    $B/hl_ctl status | head -1; $B/hl_ctl pump
    $B/hl_ctl resume
    sleep 1
    $B/hl_ctl status | head -1; $B/hl_ctl pump
    $B/hl_ctl stop
    ;;
b)
    # Stage 3 proof 2 under QPLMS: SYN-A 50000 uL/h, a 3000 uL bolus, then a kill: the bolus stops, basal stays.
    $B/hl_ctl stop > /dev/null; $B/hl_ctl profile 1; $B/hl_ctl start 50000; sleep 2
    $B/hl_ctl bolus 3000; sleep 2
    $B/hl_ctl status | head -1
    $B/g3_restart_time -p /dev/sensor
    sleep 2
    $B/hl_ctl status | head -1; $B/hl_ctl pump
    sleep 2
    $B/hl_ctl status | head -1
    $B/hl_ctl stop
    grep -E "STATE" $L/control_loop.log | tail -4
    ;;
down)
    $PLMSCTRL shutdown > /dev/null 2>&1
    sleep 1
    for n in plms sensor_mgr pump_mgr control_loop ai_advisor gateway chaos hl_ctl; do slay $n > /dev/null 2>&1; done
    ;;
*)
    echo "usage: sh $0 up|ac1|ac2 [N]|ac6|a|b|c|d|down"
    ;;
esac
