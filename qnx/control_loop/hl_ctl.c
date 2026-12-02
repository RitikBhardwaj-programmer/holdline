/* hl_ctl: test tool for Stage 3. Sends a command to control_loop (the
 * stand-in for the Stage 4 gateway) or prints telemetry and pump status.
 *
 *   hl_ctl status
 *   hl_ctl pump
 *   hl_ctl profile <id> | start <uLh> | rate <uLh> | bolus <uL> | stop | resume
 *   Optional last argument: operator | dashboard | ai   (default operator) */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include "../hl_qnx.h"

static int cmd_main(hl_cmd_kind kind, int32_t value, hl_source src)
{
    int fd = shm_open(HL_SHM_NAME, O_RDONLY, 0);
    if (fd == -1) {
        perror("shm_open");
        return 1;
    }
    const hl_shm *s = mmap(NULL, sizeof(hl_shm), PROT_READ, MAP_SHARED, fd, 0);
    if (s == MAP_FAILED || atomic_load(&((hl_shm *)s)->ready) != 1) {
        fprintf(stderr, "hl_ctl: telemetry not ready\n");
        return 1;
    }
    int coid = ConnectAttach(0, s->ctl_pid, s->ctl_chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        perror("ConnectAttach");
        return 1;
    }
    hl_msg_cmd m;
    memset(&m, 0, sizeof m);
    m.type = HL_MSG_CMD;
    m.cmd.kind = kind;
    m.cmd.source = src;
    m.cmd.value = value;
    hl_result r;
    memset(&r, 0, sizeof r);
    if (MsgSend(coid, &m, sizeof m, &r, sizeof r) == -1) {
        perror("MsgSend");
        return 1;
    }
    static const char *const names[] = { "", "ACCEPTED", "CLAMPED", "REJECTED" };
    printf("result=%s why=%d requested=%d applied=%d\n", names[r.kind <= 3 ? r.kind : 0], (int)r.why,
           r.requested, r.applied);
    return 0;
}

static int status_main(void)
{
    int fd = shm_open(HL_SHM_NAME, O_RDONLY, 0);
    if (fd == -1) {
        perror("shm_open");
        return 1;
    }
    const hl_shm *s = mmap(NULL, sizeof(hl_shm), PROT_READ, MAP_SHARED, fd, 0);
    hl_telemetry t;
    if (s == MAP_FAILED || !hl_telemetry_read(s, &t)) {
        fprintf(stderr, "hl_ctl: telemetry busy or not mapped\n");
        return 1;
    }
    printf("state=%s rate_ulh=%d delivered_nl=%" PRId64 " pump_delivered_nl=%" PRId64
           " pressure_pa=%d profile=%d alarms=0x%x sensor_ok=%u pump_ok=%u bolus=%u bolus_left_nl=%" PRId64
           "\n",
           hl_state_name((hl_state)t.state), t.rate_ulh, t.delivered_nl, t.pump_delivered_nl,
           t.pressure_pa, t.profile_id, t.alarms, t.last_sensor_ok, t.last_pump_ok, t.bolus_active,
           t.bolus_left_nl);
    printf("ticks=%" PRIu64 " misses=%" PRIu64 " skipped=%" PRIu64 " dup=%" PRIu64
           " lateness_us min/mean/max=%" PRId64 "/%" PRId64 "/%" PRId64 " clamp=%d->%d (x%u)\n",
           t.ticks, t.misses, t.skipped, t.dup_pulses, t.late.min / 1000, hl_stat_mean(&t.late) / 1000,
           t.late.max / 1000, t.clamp_req, t.clamp_applied, t.clamp_count);
    return 0;
}

static int pump_main(void)
{
    int fd = open(HL_DEV_PUMP, O_RDWR);
    if (fd == -1) {
        perror("open " HL_DEV_PUMP);
        return 1;
    }
    hl_pump_io io;
    memset(&io, 0, sizeof io);
    int rc = devctl(fd, HL_DCMD_PUMP_GET, &io, sizeof io, NULL);
    if (rc != EOK) {
        fprintf(stderr, "devctl: %s\n", strerror(rc));
        return 1;
    }
    printf("pump delivered_nl=%" PRId64 " cur_rate_ulh=%d flags=0x%x\n", io.delivered_nl, io.cur_rate_ulh,
           io.flags);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: hl_ctl status|pump|profile N|start N|rate N|bolus N|stop|resume [source]\n");
        return 2;
    }
    const char *c = argv[1];
    if (strcmp(c, "status") == 0) {
        return status_main();
    }
    if (strcmp(c, "pump") == 0) {
        return pump_main();
    }
    hl_cmd_kind kind;
    int need_value = 1;
    if (strcmp(c, "profile") == 0) kind = HL_CMD_SET_PROFILE;
    else if (strcmp(c, "start") == 0) kind = HL_CMD_START;
    else if (strcmp(c, "rate") == 0) kind = HL_CMD_SET_RATE;
    else if (strcmp(c, "bolus") == 0) kind = HL_CMD_BOLUS;
    else if (strcmp(c, "stop") == 0) { kind = HL_CMD_STOP; need_value = 0; }
    else if (strcmp(c, "resume") == 0) { kind = HL_CMD_RESUME; need_value = 0; }
    else {
        fprintf(stderr, "hl_ctl: unknown command %s\n", c);
        return 2;
    }
    int argi = 2;
    int32_t value = 0;
    if (need_value) {
        if (argc < 3) {
            fprintf(stderr, "hl_ctl: %s needs a value\n", c);
            return 2;
        }
        value = (int32_t)atol(argv[argi++]);
    }
    hl_source src = HL_SRC_OPERATOR;
    if (argi < argc) {
        if (strcmp(argv[argi], "dashboard") == 0) src = HL_SRC_DASHBOARD;
        else if (strcmp(argv[argi], "ai") == 0) src = HL_SRC_AI_CONFIRMED;
    }
    return cmd_main(kind, value, src);
}
