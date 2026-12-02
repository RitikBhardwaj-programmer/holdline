/* sensor_mgr: serves /dev/sensor. Thread-pool resource manager; the
 * handlers never block. The synthetic physics is computed lazily inside
 * io_read from CLOCK_MONOTONIC, so there is no background thread that
 * could compete with the AI burn (rt-design.md section 2).
 *
 *   sensor_mgr [-p path] [-c cpu] */
#include <errno.h>
#include <stdatomic.h>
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

#include "../hl_qnx.h"

static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;
static _Atomic uint64_t g_seq;
static int64_t g_start_ns;

/* Synthetic pressure: 20 kPa base plus a +-5 kPa triangle wave, 4 s period.
 * Always far below the 80 kPa occlusion limit. */
static int32_t pressure_at(int64_t now)
{
    int64_t phase = ((now - g_start_ns) / 1000000LL) % 4000; /* ms in 0..3999 */
    int64_t tri = phase < 2000 ? phase : 4000 - phase;        /* 0..2000..0 */
    return (int32_t)(15000 + tri * 5); /* 15000..25000 Pa */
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
    if (msg->i.nbytes < sizeof(hl_sensor_sample)) {
        return EINVAL;
    }
    hl_sensor_sample s;
    s.t_ns = hl_now_ns();
    s.seq = atomic_fetch_add_explicit(&g_seq, 1, memory_order_relaxed) + 1;
    s.pressure_pa = pressure_at(s.t_ns);
    s.flow_ulh = 0;
    _IO_SET_READ_NBYTES(ctp, (long)sizeof s);
    /* A failed reply (the client was unblocked first) must not be answered
     * again by the resmgr library: always NOREPLY. */
    (void)MsgReply(ctp->rcvid, (int)sizeof s, &s, sizeof s);
    return _RESMGR_NOREPLY;
}

/* Name every pool thread once, then block as usual. */
static dispatch_context_t *block_named(dispatch_context_t *ctp)
{
    static __thread bool named;
    if (!named) {
        named = true;
        (void)pthread_setname_np(pthread_self(), "sensor/pool");
    }
    return dispatch_block(ctp);
}

int main(int argc, char **argv)
{
    const char *path = HL_DEV_SENSOR;
    unsigned cpu = HL_PROOF_CPU;
    int opt;
    while ((opt = getopt(argc, argv, "p:c:")) != -1) {
        switch (opt) {
        case 'p': path = optarg; break;
        case 'c': cpu = (unsigned)atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p path] [-c cpu]\n", argv[0]);
            return 2;
        }
    }
    (void)pthread_setname_np(pthread_self(), "sensor_mgr");

    /* Pin first: every pool thread inherits the mask (rt-design.md section 2). */
    if (hl_pin_inherit(cpu) == -1) {
        perror("ThreadCtl RUNMASK_GET_AND_SET_INHERIT");
        return 1;
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = HL_DRIVER_PRIO;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK) {
        fprintf(stderr, "sensor_mgr: pthread_setschedparam: %s\n", strerror(rc));
        return 1;
    }
    g_start_ns = hl_now_ns();

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_io.read = io_read;
    g_io.unblock = hl_io_unblock; /* see hl_qnx.h: the default one did not unblock */
    iofunc_attr_init(&g_attr, S_IFNAM | 0444, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_connect, &g_io, &g_attr) == -1) {
        fprintf(stderr, "sensor_mgr: attach %s: %s\n", path, strerror(errno));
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
    printf("sensor_mgr: %s attached, pid %d, cpu %u, FIFO %d, pool 2..8\n", path,
           (int)getpid(), cpu, HL_DRIVER_PRIO);
    fflush(stdout);
    thread_pool_start(tpp);
    return 0;
}
