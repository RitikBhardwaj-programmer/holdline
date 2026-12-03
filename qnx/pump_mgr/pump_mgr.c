/* pump_mgr: serves /dev/pump. Thread-pool resource manager; handlers never
 * block and are O(1). The pump enforces the command itself, lazily on
 * every devctl (rt-design.md section 4, step 6):
 *   - expiry: after expire_ns the rate is 0 (watchdog against a dead loop),
 *   - cap: a command stops at cap_nl of volume (bolus never overshoots).
 * No timer thread, so the AI burn cannot starve it.
 *
 *   pump_mgr [-p path] [-c cpu] [-H]    (-H: QPLMS heartbeat thread, priority 20) */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#define THREAD_POOL_PARAM_T dispatch_context_t
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/resmgr.h>

#include "../hl_rm.h"

static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;

#define NS_PER_HOUR_NL ((__int128)HL_NS_PER_HOUR) /* rate*dt*1000 / 3.6e12 */

static struct {
    pthread_mutex_t mu;
    int32_t rate_ulh;
    int64_t expire_ns;
    int64_t cap_left_nl;   /* -1 = none */
    int64_t last_ns;
    int64_t delivered_nl;
    __int128 rem;          /* remainder of the integer division, carried */
    uint32_t flags;
} P;

/* Caller holds P.mu. Integrate flow from last_ns to now, apply expiry/cap.
 * The division remainder P.rem is carried across commands (rt-design.md
 * section 6) and cleared only when the pump stops (rate 0, cap, expiry),
 * as state.c does. */
static void stop_pump(uint32_t flag)
{
    P.rate_ulh = 0;
    P.rem = 0;
    P.flags |= flag;
}

static void advance(int64_t now)
{
    if (P.rate_ulh > 0) {
        if (P.cap_left_nl == 0) {
            stop_pump(HL_PUMP_F_CAPPED);
        } else {
            int64_t to = now;
            const bool expired = now >= P.expire_ns;
            if (expired) {
                to = P.expire_ns;
            }
            if (to > P.last_ns) {
                __int128 num = (__int128)P.rate_ulh * (to - P.last_ns) * HL_NL_PER_UL + P.rem;
                int64_t v = (int64_t)(num / NS_PER_HOUR_NL);
                P.rem = num % NS_PER_HOUR_NL;
                if (P.cap_left_nl >= 0 && v >= P.cap_left_nl) {
                    v = P.cap_left_nl;
                    stop_pump(HL_PUMP_F_CAPPED);
                }
                P.delivered_nl += v;
                if (P.cap_left_nl >= 0) {
                    P.cap_left_nl -= v;
                }
            }
            if (expired && P.rate_ulh > 0) {
                stop_pump(HL_PUMP_F_EXPIRED);
            }
        }
    }
    if (now > P.last_ns) {
        P.last_ns = now;
    }
}

static void fill_status(hl_pump_io *o)
{
    o->delivered_nl = P.delivered_nl;
    o->cur_rate_ulh = P.rate_ulh;
    o->flags = P.flags;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    hl_pump_io io;
    memset(&io, 0, sizeof io);
    const int dcmd = msg->i.dcmd;
    if (dcmd == HL_DCMD_PUMP_SET) {
        /* Only a client that opened for writing may command the pump, and the
         * message must really carry a full hl_pump_io. */
        if ((((iofunc_ocb_t *)ocb)->ioflag & _IO_FLAG_WR) == 0) {
            return EBADF;
        }
        if (msg->i.nbytes < (int32_t)sizeof io ||
            ctp->info.srcmsglen < (int)(sizeof msg->i + sizeof io)) {
            return EMSGSIZE;
        }
        memcpy(&io, _DEVCTL_DATA(msg->i), sizeof io);
        if (io.rate_ulh < 0 || io.rate_ulh > HL_ABS_MAX_RATE_ULH || io.cap_nl < -1) {
            return EINVAL;
        }
        const int64_t now = hl_now_ns();
        /* L2: a command lives at most HL_PUMP_MAX_TTL_NS, so no writer can set
         * a far-future expiry that outlives a dead loop. */
        if (io.expire_ns > now + HL_PUMP_MAX_TTL_NS) {
            return EINVAL;
        }
        pthread_mutex_lock(&P.mu);
        advance(now);
        /* H1: an expiry or cap of the old command is reported in this reply
         * before the new command clears the flags. */
        const uint32_t old_flags = P.flags;
        P.rate_ulh = io.rate_ulh;
        P.expire_ns = io.expire_ns;
        P.cap_left_nl = io.cap_nl;
        P.flags = 0;
        if (io.rate_ulh == 0) {
            P.rem = 0;
        }
        advance(now); /* an already-expired or zero-cap command drops to 0 at once */
        fill_status(&io);
        io.flags |= old_flags;
        /* Reported now; a new command that expired or capped at once must not
         * report it again in the next SET. GET never clears the flags. */
        P.flags = 0;
        pthread_mutex_unlock(&P.mu);
    } else if (dcmd == HL_DCMD_PUMP_GET) {
        if (msg->i.nbytes < (int32_t)sizeof io) {
            return EMSGSIZE; /* the reply would not fit the client's buffer */
        }
        const int64_t now = hl_now_ns();
        pthread_mutex_lock(&P.mu);
        advance(now);
        fill_status(&io);
        pthread_mutex_unlock(&P.mu);
    } else {
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof msg->o);
    memcpy(_DEVCTL_DATA(msg->o), &io, sizeof io);
    msg->o.nbytes = (int32_t)sizeof io;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof io);
}

static dispatch_context_t *block_named(dispatch_context_t *ctp)
{
    static __thread bool named;
    if (!named) {
        named = true;
        (void)pthread_setname_np(pthread_self(), "pump/pool");
    }
    return dispatch_block(ctp);
}

int main(int argc, char **argv)
{
    const char *path = HL_DEV_PUMP;
    unsigned cpu = HL_PROOF_CPU;
    int opt;
    const char *logfile = NULL;
    bool hb = false;
    while ((opt = getopt(argc, argv, "p:c:Ho:")) != -1) {
        switch (opt) {
        case 'p': path = optarg; break;
        case 'c': cpu = (unsigned)atoi(optarg); break;
        case 'H': hb = true; break;
        case 'o': logfile = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-p path] [-c cpu] [-H] [-o log]\n", argv[0]);
            return 2;
        }
    }
    if (logfile != NULL && hl_redirect_stdio(logfile) != 0) {
        return 1;
    }
    (void)pthread_setname_np(pthread_self(), "pump_mgr");
    if (hl_pin_inherit(cpu) == -1) {
        perror("ThreadCtl RUNMASK_GET_AND_SET_INHERIT");
        return 1;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = HL_DRIVER_PRIO;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK) {
        fprintf(stderr, "pump_mgr: pthread_setschedparam: %s\n", strerror(rc));
        return 1;
    }

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&P.mu, &ma);
    P.cap_left_nl = -1;
    P.last_ns = hl_now_ns();

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_io.devctl = io_devctl;
    g_io.unblock = hl_io_unblock; /* see hl_qnx.h: the default one did not unblock */
    iofunc_attr_init(&g_attr, S_IFNAM | 0660, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (hl_attach(dpp, &rattr, path, &g_connect, &g_io, &g_attr) == -1) {
        fprintf(stderr, "pump_mgr: attach %s: %s\n", path, strerror(errno));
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
    tattr.maximum = 8;
    thread_pool_t *tpp = thread_pool_create(&tattr, POOL_FLAG_EXIT_SELF);
    if (tpp == NULL) {
        perror("thread_pool_create");
        return 1;
    }
    if (hb) {
        (void)hl_hb_start("pump");
    }
    printf("pump_mgr: %s attached, pid %d, cpu %u, FIFO %d, pool 2..8\n", path,
           (int)getpid(), cpu, HL_DRIVER_PRIO);
    fflush(stdout);
    thread_pool_start(tpp);
    return 0;
}
