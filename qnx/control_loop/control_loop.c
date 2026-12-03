/* control_loop: the real-time core (rt-design.md sections 2-4, 7, 10).
 * SCHED_FIFO 50 on CPU 1. One thread takes the tick pulse, the shutdown
 * pulse and command messages from one fixed-priority channel.
 *
 *   control_loop [-s seconds] [-t period_us] [-p prio] [-c cpu] [-T] [-i] [-o logfile]
 *   -s 0 (default) runs until SIGTERM/SIGINT.  -T adds TraceEvent calls.
 *   -i adds a FIFO 1 spinner thread so the CPU never halts.
 *   -o appends stdout and stderr to a file (QPLMS starts us without a terminal). */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/siginfo.h>
#include <sys/stat.h>

#include "../hl_qnx.h"

/* ---- log ring: the loop pushes records, a low-priority thread prints ---- */
enum { LOG_STATE = 1, LOG_CMD, LOG_MISS, LOG_SENSOR_FAIL, LOG_PUMP_FAIL, LOG_SENSOR_OK, LOG_PUMP_OK, LOG_REARM };
typedef struct {
    int64_t t_ns;
    int32_t kind;
    int32_t a, b, c;
    int64_t x;
} log_rec;

#define LOG_N 4096 /* review finding 9: a contrast run floods it with misses */
static log_rec g_ring[LOG_N];
static _Atomic uint32_t g_head, g_tail;
static _Atomic uint32_t g_dropped;
static _Atomic bool g_log_stop;

static void log_push(int kind, int a, int b, int c, int64_t x)
{
    uint32_t h = atomic_load_explicit(&g_head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&g_tail, memory_order_acquire);
    if (h - t >= LOG_N) {
        atomic_fetch_add_explicit(&g_dropped, 1, memory_order_relaxed);
        return;
    }
    log_rec *r = &g_ring[h % LOG_N];
    r->t_ns = hl_now_ns();
    r->kind = kind;
    r->a = a;
    r->b = b;
    r->c = c;
    r->x = x;
    atomic_store_explicit(&g_head, h + 1, memory_order_release);
}

static const char *res_name(int k)
{
    return k == HL_RES_ACCEPTED ? "ACCEPTED" : k == HL_RES_CLAMPED ? "CLAMPED" : "REJECTED";
}

static void log_print(const log_rec *r)
{
    const long long t = (long long)r->t_ns;
    switch (r->kind) {
    case LOG_STATE:
        printf("t_ns=%lld STATE %s->%s delivered_nl=%lld\n", t, hl_state_name((hl_state)r->a),
               hl_state_name((hl_state)r->b), (long long)r->x);
        break;
    case LOG_CMD:
        /* a = kind, b = result kind, c = reason; x packs requested and applied */
        printf("t_ns=%lld CMD kind=%d -> %s why=%d requested=%d applied=%d\n", t, r->a,
               res_name(r->b), r->c, (int)(int32_t)((uint64_t)r->x >> 32), (int)(int32_t)(r->x & 0xffffffff));
        if (r->b == HL_RES_CLAMPED) {
            printf("t_ns=%lld CLAMP requested=%d applied=%d\n", t, (int)(int32_t)((uint64_t)r->x >> 32),
                   (int)(int32_t)(r->x & 0xffffffff));
        }
        break;
    case LOG_MISS:
        printf("t_ns=%lld DEADLINE_MISS tick=%d lateness_us=%d work_us=%d\n", t, r->a, r->b, r->c);
        break;
    case LOG_REARM:
        printf("t_ns=%lld TIMER_REARM tick=%d lateness_us=%d next_grid=%d\n", t, r->a, r->b, r->c);
        break;
    case LOG_SENSOR_FAIL:
        printf("t_ns=%lld SENSOR_FAIL errno=%d (%s)\n", t, r->a, strerror(r->a));
        break;
    case LOG_PUMP_FAIL:
        printf("t_ns=%lld PUMP_FAIL errno=%d (%s)\n", t, r->a, strerror(r->a));
        break;
    case LOG_SENSOR_OK:
        printf("t_ns=%lld SENSOR_OK\n", t);
        break;
    case LOG_PUMP_OK:
        printf("t_ns=%lld PUMP_OK\n", t);
        break;
    default:
        break;
    }
}

static void log_drain(void)
{
    uint32_t t = atomic_load_explicit(&g_tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_head, memory_order_acquire);
    while (t != h) {
        log_print(&g_ring[t % LOG_N]);
        t++;
        atomic_store_explicit(&g_tail, t, memory_order_release);
    }
    fflush(stdout);
}

static void *log_thread(void *arg)
{
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "control_loop/log");
    while (!atomic_load(&g_log_stop)) {
        log_drain();
        struct timespec nap = { 0, 20000000 };
        nanosleep(&nap, NULL);
    }
    log_drain();
    return NULL;
}

/* ---- globals owned by the loop thread ---- */
static hl_sm g_sm;
static hl_jitter g_j;
static hl_shm *g_shm;
static uint32_t g_seq_local;
static int g_sfd = -1, g_pfd = -1;
static int g_coid_self = -1;
static bool g_trace;
static int g_prio = HL_LOOP_PRIO;
static uint32_t g_rearms;
static bool g_idle_spin;

static void *idle_thread(void *arg)
{
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "control_loop/idle");
    for (;;) {
        __asm__ volatile("pause");
    }
    return NULL;
}
#define HL_REARM_LATE_NS 4000000LL /* re-arm the timer when a wake is this late */

/* Latched fault events, published in every snapshot (hl_qnx.h). Only this thread writes them;
 * readers get them through the seqlock in publish(). */
static struct {
    uint32_t degraded_count;
    uint32_t sensor_fail_count;
    int32_t last_sensor_errno;
    int64_t degraded_t_ns;
    int64_t running_t_ns;
    int64_t sensor_fail_t_ns;
} g_fault;

static void latch_state(hl_state from, hl_state to, int64_t t_ns)
{
    if (to == HL_ST_DEGRADED_SAFE && from != HL_ST_DEGRADED_SAFE) {
        g_fault.degraded_count++;
        g_fault.degraded_t_ns = t_ns;
    } else if (to == HL_ST_RUNNING && from == HL_ST_DEGRADED_SAFE) {
        g_fault.running_t_ns = t_ns;
    }
}

/* Every state change emits HL_TE_STATE and a log line (rt-design.md section 9),
 * also the ones a command makes between ticks. */
static void note_state_change(hl_state before)
{
    if (g_sm.state != before) {
        latch_state(before, g_sm.state, hl_now_ns()); /* RESUME: DEGRADED_SAFE -> RUNNING */
        if (g_trace) {
            hl_trace(HL_TE_STATE, (int)before, (int)g_sm.state);
        }
        log_push(LOG_STATE, (int)before, (int)g_sm.state, 0, g_sm.delivered_nl);
    }
}

static void on_signal(int sig)
{
    (void)sig;
    if (g_coid_self != -1) {
        (void)MsgSendPulse(g_coid_self, g_prio, HL_PULSE_SHUTDOWN, 0);
    }
}

static void publish(const hl_tick_out *out, int64_t pump_delivered, int64_t lateness, int64_t n,
                    const int32_t clamp[2], uint32_t clamp_count)
{
    hl_telemetry d;
    memset(&d, 0, sizeof d);
    d.state = (int32_t)g_sm.state;
    d.rate_ulh = out != NULL ? out->rate_ulh : 0;
    d.delivered_nl = g_sm.delivered_nl;
    d.pump_delivered_nl = pump_delivered;
    d.pressure_pa = g_sm.last_pressure_pa;
    d.profile_id = g_sm.have_profile ? g_sm.profile.id : 0;
    d.alarms = g_sm.alarms;
    d.last_sensor_ok = g_sm.last_sensor_ok;
    d.last_pump_ok = g_sm.last_pump_ok;
    d.bolus_active = g_sm.bolus_active;
    d.bolus_left_nl = g_sm.bolus_left_nl;
    d.tick_n = n;
    d.ticks = g_j.ticks;
    d.misses = g_j.misses;
    d.skipped = g_j.skipped;
    d.dup_pulses = g_j.dup_pulses;
    d.last_lateness_ns = lateness;
    d.clamp_req = clamp[0];
    d.clamp_applied = clamp[1];
    d.clamp_count = clamp_count;
    d.stall_count = g_sm.stall_count;
    d.degraded_count = g_fault.degraded_count;
    d.sensor_fail_count = g_fault.sensor_fail_count;
    d.last_sensor_errno = g_fault.last_sensor_errno;
    d.degraded_t_ns = g_fault.degraded_t_ns;
    d.running_t_ns = g_fault.running_t_ns;
    d.sensor_fail_t_ns = g_fault.sensor_fail_t_ns;
    d.late = g_j.late;
    d.period = g_j.period;
    memcpy(d.late_hist, g_j.late_hist, sizeof d.late_hist);
    memcpy(d.period_hist, g_j.period_hist, sizeof d.period_hist);

    g_seq_local += 2;
    atomic_store_explicit(&g_shm->seq, g_seq_local - 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy(&g_shm->d, &d, sizeof d);
    atomic_store_explicit(&g_shm->seq, g_seq_local, memory_order_release);
}

static hl_shm *shm_setup(int chid)
{
    int fd = shm_open(HL_SHM_NAME, O_RDWR | O_CREAT, 0640);
    if (fd == -1) {
        perror("shm_open");
        return NULL;
    }
    if (ftruncate(fd, (off_t)sizeof(hl_shm)) == -1) {
        perror("ftruncate");
        close(fd);
        return NULL;
    }
    hl_shm *s = mmap(NULL, sizeof(hl_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) {
        perror("mmap");
        return NULL;
    }
    /* A crashed run may have left seq odd. Keep it odd (readers retry) while the
     * payload is zeroed, then make it even, and only then publish
     * (rt-design.md section 7). */
    atomic_store(&s->ready, 0);
    atomic_store(&s->seq, 1);
    memset(&s->d, 0, sizeof s->d);
    atomic_store(&s->seq, 0);
    s->ctl_pid = (int32_t)getpid();
    s->ctl_chid = chid;
    atomic_store_explicit(&s->ready, 1, memory_order_release);
    return s;
}

/* Close a driver fd after a failed call. A timeout is transient: keep the fd,
 * or the next tick would need an open() whose second hop has no timeout
 * (docs/rt-design.md section 12a). Close only when the connection is dead,
 * and arm the timeout first so close() cannot stall the loop. */
static void drop_fd(int *fd, int err, int64_t deadline_ns)
{
    if (*fd < 0 || err == ETIMEDOUT) {
        return;
    }
    hl_arm_timeout(deadline_ns);
    (void)close(*fd);
    *fd = -1;
}

/* Sensor read under the shared 2 ms budget. Records the errno on failure. */
static bool sensor_step(int64_t wake, hl_sensor_sample *s, uint64_t *last_seq, int *err)
{
    const int64_t dl = wake + HL_SENSOR_BUDGET_NS;
    *err = 0;
    if (g_sfd < 0) {
        if (hl_now_ns() >= dl) {
            *err = ETIMEDOUT;
            return false;
        }
        hl_arm_timeout(dl);
        g_sfd = open(HL_DEV_SENSOR, O_RDONLY);
        if (g_sfd < 0) {
            *err = errno;
            return false;
        }
        /* A restarted sensor_mgr counts from 1 again: the sequence check
         * is per connection, or recovery would wait until it passes the old count. */
        *last_seq = 0;
    }
    if (hl_now_ns() >= dl) {
        *err = ETIMEDOUT;
        return false;
    }
    hl_arm_timeout(dl);
    ssize_t n = read(g_sfd, s, sizeof *s);
    if (n != (ssize_t)sizeof *s) {
        *err = n < 0 ? errno : EIO;
        drop_fd(&g_sfd, *err, dl);
        return false;
    }
    if (s->seq <= *last_seq) {
        *err = EAGAIN; /* stale: sequence did not grow */
        return false;
    }
    *last_seq = s->seq;
    if (hl_now_ns() - s->t_ns > HL_PERIOD_NS) {
        *err = ESTALE;
        return false;
    }
    return true;
}

/* Pump write under its own deadline (wake + 4 ms). devctl() returns the
 * error number and does not set errno. */
static bool pump_step(int64_t wake, const hl_tick_out *out, hl_pump_io *st, int *err)
{
    const int64_t dl = wake + HL_PUMP_BUDGET_NS;
    *err = 0;
    if (g_pfd < 0) {
        if (hl_now_ns() >= dl) {
            *err = ETIMEDOUT;
            return false;
        }
        hl_arm_timeout(dl);
        g_pfd = open(HL_DEV_PUMP, O_RDWR);
        if (g_pfd < 0) {
            *err = errno;
            return false;
        }
    }
    if (hl_now_ns() >= dl) {
        *err = ETIMEDOUT;
        return false;
    }
    hl_pump_io tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.rate_ulh = out->rate_ulh;
    tmp.expire_ns = out->expire_ns;
    tmp.cap_nl = out->cap_nl;
    hl_arm_timeout(dl);
    int rc = devctl(g_pfd, HL_DCMD_PUMP_SET, &tmp, sizeof tmp, NULL);
    if (rc != EOK) {
        *err = rc;
        drop_fd(&g_pfd, rc, dl);
        return false; /* *st keeps the last good reply */
    }
    *st = tmp;
    return true;
}

int main(int argc, char **argv)
{
    int seconds = 0;
    long period_us = (long)(HL_PERIOD_NS / 1000);
    unsigned cpu = HL_PROOF_CPU;
    int opt;
    const char *logfile = NULL;
    while ((opt = getopt(argc, argv, "s:t:p:c:Tio:")) != -1) {
        switch (opt) {
        case 's': seconds = atoi(optarg); break;
        case 't': period_us = atol(optarg); break;
        case 'p': g_prio = atoi(optarg); break;
        case 'c': cpu = (unsigned)atoi(optarg); break;
        case 'T': g_trace = true; break;
        case 'i': g_idle_spin = true; break;
        case 'o': logfile = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-s sec] [-t period_us] [-p prio] [-c cpu] [-T]\n", argv[0]);
            return 2;
        }
    }
    if (seconds < 0 || period_us <= 0 || period_us > HL_PUMP_MAX_TTL_NS / (HL_CMD_TTL_PERIODS * 1000) || g_prio < 1 || g_prio > 63 || cpu >= 32) {
        fprintf(stderr, "control_loop: bad arguments\n");
        return 2;
    }
    if (logfile != NULL && (freopen(logfile, "a", stdout) == NULL || freopen(logfile, "a", stderr) == NULL)) {
        return 1;
    }
    const int64_t period = (int64_t)period_us * 1000;
    (void)pthread_setname_np(pthread_self(), "control_loop/tick");

    /* Pin BEFORE creating any thread: the logger thread inherits it. */
    if (hl_pin_inherit(cpu) == -1) {
        perror("ThreadCtl RUNMASK_GET_AND_SET_INHERIT");
        return 1;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = g_prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK) {
        fprintf(stderr, "control_loop: pthread_setschedparam: %s\n", strerror(rc));
        return 1;
    }

    /* Logger: explicit priority 5, below the drivers and the AI. */
    pthread_t lt;
    pthread_attr_t la;
    pthread_attr_init(&la);
    pthread_attr_setinheritsched(&la, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&la, SCHED_RR);
    struct sched_param lsp;
    memset(&lsp, 0, sizeof lsp);
    lsp.sched_priority = 5;
    pthread_attr_setschedparam(&la, &lsp);
    if (pthread_create(&lt, &la, log_thread, NULL) != 0) {
        fprintf(stderr, "control_loop: cannot start logger\n");
        return 1;
    }

    /* -i: a FIFO 1 spinner keeps this vCPU out of HLT. Measured 2026-12-02: an
     * idle CPU 1 got 15-38 ms wake stalls in 3 of 5 runs of 30-66 s; with a
     * priority-1 spinner none in 4 runs (docs/vm-notes.md). Inference: waking
     * a halted vCPU through the hypervisor is slow. The AI burn does the same
     * job during AC3; this is for the idle (AC2) case. */
    if (g_idle_spin) {
        pthread_t it;
        pthread_attr_t ia;
        pthread_attr_init(&ia);
        pthread_attr_setinheritsched(&ia, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&ia, SCHED_FIFO);
        struct sched_param isp;
        memset(&isp, 0, sizeof isp);
        isp.sched_priority = 1;
        pthread_attr_setschedparam(&ia, &isp);
        if (pthread_create(&it, &ia, idle_thread, NULL) != 0) {
            fprintf(stderr, "control_loop: cannot start idle spinner\n");
            return 1;
        }
    }

    int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY);
    if (chid == -1) {
        perror("ChannelCreate");
        return 1;
    }
    g_coid_self = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (g_coid_self == -1) {
        perror("ConnectAttach");
        return 1;
    }
    g_shm = shm_setup(chid);
    if (g_shm == NULL) {
        return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    if (!hl_sm_init(&g_sm, period)) {
        fprintf(stderr, "control_loop: hl_sm_init\n");
        return 1;
    }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, g_coid_self, g_prio, HL_PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        perror("timer_create");
        return 1;
    }
    const int64_t t0 = hl_now_ns() + 2 * period;
    if (!hl_jitter_init(&g_j, t0, period, period / 2)) {
        fprintf(stderr, "control_loop: hl_jitter_init\n");
        return 1;
    }
    struct itimerspec its;
    its.it_value.tv_sec = t0 / 1000000000LL;
    its.it_value.tv_nsec = t0 % 1000000000LL;
    its.it_interval.tv_sec = period / 1000000000LL;
    its.it_interval.tv_nsec = period % 1000000000LL;
    int tflags = TIMER_ABSTIME;
#ifdef TIMER_PRECISE
    tflags |= TIMER_PRECISE;
#endif
    publish(NULL, 0, 0, -1, (int32_t[2]){ 0, 0 }, 0);
    printf("control_loop: pid %d chid %d, T=%ld us, D=%ld us, cpu %u, FIFO %d, ClockPeriod ", (int)getpid(),
           chid, period_us, period_us / 2, cpu, g_prio);
    {
        struct _clockperiod cp;
        if (ClockPeriod(CLOCK_REALTIME, NULL, &cp, 0) == 0) {
            printf("%lld us\n", (long long)cp.nsec / 1000);
        } else {
            printf("unknown\n");
        }
    }
    fflush(stdout);
    if (timer_settime(tid, tflags, &its, NULL) == -1) {
        perror("timer_settime");
        return 1;
    }

    const int64_t end = seconds > 0 ? t0 + (int64_t)seconds * 1000000000LL : INT64_MAX;
    union {
        struct _pulse pulse;
        hl_msg_cmd cmd;
    } buf;
    hl_tick_out out;
    memset(&out, 0, sizeof out);
    hl_pump_io pst;
    memset(&pst, 0, sizeof pst);
    uint64_t last_seq = 0;
    bool pump_ok = false;
    bool prev_sensor_ok = true, prev_pump_ok = true;
    int prev_serr = 0, prev_perr = 0;
    int tick_epoch = 0; /* pulse value of the current tick timer */
    int32_t clamp[2] = { 0, 0 };
    uint32_t clamp_count = 0;
    bool running = true;

    while (running) {
        struct _msg_info minfo;
        int rcvid = MsgReceive(chid, &buf, sizeof buf, &minfo);
        if (rcvid == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("MsgReceive");
            break;
        }
        if (rcvid > 0) {
            /* Command from the gateway (Stage 4) or the test tool. Reply at once. */
            if (minfo.msglen == (int)sizeof(hl_msg_cmd) && buf.cmd.type == HL_MSG_CMD) {
                const hl_state before = g_sm.state;
                hl_result r = hl_sm_command(&g_sm, &buf.cmd.cmd);
                note_state_change(before); /* START, STOP and RESUME change state here */
                if (r.kind == HL_RES_CLAMPED) {
                    clamp[0] = r.requested;
                    clamp[1] = r.applied;
                    clamp_count++;
                    if (g_trace) {
                        hl_trace(HL_TE_CLAMP, r.requested, r.applied);
                    }
                }
                log_push(LOG_CMD, (int)buf.cmd.cmd.kind, (int)r.kind, (int)r.why,
                         (int64_t)(((uint64_t)(uint32_t)r.requested << 32) | (uint32_t)r.applied));
                (void)MsgReply(rcvid, EOK, &r, sizeof r);
            } else {
                (void)MsgError(rcvid, ENOSYS);
            }
            continue;
        }
        if (buf.pulse.code == HL_PULSE_SHUTDOWN) {
            running = false;
            continue;
        }
        if (buf.pulse.code != HL_PULSE_TICK) {
            continue;
        }
        if (buf.pulse.value.sival_int != tick_epoch) {
            continue; /* queued by a timer that was replaced by a re-arm: stale */
        }

        /* ---- one tick (rt-design.md section 4) ---- */
        const int64_t wake = hl_now_ns();
        hl_jitter_tick_info info = hl_jitter_wake(&g_j, wake);
        if (info.dup) {
            continue; /* queued duplicate: no I/O, no state step */
        }
        if (g_trace) {
            hl_trace(HL_TE_TICK_START, (int)info.n, (int)(info.lateness_ns / 1000));
        }
        /* Measured 2026-12-02: after a VM stall the kernel's periodic timer kept a
         * phase shift of 5-8 ms for thousands of ticks (every tick then missed D).
         * After a late wake, put the timer back on the absolute grid t0 + g*T. */
        if (info.lateness_ns >= HL_REARM_LATE_NS) {
            const int64_t g = (wake - t0) / period + 1;
            const int64_t next = t0 + g * period;
            struct itimerspec ra = its;
            ra.it_value.tv_sec = next / 1000000000LL;
            ra.it_value.tv_nsec = next % 1000000000LL;
            /* A new timer with a new pulse value (epoch), then delete the old one:
             * pulses the old timer already queued carry the old epoch and are
             * dropped above, so a stale pulse cannot run an extra tick
             * (review finding 5). */
            timer_t ntid;
            SIGEV_PULSE_INIT(&ev, g_coid_self, g_prio, HL_PULSE_TICK, tick_epoch + 1);
            if (timer_create(CLOCK_MONOTONIC, &ev, &ntid) == 0) {
                if (timer_settime(ntid, tflags, &ra, NULL) == 0) {
                    (void)timer_delete(tid);
                    tid = ntid;
                    tick_epoch++;
                } else {
                    (void)timer_delete(ntid);
                }
            }
            g_rearms++;
            log_push(LOG_REARM, (int)info.n, (int)(info.lateness_ns / 1000), (int)g, 0);
        }

        hl_sensor_sample ss;
        int serr = 0;
        bool sensor_ok = sensor_step(wake, &ss, &last_seq, &serr);
        /* Latched fault times use the moment the read finished, not the wake: a kill can land
         * between the wake and sensor_step, and chaos stamps its t_ns just before kill(). A wake
         * stamp would then be earlier than the kill and the dashboard would drop the episode.
         * The state machine still runs on the wake time (in.now_ns). */
        const int64_t step_t = hl_now_ns();
        if (!sensor_ok) {
            g_fault.last_sensor_errno = serr;
            if (prev_sensor_ok) {
                g_fault.sensor_fail_count++;
                g_fault.sensor_fail_t_ns = step_t;
            }
        }
        if (!sensor_ok && (prev_sensor_ok || serr != prev_serr)) {
            log_push(LOG_SENSOR_FAIL, serr, 0, 0, 0); /* first failure, and each new errno */
        } else if (sensor_ok && !prev_sensor_ok) {
            log_push(LOG_SENSOR_OK, 0, 0, 0, 0);
        }
        prev_sensor_ok = sensor_ok;
        prev_serr = sensor_ok ? 0 : serr;

        hl_tick_in in;
        in.now_ns = wake;
        in.sensor_ok = sensor_ok;
        in.pressure_pa = sensor_ok ? ss.pressure_pa : 0;
        in.pump_ok = pump_ok;
        hl_tick_out o;
        memset(&o, 0, sizeof o);
        hl_sm_tick(&g_sm, &in, &o);
        out = o;
        if (o.state_changed) {
            latch_state(o.from, o.to, step_t);
            if (g_trace) {
                hl_trace(HL_TE_STATE, (int)o.from, (int)o.to);
            }
            log_push(LOG_STATE, (int)o.from, (int)o.to, 0, g_sm.delivered_nl);
        }

        int perr = 0;
        pump_ok = pump_step(wake, &o, &pst, &perr);
        if (!pump_ok && (prev_pump_ok || perr != prev_perr)) {
            log_push(LOG_PUMP_FAIL, perr, 0, 0, 0); /* first failure, and each new errno */
        } else if (pump_ok && !prev_pump_ok) {
            log_push(LOG_PUMP_OK, 0, 0, 0, 0);
        }
        prev_pump_ok = pump_ok;
        prev_perr = pump_ok ? 0 : perr;

        publish(&out, pst.delivered_nl, info.lateness_ns, info.n, clamp, clamp_count);
        if (g_trace) {
            hl_trace(HL_TE_TICK_END, (int)info.n, 0);
        }
        const int64_t done_ns = hl_now_ns();
        uint32_t m = hl_jitter_done(&g_j, done_ns);
        if (m != 0 || info.misses != 0) {
            if (g_trace) {
                hl_trace(HL_TE_DEADLINE_MISS, (int)(info.lateness_ns / 1000), (int)info.n);
            }
            log_push(LOG_MISS, (int)info.n, (int)(info.lateness_ns / 1000), (int)((done_ns - wake) / 1000), 0);
        }
        if (wake >= end) {
            running = false;
        }
    }

    (void)timer_delete(tid);
    /* Clean stop: IDLE and a zero rate to the pump. The pump's expiry covers a crash. */
    {
        hl_cmd stop = { HL_CMD_STOP, HL_SRC_OPERATOR, 0 };
        const hl_state before = g_sm.state;
        (void)hl_sm_command(&g_sm, &stop);
        note_state_change(before);
        hl_tick_out z;
        memset(&z, 0, sizeof z);
        z.cap_nl = -1;
        z.expire_ns = hl_now_ns() + period;
        int e;
        (void)pump_step(hl_now_ns(), &z, &pst, &e);
    }
    /* The last snapshot stays in the shm: say that the loop is gone (the gateway shows busy/stale). */
    atomic_store_explicit(&g_shm->ready, 0, memory_order_release);
    atomic_store(&g_log_stop, true);
    pthread_join(lt, NULL);
    printf("control_loop: ticks=%" PRIu64 " misses=%" PRIu64 " skipped=%" PRIu64 " late_done=%" PRIu64
           " dup_pulses=%" PRIu64 " rearms=%u log_dropped=%u delivered_nl=%" PRId64 "\n",
           g_j.ticks, g_j.misses, g_j.skipped, g_j.late_done, g_j.dup_pulses, g_rearms,
           (unsigned)atomic_load(&g_dropped), g_sm.delivered_nl);
    printf("lateness_us: n=%" PRIu64 " min=%" PRId64 " mean=%" PRId64 " max=%" PRId64 "\n", g_j.late.count,
           g_j.late.min / 1000, hl_stat_mean(&g_j.late) / 1000, g_j.late.max / 1000);
    printf("period_us: n=%" PRIu64 " min=%" PRId64 " mean=%" PRId64 " max=%" PRId64 "\n", g_j.period.count,
           g_j.period.min / 1000, hl_stat_mean(&g_j.period) / 1000, g_j.period.max / 1000);
    fflush(stdout);
    return g_j.misses == 0 ? 0 : 3;
}
