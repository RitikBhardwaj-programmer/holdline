#!/bin/sh
# Stage 4 proofs, run ON the QNX VM (sh). The processes run under QPLMS.
#   sh vm-proof-stage4.sh up        start QPLMS (all components); NOPOLICY=1 uses plms_nopolicy.conf
#   sh vm-proof-stage4.sh ac1       list components and paths (AC1)
#   sh vm-proof-stage4.sh ac2 [N]   N SIGKILLs of sensor_mgr, 4 s apart, during an infusion (AC2)
#   sh vm-proof-stage4.sh ac6       what ai_advisor logged when it opened /dev/pump (AC6)
#   sh vm-proof-stage4.sh down      stop QPLMS and every HoldLine process
B=/data/holdline/bin
L=/data/holdline/log
export LD_LIBRARY_PATH=/data/holdline/lib

case "$1" in
up)
    cd $L && rm -f control_loop.log ai_advisor.log gateway.log chaos.log sensor_mgr.log pump_mgr.log plms.log
    CONF=/data/holdline/plms.conf
    [ -n "$NOPOLICY" ] && CONF=/data/holdline/plms_nopolicy.conf
    ($B/plms -s all -v $CONF > $L/plms.log 2>&1 &)
    sleep 5
    $B/plmsctrl listall
    ;;
ac1)
    $B/plmsctrl listall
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
    $B/plmsctrl listall
    ;;
ac6)
    cat $L/ai_advisor.log
    ;;
down)
    $B/plmsctrl shutdown > /dev/null 2>&1
    sleep 1
    for n in plms sensor_mgr pump_mgr control_loop ai_advisor gateway chaos hl_ctl; do slay $n > /dev/null 2>&1; done
    ;;
*)
    echo "usage: sh $0 up|ac1|ac2 [N]|ac6|down"
    ;;
esac
