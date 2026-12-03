#!/bin/sh
# Run ON the VM: show that a CHAOS=0 build answers the chaos devctls with ENOTTY (25).
# Needs the CHAOS=0 binaries in /data/holdline/nochaos (build: make -C qnx CHAOS=0 OUT=../build/qnx/nochaos;
# copy sensor_mgr and ai_advisor) and s4_probe in /data/holdline/bin. QPLMS must be stopped first
# (sh vm-proof-stage4.sh down). The probes run under the types that may connect (policy):
# gateway_t reaches /dev/advisor, chaos_t reaches /dev/sensor. Output: /data/holdline/log/nochaos_probe.out
B=/data/holdline
L=$B/log
: > $L/nochaos_probe.out
cat > $B/nochaos.conf <<EOF
component "sensor_mgr" {
    task "main" {
        command = "$B/nochaos/sensor_mgr"
        args = "-c 1 -o $L/nc_sensor.log"
        stype = "sensor_t"
        exec()
    }
    task "recovery" {
        repair = "NONE"
        max_tries = 1
        wait_time = 0
    }
    start_sequence = ["main"]
}
component "ai_advisor" {
    task "main" {
        command = "$B/nochaos/ai_advisor"
        args = "-c 1 -o $L/nc_ai.log"
        stype = "ai_t"
        exec()
    }
    task "recovery" {
        repair = "NONE"
        max_tries = 1
        wait_time = 0
    }
    start_sequence = ["main"]
}
component "probe_adv" {
    task "main" {
        command = "$B/bin/s4_probe"
        args = "adv-try $L/nochaos_probe.out"
        stype = "gateway_t"
        exec()
    }
    task "recovery" {
        repair = "NONE"
        max_tries = 1
        wait_time = 0
    }
    start_sequence = ["main"]
}
component "probe_sensor" {
    task "main" {
        command = "$B/bin/s4_probe"
        args = "sensor-off $L/nochaos_probe.out"
        stype = "chaos_t"
        exec()
    }
    task "recovery" {
        repair = "NONE"
        max_tries = 1
        wait_time = 0
    }
    start_sequence = ["main"]
}
EOF
on -T plms_t /proc/boot/plms -s all $B/nochaos.conf > $L/nochaos_plms.log 2>&1 &
sleep 6
cat $L/nochaos_probe.out
/proc/boot/plmsctrl listall
