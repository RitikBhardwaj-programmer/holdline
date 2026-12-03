/* gateway: the only process that talks to the outside (rt-design.md sections
 * 2, 3 and 7; protocol in docs/protocol.md). SCHED_RR 12 on CPU 0, off the
 * proof core. One select() loop, plus one thread that only reads /dev/advisor
 * (so a stopped advisor never blocks the loop):
 *   - telemetry out at 20 Hz, from the seqlock shm (max 3 tries, else "busy"),
 *   - advisories out, read from /dev/advisor by the second thread,
 *   - operator commands in -> HL_MSG_CMD to the loop channel,
 *   - a Confirm of an advisory becomes a command with source AI_CONFIRMED;
 *     it passes the same clamp in the loop (AC7).
 * The gateway keeps no infusion state, so a client that disconnects changes
 * nothing (AC8). It has no channel to /dev/pump (secpol, AC5/goal 3).
 *
 *   gateway [-P port] [-c cpu] */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "../hl_qnx.h"
#include "../common/json.h"

#define MAX_CLIENTS 4
#define LINE_MAX_LEN 512
#define TEL_PERIOD_NS 50000000LL   /* 20 Hz */
#define ADV_PERIOD_NS 200000000LL  /* 5 Hz */
#define CTL_TIMEOUT_NS 500000000LL /* the loop answers at once; never wait longer */

typedef struct {
    int fd;
    char buf[LINE_MAX_LEN];
    size_t len;
} client;

static client g_cl[MAX_CLIENTS];
static const hl_shm *g_shm;
static int g_coid = -1;
static int32_t g_coid_pid, g_coid_chid;
static uint64_t g_adv_sent_id;   /* last advisory id sent */
static int64_t g_adv_sent_epoch;
static int64_t g_adv_confirmed_epoch;
static int g_adv_sent_active = -1;
static uint64_t g_adv_confirmed; /* last advisory id a Confirm was used for */
static hl_advisory g_adv;        /* newest advisory read */
static unsigned g_tel_n;
static int64_t g_last_tick = -2;     /* tick_n of the last snapshot */
static int64_t g_last_tick_ns;     /* when it last changed */
#define STALE_NS (3 * TEL_PERIOD_NS)

/* A request id is echoed in every answer: only plain characters, so it cannot break the JSON. */
static bool id_ok(const char *id)
{
    for (; *id != '\0'; id++) {
        const char c = *id;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* ---- output ---- */
static void client_drop(client *c, const char *why)
{
    if (c->fd >= 0) {
        printf("gateway: client closed (%s)\n", why);
        fflush(stdout);
        close(c->fd);
    }
    c->fd = -1;
    c->len = 0;
}

/* One JSON line to one client. A full socket buffer means a slow client: it
 * is dropped, the gateway never waits for it. */
static void send_line(client *c, const char *s, size_t n)
{
    if (c->fd < 0) {
        return;
    }
    ssize_t w = send(c->fd, s, n, 0);
    if (w != (ssize_t)n) {
        client_drop(c, w < 0 ? strerror(errno) : "slow client");
    }
}

static void broadcast(const char *s)
{
    const size_t n = strlen(s);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        send_line(&g_cl[i], s, n);
    }
}

static const char *errname(int e)
{
    switch (e) {
    case 0: return "OK";
    case EPERM: return "EPERM";
    case EACCES: return "EACCES";
    case ENOENT: return "ENOENT";
    case ESRCH: return "ESRCH";
    default: return "other";
    }
}

/* ---- telemetry ---- */
static void send_telemetry(void)
{
    char b[4096];
    if (g_shm == NULL) {
        g_shm = hl_shm_map_ro();
    }
    hl_telemetry t;
    if (g_shm == NULL || !hl_telemetry_read(g_shm, &t)) {
        /* No snapshot at all (loop not up, shm being re-initialised, or 3 torn reads). */
        broadcast("{\"t\":\"telemetry\",\"busy\":true,\"stale\":true}\n");
        return;
    }
    /* The shm keeps its last snapshot when control_loop dies or hangs, so a
     * snapshot whose tick number has not moved for 3 periods is stale (a live
     * loop advances tick_n every 10 ms, also while IDLE). */
    const int64_t now_ns = hl_now_ns();
    if (t.tick_n != g_last_tick) {
        g_last_tick = t.tick_n;
        g_last_tick_ns = now_ns;
    }
    const bool stale = now_ns - g_last_tick_ns >= STALE_NS;
    int n = snprintf(b, sizeof b,
        "{\"t\":\"telemetry\",\"busy\":false,\"stale\":%s,\"state\":\"%s\",\"rate_ulh\":%d,\"delivered_nl\":%" PRId64
        ",\"pump_delivered_nl\":%" PRId64 ",\"pressure_pa\":%d,\"profile\":%d,\"alarms\":%u,"
        "\"sensor_ok\":%u,\"pump_ok\":%u,\"bolus_active\":%u,\"bolus_left_nl\":%" PRId64 ",\"tick\":%" PRId64
        ",\"ticks\":%" PRIu64 ",\"misses\":%" PRIu64 ",\"stalls\":%u,\"skipped\":%" PRIu64 ",\"dup\":%" PRIu64
        ",\"late_us\":{\"min\":%" PRId64 ",\"mean\":%" PRId64 ",\"max\":%" PRId64 "},\"period_us\":{\"min\":%" PRId64
        ",\"mean\":%" PRId64 ",\"max\":%" PRId64 "},\"last_late_us\":%" PRId64
        ",\"clamp\":{\"req\":%d,\"applied\":%d,\"count\":%u}"
        ",\"fault\":{\"degraded_count\":%u,\"degraded_t_ns\":%" PRId64 ",\"running_t_ns\":%" PRId64
        ",\"sensor_fail_count\":%u,\"sensor_fail_t_ns\":%" PRId64 ",\"sensor_errno\":%d},\"t_ns\":%" PRId64,
        stale ? "true" : "false", hl_state_name((hl_state)t.state), t.rate_ulh, t.delivered_nl, t.pump_delivered_nl, t.pressure_pa,
        t.profile_id, t.alarms, t.last_sensor_ok, t.last_pump_ok, t.bolus_active, t.bolus_left_nl, t.tick_n,
        t.ticks, t.misses, t.stall_count, t.skipped, t.dup_pulses, t.late.min / 1000, hl_stat_mean(&t.late) / 1000,
        t.late.max / 1000, t.period.min / 1000, hl_stat_mean(&t.period) / 1000, t.period.max / 1000,
        t.last_lateness_ns / 1000, t.clamp_req, t.clamp_applied, t.clamp_count,
        t.degraded_count, t.degraded_t_ns, t.running_t_ns, t.sensor_fail_count, t.sensor_fail_t_ns,
        t.last_sensor_errno, now_ns);
    if (g_tel_n++ % 10 == 0 && n > 0 && (size_t)n < sizeof b - 1200) {
        n += snprintf(b + n, sizeof b - (size_t)n, ",\"late_hist\":[");
        for (int i = 0; i <= HL_LATE_BINS; i++) {
            n += snprintf(b + n, sizeof b - (size_t)n, "%s%u", i ? "," : "", t.late_hist[i]);
        }
        n += snprintf(b + n, sizeof b - (size_t)n, "],\"period_hist\":[");
        for (int i = 0; i < HL_PERIOD_BINS + 2; i++) {
            n += snprintf(b + n, sizeof b - (size_t)n, "%s%u", i ? "," : "", t.period_hist[i]);
        }
        n += snprintf(b + n, sizeof b - (size_t)n, "]");
    }
    if (n > 0 && (size_t)n < sizeof b - 4) {
        snprintf(b + n, sizeof b - (size_t)n, "}\n");
        broadcast(b);
    }
}

/* ---- advisories ----
 * M4 (pre-ship review): a stopped or starved ai_advisor blocks every open()
 * and read() of /dev/advisor. Only this thread talks to it, so the select
 * loop (telemetry, operator commands) never waits on the advisor. It hands
 * the newest advisory over under g_advq.mu; the main thread does the rest. */
static struct {
    pthread_mutex_t mu;
    hl_advisory a;   /* newest advisory read */
    bool have;       /* a was read since the main thread last took it */
    unsigned opens;  /* +1 per (re)open of /dev/advisor */
} g_advq = { PTHREAD_MUTEX_INITIALIZER, { 0 }, false, 0 };

static void *advisor_thread(void *arg)
{
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "gateway/adv");
    int fd = -1;
    int64_t next = hl_now_ns();
    for (;;) {
        if (fd < 0) {
            fd = open(HL_DEV_ADVISOR, O_RDONLY); /* fails while ai_advisor is not up */
            if (fd >= 0) {
                pthread_mutex_lock(&g_advq.mu);
                g_advq.opens++;
                g_advq.have = false;
                pthread_mutex_unlock(&g_advq.mu);
            }
        }
        if (fd >= 0) {
            hl_advisory a;
            hl_arm_timeout(hl_now_ns() + CTL_TIMEOUT_NS);
            if (read(fd, &a, sizeof a) == (ssize_t)sizeof a) {
                pthread_mutex_lock(&g_advq.mu);
                g_advq.a = a;
                g_advq.have = true;
                pthread_mutex_unlock(&g_advq.mu);
            } else {
                close(fd);
                fd = -1;
            }
        }
        const int64_t now = hl_now_ns();
        next += ADV_PERIOD_NS;
        if (next < now) {
            next = now + ADV_PERIOD_NS;
        }
        struct timespec ts = { (time_t)(next / 1000000000LL), (long)(next % 1000000000LL) };
        (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    }
    return NULL;
}

static void poll_advisor(void)
{
    static unsigned seen_opens;
    hl_advisory a;
    pthread_mutex_lock(&g_advq.mu);
    const unsigned opens = g_advq.opens;
    const bool have = g_advq.have;
    a = g_advq.a;
    g_advq.have = false;
    pthread_mutex_unlock(&g_advq.mu);
    if (opens != seen_opens) {
        seen_opens = opens;
        /* A (re)started advisor counts its ids from 1 again: forget what we sent
         * and what was confirmed. The epoch below also keeps old and new apart. */
        g_adv_sent_id = 0;
        g_adv_sent_active = -1;
        g_adv_sent_epoch = 0;
        memset(&g_adv, 0, sizeof g_adv);
    }
    if (!have) {
        return;
    }
    g_adv = a;
    if (a.id == 0 ||
        (a.id == g_adv_sent_id && a.epoch_ns == g_adv_sent_epoch && a.active == g_adv_sent_active)) {
        return;
    }
    g_adv_sent_id = a.id;
    g_adv_sent_epoch = a.epoch_ns;
    g_adv_sent_active = a.active;
    char b[360];
    snprintf(b, sizeof b,
             "{\"t\":\"advisory\",\"epoch\":%" PRId64 ",\"id\":%" PRIu64 ",\"active\":%d,\"kind\":\"occlusion_trend\",\"pressure_pa\":%d,"
             "\"slope_pa_s\":%d,\"rec\":{\"cmd\":\"%s\",\"value\":%d},\"confirmed\":%s}\n",
             a.epoch_ns, a.id, a.active, a.pressure_pa, a.slope_pa_s, a.rec_cmd == HL_CMD_STOP ? "stop" : "rate",
             a.rec_value, (a.id == g_adv_confirmed && a.epoch_ns == g_adv_confirmed_epoch) ? "true" : "false");
    broadcast(b);
}

/* ---- commands to the loop ---- */
static const char *res_name(int k)
{
    return k == HL_RES_ACCEPTED ? "ACCEPTED" : k == HL_RES_CLAMPED ? "CLAMPED" : "REJECTED";
}

/* Returns 0 and fills *r, or an errno. The coid is re-attached from the shm
 * when the loop (re)started. */
static int send_to_loop(hl_cmd_kind kind, hl_source src, int32_t value, hl_result *r)
{
    if (g_shm == NULL) {
        g_shm = hl_shm_map_ro();
    }
    if (g_shm == NULL || atomic_load(&((hl_shm *)g_shm)->ready) != 1) {
        return ENOENT;
    }
    const int32_t pid = g_shm->ctl_pid, chid = g_shm->ctl_chid;
    if (g_coid != -1 && (pid != g_coid_pid || chid != g_coid_chid)) {
        ConnectDetach(g_coid);
        g_coid = -1;
    }
    if (g_coid == -1) {
        /* H2: the pid comes from a shared memory object; connect only if it
         * really is control_loop, never to whatever process it names. */
        static const char *const loop_exe[] = { "control_loop", NULL };
        if (!hl_caller_is((pid_t)pid, loop_exe)) {
            printf("gateway: refused to connect: pid %d in the shm is not control_loop\n", (int)pid);
            fflush(stdout);
            return EPERM;
        }
        g_coid = ConnectAttach(0, pid, chid, _NTO_SIDE_CHANNEL, 0);
        if (g_coid == -1) {
            return errno;
        }
        g_coid_pid = pid;
        g_coid_chid = chid;
    }
    hl_msg_cmd m;
    memset(&m, 0, sizeof m);
    m.type = HL_MSG_CMD;
    m.cmd.kind = kind;
    m.cmd.source = src;
    m.cmd.value = value;
    memset(r, 0, sizeof *r);
    hl_arm_timeout(hl_now_ns() + CTL_TIMEOUT_NS);
    if (MsgSend(g_coid, &m, sizeof m, r, sizeof *r) == -1) {
        const int e = errno;
        ConnectDetach(g_coid); /* loop restarted or gone: attach again next time */
        g_coid = -1;
        return e;
    }
    return 0;
}

static void reply_cmd(client *c, const char *reqid, int e, const hl_result *r)
{
    char b[256];
    if (e != 0) {
        snprintf(b, sizeof b, "{\"t\":\"result\",\"id\":\"%s\",\"ok\":false,\"errno\":%d,\"errname\":\"%s\"}\n", reqid, e,
                 errname(e));
    } else {
        snprintf(b, sizeof b,
                 "{\"t\":\"result\",\"id\":\"%s\",\"ok\":true,\"result\":\"%s\",\"why\":%d,\"requested\":%d,\"applied\":%d}\n",
                 reqid, res_name(r->kind), (int)r->why, r->requested, r->applied);
    }
    send_line(c, b, strlen(b));
}

static bool parse_kind(const char *s, hl_cmd_kind *k, bool *need_value)
{
    *need_value = true;
    if (strcmp(s, "profile") == 0) *k = HL_CMD_SET_PROFILE;
    else if (strcmp(s, "start") == 0) *k = HL_CMD_START;
    else if (strcmp(s, "rate") == 0) *k = HL_CMD_SET_RATE;
    else if (strcmp(s, "bolus") == 0) *k = HL_CMD_BOLUS;
    else if (strcmp(s, "stop") == 0) { *k = HL_CMD_STOP; *need_value = false; }
    else if (strcmp(s, "resume") == 0) { *k = HL_CMD_RESUME; *need_value = false; }
    else return false;
    return true;
}

/* ---- chaos (only with -DHOLDLINE_CHAOS) ---- */
#ifdef HOLDLINE_CHAOS
static int adv_ctl(int op, int arg, int seconds, int *res)
{
    int fd = open(HL_DEV_ADVISOR, O_RDWR);
    if (fd == -1) {
        return errno;
    }
    hl_adv_ctl c = { op, arg, 0, seconds };
    hl_arm_timeout(hl_now_ns() + CTL_TIMEOUT_NS);
    int e = devctl(fd, HL_DCMD_ADV_CTL, &c, sizeof c, NULL);
    close(fd);
    *res = c.result;
    return e;
}

static int chaos_ctl(int op, hl_chaos_io *c)
{
    memset(c, 0, sizeof *c);
    c->op = op;
    int fd = open(HL_DEV_CHAOS, O_RDWR);
    if (fd == -1) {
        return errno;
    }
    hl_arm_timeout(hl_now_ns() + CTL_TIMEOUT_NS);
    int e = devctl(fd, HL_DCMD_CHAOS, c, sizeof *c, NULL);
    close(fd);
    return e != 0 ? e : c->result;
}

static void do_chaos(client *c, const char *reqid, const char *action, int seconds)
{
    char b[320];
    int e = 0, detail = 0;
    hl_chaos_io cio;
    memset(&cio, 0, sizeof cio);
    if (strcmp(action, "kill_sensor") == 0) {
        /* The reply waits until a new sensor_mgr serves /dev/sensor (chaos.c, at most 200 ms). */
        e = chaos_ctl(HL_CHAOS_KILL_SENSOR, &cio);
        snprintf(b, sizeof b,
                 "{\"t\":\"chaos_result\",\"id\":\"%s\",\"action\":\"%s\",\"ok\":%s,\"errno\":%d,\"t_ns\":%" PRId64
                 ",\"back_ns\":%" PRId64 ",\"old_pid\":%d,\"new_pid\":%d}\n",
                 reqid, action, e == 0 ? "true" : "false", e, cio.t_ns, cio.back_ns, cio.old_pid, cio.new_pid);
        send_line(c, b, strlen(b));
        return;
    } else if (strcmp(action, "occlude") == 0) {
        e = chaos_ctl(HL_CHAOS_OCCLUDE, &cio);
    } else if (strcmp(action, "occlude_off") == 0) {
        e = chaos_ctl(HL_CHAOS_OCCLUDE_OFF, &cio);
    } else if (strcmp(action, "burn_ai") == 0) {
        e = adv_ctl(HL_ADV_OP_BURN_RR, 2, seconds, &detail);
        e = e != 0 ? e : detail; /* detail = errno of the burn request (EBUSY if one runs) */
    } else if (strcmp(action, "burn_ai_fifo") == 0) {
        e = adv_ctl(HL_ADV_OP_BURN_FIFO50, 2, seconds, &detail); /* AC4 contrast: stops by itself (default 30 s) */
        e = e != 0 ? e : detail;
    } else if (strcmp(action, "burn_ai_off") == 0) {
        e = adv_ctl(HL_ADV_OP_BURN_OFF, 0, 0, &detail);
        e = e != 0 ? e : detail;
    } else if (strcmp(action, "ai_pump_write") == 0) {
        e = adv_ctl(HL_ADV_OP_TRY_PUMP, 0, 0, &detail); /* AC6: detail = the AI's open() errno */
        snprintf(b, sizeof b,
                 "{\"t\":\"chaos_result\",\"id\":\"%s\",\"action\":\"%s\",\"ok\":%s,\"ai_open\":\"%s\",\"errno\":%d,"
                 "\"errname\":\"%s\"}\n",
                 reqid, action, e == 0 ? "true" : "false", e != 0 ? "unreachable" : detail == 0 ? "SUCCEEDED" : "REFUSED",
                 e != 0 ? e : detail, errname(e != 0 ? e : detail));
        send_line(c, b, strlen(b));
        return;
    } else if (strcmp(action, "unsafe_bolus") == 0) {
        hl_result r;
        e = send_to_loop(HL_CMD_BOLUS, HL_SRC_DASHBOARD, 20000 /* uL: above every library maximum */, &r);
        reply_cmd(c, reqid, e, &r);
        return;
    } else {
        snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"unknown chaos action\"}\n", reqid);
        send_line(c, b, strlen(b));
        return;
    }
    snprintf(b, sizeof b, "{\"t\":\"chaos_result\",\"id\":\"%s\",\"action\":\"%s\",\"ok\":%s,\"errno\":%d,\"t_ns\":%" PRId64
                          "}\n", reqid, action, e == 0 ? "true" : "false", e, cio.t_ns);
    send_line(c, b, strlen(b));
}
#endif

/* ---- one input line ---- */
/* Exactly one complete flat object per line (protocol.md); anything else
 * changes nothing. The id is not echoed from a broken line. */
static void send_bad_json(client *c)
{
    const char *e = "{\"t\":\"error\",\"id\":\"\",\"msg\":\"bad json\"}\n";
    send_line(c, e, strlen(e));
}

static void handle_line(client *c, const char *line)
{
    char op[16] = "", reqid[24] = "";
    if (!hl_json_line_ok(line)) {
        send_bad_json(c);
        return;
    }
    /* An id that is present but not a string, or too long for reqid (23
     * characters), is refused: a cut id must never run a command. */
    const bool id_bad = hl_json_has(line, "id") && !hl_json_str(line, "id", reqid, sizeof reqid);
    if (id_bad || !id_ok(reqid)) {
        const char *e = "{\"t\":\"error\",\"id\":\"\",\"msg\":\"bad request id\"}\n";
        send_line(c, e, strlen(e));
        return;
    }
    if (!hl_json_str(line, "op", op, sizeof op)) {
        char b[96];
        snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"missing op\"}\n", reqid);
        send_line(c, b, strlen(b));
        return;
    }
    if (strcmp(op, "cmd") == 0) {
        char ks[16] = "", ss[16] = "operator";
        long value = 0;
        hl_cmd_kind kind;
        bool need;
        (void)hl_json_str(line, "source", ss, sizeof ss);
        const bool have_value = hl_json_int(line, "value", &value);
        hl_source src = strcmp(ss, "dashboard") == 0 ? HL_SRC_DASHBOARD : HL_SRC_OPERATOR;
        /* A client cannot claim AI_CONFIRMED: only a Confirm makes that source. */
        if (!hl_json_str(line, "kind", ks, sizeof ks) || !parse_kind(ks, &kind, &need) || (need && !have_value) ||
            value < 0 || value > INT32_MAX) {
            /* a missing, non-numeric or out-of-range value is an error, never a 0 */
            char b[96];
            snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"bad command\"}\n", reqid);
            send_line(c, b, strlen(b));
            return;
        }
        hl_result r;
        int e = send_to_loop(kind, src, (int32_t)value, &r);
        reply_cmd(c, reqid, e, &r);
    } else if (strcmp(op, "confirm") == 0) {
        long id = 0;
        hl_result r;
        char b[128];
        long ep = 0;
        const bool have_ep = hl_json_int(line, "epoch", &ep);
        if (!hl_json_int(line, "advisory", &id) || (uint64_t)id != g_adv.id || g_adv.id == 0 || !g_adv.active ||
            (have_ep && (int64_t)ep != g_adv.epoch_ns)) {
            snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"no such active advisory\"}\n", reqid);
            send_line(c, b, strlen(b));
        } else if (g_adv_confirmed == g_adv.id && g_adv_confirmed_epoch == g_adv.epoch_ns) {
            snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"advisory already confirmed\"}\n", reqid);
            send_line(c, b, strlen(b));
        } else if (g_adv.rec_cmd != HL_CMD_STOP) {
            /* M1: the advisor may only recommend STOP; anything else is not
             * forwarded (the loop also refuses an AI rate raise, C11). */
            snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"advisory command not allowed\"}\n", reqid);
            send_line(c, b, strlen(b));
            printf("gateway: refused confirm of advisory %" PRIu64 ": rec_cmd %d is not STOP\n", g_adv.id,
                   (int)g_adv.rec_cmd);
            fflush(stdout);
        } else {
            g_adv_confirmed = g_adv.id; /* one Confirm per advisory */
            g_adv_confirmed_epoch = g_adv.epoch_ns;
            int e = send_to_loop(HL_CMD_STOP, HL_SRC_AI_CONFIRMED, 0, &r);
            reply_cmd(c, reqid, e, &r);
            g_adv_sent_active = -1; /* resend the advisory with confirmed=true */
        }
    } else if (strcmp(op, "dismiss") == 0) {
        long id = 0;
        long dep = 0;
        if (hl_json_int(line, "advisory", &id) && (uint64_t)id == g_adv.id && (!hl_json_int(line, "epoch", &dep) || (int64_t)dep == g_adv.epoch_ns)) {
            g_adv_confirmed = g_adv.id; /* dismissed: no command is ever made from it */
            g_adv_confirmed_epoch = g_adv.epoch_ns;
        }
    } else if (strcmp(op, "chaos") == 0) {
#ifdef HOLDLINE_CHAOS
        char act[24] = "";
        long secs = 0;
        (void)hl_json_str(line, "action", act, sizeof act);
        (void)hl_json_int(line, "seconds", &secs);
        /* M3: burns run at most 30 s (ai_advisor refuses more); 0 = action default */
        do_chaos(c, reqid, act, secs < 0 ? 0 : secs > 30 ? 30 : (int)secs);
#else
        char b[96];
        snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"chaos disabled in this build\"}\n", reqid);
        send_line(c, b, strlen(b));
#endif
    } else {
        char b[96];
        snprintf(b, sizeof b, "{\"t\":\"error\",\"id\":\"%s\",\"msg\":\"unknown op\"}\n", reqid);
        send_line(c, b, strlen(b));
    }
}

static void client_read(client *c)
{
    ssize_t r = recv(c->fd, c->buf + c->len, sizeof c->buf - c->len - 1, 0);
    if (r <= 0) {
        /* A disconnect changes nothing in the infusion (AC8): no command is sent. */
        client_drop(c, r == 0 ? "peer closed" : strerror(errno));
        return;
    }
    c->len += (size_t)r;
    for (;;) {
        char *nl = memchr(c->buf, '\n', c->len);
        if (nl == NULL) {
            break;
        }
        *nl = '\0';
        if (memchr(c->buf, '\0', (size_t)(nl - c->buf)) != NULL) {
            send_bad_json(c); /* a NUL would hide the rest of the line from the check */
        } else {
            handle_line(c, c->buf);
        }
        if (c->fd < 0) {
            return;
        }
        const size_t used = (size_t)(nl - c->buf) + 1;
        memmove(c->buf, c->buf + used, c->len - used);
        c->len -= used;
    }
    if (c->len >= sizeof c->buf - 1) {
        client_drop(c, "line too long");
    }
}

int main(int argc, char **argv)
{
    int port = HL_GW_PORT;
    unsigned cpu = 0;
    int opt;
    const char *logfile = NULL;
    while ((opt = getopt(argc, argv, "P:c:o:")) != -1) {
        switch (opt) {
        case 'P': port = atoi(optarg); break;
        case 'c': cpu = (unsigned)atoi(optarg); break;
        case 'o': logfile = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-P port] [-c cpu] [-o log]\n", argv[0]);
            return 2;
        }
    }
    if (port < 1 || port > 65535 || port == 8765 || cpu >= 32) {
        fprintf(stderr, "gateway: bad arguments\n");
        return 2;
    }
    if (logfile != NULL && hl_redirect_stdio(logfile) != 0) {
        return 1;
    }
    (void)pthread_setname_np(pthread_self(), "gateway");
    signal(SIGPIPE, SIG_IGN);
    if (hl_pin_inherit(cpu) == -1) {
        perror("ThreadCtl RUNMASK_GET_AND_SET_INHERIT");
        return 1;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = 12;
    int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    if (rc != EOK) {
        fprintf(stderr, "gateway: pthread_setschedparam: %s\n", strerror(rc));
        return 1;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        g_cl[i].fd = -1;
    }
    /* Inherits CPU 0 and SCHED_RR 12 from this thread. */
    pthread_t adv_tid;
    rc = pthread_create(&adv_tid, NULL, advisor_thread, NULL);
    if (rc != EOK) {
        fprintf(stderr, "gateway: pthread_create: %s\n", strerror(rc));
        return 1;
    }
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == -1) {
        perror("socket");
        return 1;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    fcntl(ls, F_SETFL, fcntl(ls, F_GETFL) | O_NONBLOCK); /* accept() must never block the select loop */
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) == -1 || listen(ls, 4) == -1) {
        perror("bind/listen");
        return 1;
    }
    printf("gateway: listening on tcp %d, pid %d, cpu %u, SCHED_RR 12%s\n", port, (int)getpid(), cpu,
#ifdef HOLDLINE_CHAOS
           ", chaos enabled"
#else
           ""
#endif
    );
    fflush(stdout);

    int64_t next_tel = hl_now_ns(), next_adv = next_tel;
    for (;;) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ls, &rf);
        int maxfd = ls;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (g_cl[i].fd >= 0) {
                FD_SET(g_cl[i].fd, &rf);
                if (g_cl[i].fd > maxfd) {
                    maxfd = g_cl[i].fd;
                }
            }
        }
        int64_t wait = (next_tel < next_adv ? next_tel : next_adv) - hl_now_ns();
        if (wait < 0) {
            wait = 0;
        }
        struct timeval tv = { (time_t)(wait / 1000000000LL), (suseconds_t)((wait % 1000000000LL) / 1000) };
        int n = select(maxfd + 1, &rf, NULL, NULL, &tv);
        if (n > 0) {
            if (FD_ISSET(ls, &rf)) {
                int fd = accept(ls, NULL, NULL);
                if (fd >= 0) {
                    int slot = -1;
                    for (int i = 0; i < MAX_CLIENTS; i++) {
                        if (g_cl[i].fd < 0) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0) {
                        close(fd);
                    } else {
                        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
                        g_cl[slot].fd = fd;
                        g_cl[slot].len = 0;
                        printf("gateway: client connected\n");
                        fflush(stdout);
                        const char *hello = "{\"t\":\"hello\",\"proto\":1}\n";
                        send_line(&g_cl[slot], hello, strlen(hello));
                        g_adv_sent_active = -1; /* resend the current advisory to the new client */
                    }
                }
            }
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (g_cl[i].fd >= 0 && FD_ISSET(g_cl[i].fd, &rf)) {
                    client_read(&g_cl[i]);
                }
            }
        }
        const int64_t now = hl_now_ns();
        if (now >= next_tel) {
            send_telemetry();
            next_tel += TEL_PERIOD_NS;
            if (next_tel < now) {
                next_tel = now + TEL_PERIOD_NS; /* never burst after a stall */
            }
        }
        if (now >= next_adv) {
            poll_advisor();
            next_adv += ADV_PERIOD_NS;
            if (next_adv < now) {
                next_adv = now + ADV_PERIOD_NS;
            }
        }
    }
}
