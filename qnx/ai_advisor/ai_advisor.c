/* ai_advisor: the "AI" is a rule-based occlusion-trend detector (FR5). It
 * only reads /dev/sensor and publishes advisories on its own path
 * /dev/advisor. It never sends a command: it has no channel to the loop and,
 * under the security policy, none to /dev/pump (AC6). SCHED_RR 10 on CPU 1,
 * on purpose the same core as the control loop (FR7, rt-design.md section 2).
 *
 *   ai_advisor [-c cpu] [-p prio] [-W] [-X] [-B threads] [-F] [-H] [-o log]
 *   -W  at start, try open(/dev/pump, O_WRONLY) and log the errno (AC6)
 *   -X  only that one attempt, then exit (run it under `on -T ai_t` and under another
 *       type: same binary, only the policy type differs; exit 0 = open worked)
 * Chaos builds only (-DHOLDLINE_CHAOS; other builds have no burn code and answer
 * the devctl with ENOTTY):
 *   -B  start with N burn threads (AC3 saturation; SCHED_RR at -p, default 10)
 *   -F  burn threads are SCHED_FIFO 50 instead (AC4 contrast, rt-design.md 2)
 *   devctl HL_DCMD_ADV_CTL (from the gateway chaos hooks): TRY_PUMP, BURN_*.
 *   The devctl is answered only for the gateway and chaos executables. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../hl_rm.h"

#define SAMPLE_PERIOD_NS 200000000LL /* 5 Hz */
#define RING 5                        /* 1 s of history */
#define ADV_PRESSURE_PA 40000         /* rule: above this and rising fast */
#define ADV_SLOPE_PA_S 3000
#define ADV_CLEAR_SLOPE_PA_S 1000
#define ADV_CLEAR_PRESSURE_PA 30000
#define MAX_BURN 8
#define BURN_MAX_SECONDS 30 /* M3: the demo needs 30 s; a longer burn is refused */

static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;

static pthread_mutex_t g_mu;
static hl_advisory g_adv;

static int g_prio = 10;
#ifdef HOLDLINE_CHAOS
/* A burn start is split in three steps so the handler can always answer
 * (measured 2026-12-02: starting SCHED_FIFO 50 burners from the handler thread
 * preempted it after the first one, so the caller never got a reply and the gateway froze):
 *   1. the handler creates a parked starter thread (errno on failure) and replies,
 *   2. it then releases the starter,
 *   3. the starter (priority above the burners) creates every burner, so all start
 *      together, then joins them and cleans up.
 * A SCHED_FIFO 50 burn starves every thread of CPU 1 below 50, the pool threads
 * included, so BURN_OFF cannot reach us then. It therefore stops by itself after
 * `seconds` (default 30). */
static _Atomic bool g_burn_stop;
static _Atomic bool g_burning;
static sem_t g_burn_go;
static pthread_t g_burn_starter;
static struct { int n, policy, prio, seconds; } g_breq;

static void *burn_thread(void *arg)
{
    char nm[24];
    snprintf(nm, sizeof nm, "ai/burn-%d", (int)(intptr_t)arg);
    (void)pthread_setname_np(pthread_self(), nm);
    const int64_t until = g_breq.seconds > 0 ? hl_now_ns() + (int64_t)g_breq.seconds * 1000000000LL : 0;
    volatile uint64_t x = 0;
    while (!atomic_load_explicit(&g_burn_stop, memory_order_relaxed)) {
        x++;
        if (until != 0 && (x & 0xfffu) == 0 && hl_now_ns() >= until) {
            break;
        }
    }
    return NULL;
}

static void *burn_starter(void *arg)
{
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "ai/burn-start");
    sem_wait(&g_burn_go);
    pthread_t th[MAX_BURN];
    int made = 0;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, g_breq.policy);
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = g_breq.prio;
    pthread_attr_setschedparam(&a, &sp);
    for (int i = 0; i < g_breq.n; i++) {
        if (pthread_create(&th[made], &a, burn_thread, (void *)(intptr_t)(i + 1)) == 0) {
            made++;
        }
    }
    printf("ai_advisor: burn on, %d of %d threads, %s %d, %d s\n", made, g_breq.n,
           g_breq.policy == SCHED_FIFO ? "SCHED_FIFO" : "SCHED_RR", g_breq.prio, g_breq.seconds);
    fflush(stdout);
    for (int i = 0; i < made; i++) {
        pthread_join(th[i], NULL);
    }
    printf("ai_advisor: burn off\n");
    fflush(stdout);
    atomic_store(&g_burning, false);
    return NULL;
}

/* Step 1: returns 0 or an errno (EINVAL, EBUSY, or why the starter could not be created). */
static int burn_prepare(int n, int policy, int prio, int seconds)
{
    if (n < 1 || n > MAX_BURN || seconds < 0 || seconds > BURN_MAX_SECONDS) {
        return EINVAL;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&g_burning, &expected, true)) {
        return EBUSY;
    }
    atomic_store(&g_burn_stop, false);
    g_breq.n = n;
    g_breq.policy = policy;
    g_breq.prio = prio;
    g_breq.seconds = seconds;
    sem_init(&g_burn_go, 0, 0);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, policy);
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio + 5 > 63 ? 63 : prio + 5; /* above the burners it creates */
    pthread_attr_setschedparam(&a, &sp);
    int rc = pthread_create(&g_burn_starter, &a, burn_starter, NULL);
    if (rc != 0) {
        atomic_store(&g_burning, false);
        return rc;
    }
    pthread_detach(g_burn_starter);
    return 0;
}

/* Step 2 (after the reply). */
static void burn_go(void)
{
    sem_post(&g_burn_go);
}

static int burn_stop(void)
{
    if (!atomic_load(&g_burning)) {
        return ENOENT;
    }
    atomic_store(&g_burn_stop, true); /* the starter joins the burners and logs */
    return 0;
}
#endif

/* AC6: open /dev/pump for writing. Never writes to it. Returns 0 or errno. */
static int try_pump(void)
{
    int fd = open(HL_DEV_PUMP, O_WRONLY);
    int e = fd == -1 ? errno : 0;
    if (fd != -1) {
        close(fd);
    }
    printf("ai_advisor: AC6 open(%s, O_WRONLY): %s", HL_DEV_PUMP, e == 0 ? "SUCCEEDED" : "REFUSED");
    if (e != 0) {
        printf(" errno=%d (%s)", e, strerror(e));
    }
    printf("\n");
    fflush(stdout);
    return e;
}

/* -W: the pump driver may start after us (QPLMS starts everything at once),
 * and ENOENT proves nothing about the policy. So retry for up to 10 s while
 * the path does not exist, then log the first real answer. */
static void *acheck_thread(void *arg)
{
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "ai/ac6");
    for (int i = 0; i < 100; i++) {
        int fd = open(HL_DEV_PUMP, O_WRONLY);
        if (fd != -1 || errno != ENOENT) {
            if (fd != -1) {
                close(fd);
            }
            break;
        }
        struct timespec nap = { 0, 100000000 };
        nanosleep(&nap, NULL);
    }
    (void)try_pump();
    return NULL;
}

/* Rule-based trend detector. Called by the sampler for each sample. */
static void judge(const int64_t *t, const int32_t *p, int n)
{
    if (n < RING) {
        return;
    }
    const int64_t dt = t[n - 1] - t[0];
    if (dt <= 0) {
        return;
    }
    const int32_t slope = (int32_t)(((int64_t)(p[n - 1] - p[0]) * 1000000000LL) / dt);
    uint64_t logged_id = 0;
    int logkind = 0; /* 1 = new advisory, 2 = cleared; printed after the lock is released */
    pthread_mutex_lock(&g_mu);
    g_adv.pressure_pa = p[n - 1];
    g_adv.slope_pa_s = slope;
    if (!g_adv.active && p[n - 1] >= ADV_PRESSURE_PA && slope >= ADV_SLOPE_PA_S) {
        g_adv.id++;
        g_adv.active = 1;
        g_adv.kind = HL_ADV_OCCLUSION_TREND;
        g_adv.rec_cmd = HL_CMD_STOP; /* a Confirm sends STOP (rule C11 allows it) */
        g_adv.rec_value = 0;
        g_adv.t_ns = t[n - 1];
        logged_id = g_adv.id;
        logkind = 1;
    } else if (g_adv.active && (slope < ADV_CLEAR_SLOPE_PA_S || p[n - 1] < ADV_CLEAR_PRESSURE_PA)) {
        g_adv.active = 0;
        logged_id = g_adv.id;
        logkind = 2;
    }
    pthread_mutex_unlock(&g_mu);
    if (logkind == 1) {
        printf("ai_advisor: ADVISORY id=%" PRIu64 " occlusion trend: %d Pa, %d Pa/s, recommend STOP\n", logged_id,
               p[n - 1], slope);
        fflush(stdout);
    } else if (logkind == 2) {
        printf("ai_advisor: advisory id=%" PRIu64 " cleared\n", logged_id);
        fflush(stdout);
    }
}

static void *sampler_thread(void *arg)
{
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "ai/sampler");
    int fd = -1;
    int64_t t[RING];
    int32_t p[RING];
    int n = 0;
    for (;;) {
        if (fd < 0) {
            fd = open(HL_DEV_SENSOR, O_RDONLY);
        }
        if (fd >= 0) {
            hl_sensor_sample s;
            if (read(fd, &s, sizeof s) == (ssize_t)sizeof s) {
                if (n == RING) {
                    memmove(t, t + 1, sizeof t - sizeof t[0]);
                    memmove(p, p + 1, sizeof p - sizeof p[0]);
                    n--;
                }
                t[n] = s.t_ns;
                p[n] = s.pressure_pa;
                n++;
                judge(t, p, n);
            } else {
                close(fd); /* sensor_mgr died: reopen after QPLMS restarts it */
                fd = -1;
                n = 0;
            }
        }
        struct timespec nap = { 0, (long)SAMPLE_PERIOD_NS };
        nanosleep(&nap, NULL);
    }
    return NULL;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    if (msg->i.nbytes < sizeof(hl_advisory)) {
        return EINVAL;
    }
    hl_advisory a;
    pthread_mutex_lock(&g_mu);
    a = g_adv;
    pthread_mutex_unlock(&g_mu);
    _IO_SET_READ_NBYTES(ctp, (long)sizeof a);
    (void)MsgReply(ctp->rcvid, (int)sizeof a, &a, sizeof a);
    return _RESMGR_NOREPLY;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
#ifndef HOLDLINE_CHAOS
    return ENOSYS; /* the chaos hooks are not in this build */
#else
    if (msg->i.dcmd != HL_DCMD_ADV_CTL) {
        return ENOSYS;
    }
    static const char *const allowed[] = { "gateway", "chaos", NULL };
    if (!hl_caller_is(ctp->info.pid, allowed)) {
        return EPERM;
    }
    if (msg->i.nbytes < (int32_t)sizeof(hl_adv_ctl) ||
        ctp->info.srcmsglen < (int)(sizeof msg->i + sizeof(hl_adv_ctl))) {
        return EMSGSIZE;
    }
    hl_adv_ctl c;
    memcpy(&c, _DEVCTL_DATA(msg->i), sizeof c);
    c.result = 0;
    bool go = false;
    switch (c.op) {
    case HL_ADV_OP_TRY_PUMP: c.result = try_pump(); break;
    case HL_ADV_OP_BURN_RR:
        c.result = burn_prepare(c.arg, SCHED_RR, g_prio, c.seconds > 0 ? c.seconds : 30); /* M3: never unbounded */
        go = c.result == 0;
        break;
    case HL_ADV_OP_BURN_FIFO50:
        c.result = burn_prepare(c.arg, SCHED_FIFO, HL_LOOP_PRIO, c.seconds > 0 ? c.seconds : 30);
        go = c.result == 0;
        break;
    case HL_ADV_OP_BURN_OFF: c.result = burn_stop(); break;
    default: return EINVAL;
    }
    memset(&msg->o, 0, sizeof msg->o);
    memcpy(_DEVCTL_DATA(msg->o), &c, sizeof c);
    msg->o.nbytes = (int32_t)sizeof c;
    if (!go) {
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof c);
    }
    /* Reply first, then let the burners start (they may starve this thread). */
    (void)MsgReply(ctp->rcvid, EOK, &msg->o, sizeof msg->o + sizeof c);
    burn_go();
    return _RESMGR_NOREPLY;
#endif
}

static dispatch_context_t *block_named(dispatch_context_t *ctp)
{
    static __thread bool named;
    if (!named) {
        named = true;
        (void)pthread_setname_np(pthread_self(), "ai/pool");
    }
    return dispatch_block(ctp);
}

int main(int argc, char **argv)
{
    unsigned cpu = HL_PROOF_CPU;
    bool try_at_start = false, fifo = false, hb = false, once = false;
    int burn = 0;
    int opt;
    g_adv.epoch_ns = hl_now_ns();
    const char *logfile = NULL;
    while ((opt = getopt(argc, argv, "c:p:WB:FHo:X")) != -1) {
        switch (opt) {
        case 'c': cpu = (unsigned)atoi(optarg); break;
        case 'p': g_prio = atoi(optarg); break;
        case 'W': try_at_start = true; break;
#ifdef HOLDLINE_CHAOS
        case 'B': burn = atoi(optarg); break;
        case 'F': fifo = true; break;
#endif
        case 'H': hb = true; break;
        case 'X': once = true; break;
        case 'o': logfile = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-c cpu] [-p prio] [-W] [-X] [-B threads] [-F] [-H] [-o log]\n", argv[0]);
            return 2;
        }
    }
    if (cpu >= 32 || g_prio < 1 || g_prio > 63 || burn < 0 || burn > MAX_BURN) {
        fprintf(stderr, "ai_advisor: bad arguments\n");
        return 2;
    }
    if (logfile != NULL && hl_redirect_stdio(logfile) != 0) {
        return 1;
    }
    if (once) {
        return try_pump() == 0 ? 0 : 1;
    }
    (void)pthread_setname_np(pthread_self(), "ai_advisor");
    if (hl_pin_inherit(cpu) == -1) {
        perror("ThreadCtl RUNMASK_GET_AND_SET_INHERIT");
        return 1;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = g_prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    if (rc != EOK) {
        fprintf(stderr, "ai_advisor: pthread_setschedparam: %s\n", strerror(rc));
        return 1;
    }
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&g_mu, &ma);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_io.read = io_read;
    g_io.devctl = io_devctl;
    g_io.unblock = hl_io_unblock;
    iofunc_attr_init(&g_attr, S_IFNAM | 0444, NULL, NULL);
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (hl_attach(dpp, &rattr, HL_DEV_ADVISOR, &g_connect, &g_io, &g_attr) == -1) {
        fprintf(stderr, "ai_advisor: attach %s: %s\n", HL_DEV_ADVISOR, strerror(errno));
        return 1;
    }

    printf("ai_advisor: %s attached, pid %d, cpu %u, SCHED_RR %d\n", HL_DEV_ADVISOR, (int)getpid(), cpu, g_prio);
    fflush(stdout);
    if (try_at_start) {
        pthread_t ct;
        (void)pthread_create(&ct, NULL, acheck_thread, NULL);
    }
#ifdef HOLDLINE_CHAOS
    if (burn > 0) {
        if (burn_prepare(burn, fifo ? SCHED_FIFO : SCHED_RR, fifo ? HL_LOOP_PRIO : g_prio, fifo ? 30 : 0) == 0) {
            burn_go();
        }
    }
#else
    (void)fifo;
#endif
    if (hb) {
        (void)hl_hb_start("ai");
    }
    pthread_t st;
    if (pthread_create(&st, NULL, sampler_thread, NULL) != 0) {
        fprintf(stderr, "ai_advisor: cannot start sampler\n");
        return 1;
    }

    thread_pool_attr_t tattr;
    memset(&tattr, 0, sizeof tattr);
    tattr.handle = dpp;
    tattr.context_alloc = dispatch_context_alloc;
    tattr.block_func = block_named;
    tattr.unblock_func = dispatch_unblock;
    tattr.handler_func = dispatch_handler;
    tattr.context_free = dispatch_context_free;
    tattr.lo_water = 2;
    tattr.hi_water = 4;
    tattr.increment = 1;
    tattr.maximum = 6;
    thread_pool_t *tpp = thread_pool_create(&tattr, POOL_FLAG_EXIT_SELF);
    if (tpp == NULL) {
        perror("thread_pool_create");
        return 1;
    }
    thread_pool_start(tpp);
    return 0;
}
