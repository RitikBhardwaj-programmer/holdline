/* chaos: test tooling for the demo (FR9). Built only with -DHOLDLINE_CHAOS and
 * started only by the chaos QPLMS config. It serves /dev/chaos; the gateway
 * forwards a dashboard "chaos" request to it. Actions it does itself:
 *   KILL_SENSOR   SIGKILL the process that serves /dev/sensor (AC2)
 *   OCCLUDE       make /dev/sensor's pressure ramp up (the AI advisory demo)
 *   OCCLUDE_OFF   back to the normal wave
 * The other chaos actions need no extra process: the gateway sends the
 * unsafe bolus to the loop (clamp, AC5), and asks ai_advisor over
 * /dev/advisor to burn CPU or to try /dev/pump (AC3, AC6).
 * chaos has no channel to /dev/pump or the loop (policy). It may connect to
 * /dev/sensor: that is how it learns the pid and sets the ramp.
 *
 *   chaos [-c cpu] */
#ifndef HOLDLINE_CHAOS
#error "chaos is built only with -DHOLDLINE_CHAOS"
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../hl_rm.h"

static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;

/* Every call to the sensor driver gets a 2 s budget: a hung sensor_mgr must not
 * hold this thread (and so the gateway's request) forever. The server is a thread
 * pool with hl_io_unblock, like the other drivers. */
#define CALL_BUDGET_NS 2000000000LL

static int open_sensor(void)
{
    hl_arm_timeout(hl_now_ns() + CALL_BUDGET_NS);
    return open(HL_DEV_SENSOR, O_RDONLY);
}

static int do_kill_sensor(int64_t *t)
{
    int fd = open_sensor();
    if (fd == -1) {
        return errno;
    }
    struct _server_info info;
    int e = 0;
    if (ConnectServerInfo(0, fd, &info) == -1) {
        e = errno;
    } else {
        *t = hl_now_ns();
        if (kill(info.pid, SIGKILL) == -1) {
            e = errno;
        } else {
            printf("chaos: SIGKILL pid %d (sensor_mgr) at t_ns=%lld\n", (int)info.pid, (long long)*t);
            fflush(stdout);
        }
    }
    close(fd);
    return e;
}

static int do_occlude(int mode)
{
    int fd = open_sensor();
    if (fd == -1) {
        return errno;
    }
    int32_t m = mode;
    hl_arm_timeout(hl_now_ns() + CALL_BUDGET_NS);
    int e = devctl(fd, HL_DCMD_SENSOR_INJECT, &m, sizeof m, NULL);
    close(fd);
    printf("chaos: occlusion %s (devctl %d)\n", mode ? "ramp on" : "ramp off", e);
    fflush(stdout);
    return e;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    if (msg->i.dcmd != HL_DCMD_CHAOS) {
        return ENOSYS;
    }
    static const char *const allowed[] = { "gateway", NULL };
    if (!hl_caller_is(ctp->info.pid, allowed)) {
        return EPERM; /* only the gateway forwards chaos requests */
    }
    if (msg->i.nbytes < (int32_t)sizeof(hl_chaos_io) ||
        ctp->info.srcmsglen < (int)(sizeof msg->i + sizeof(hl_chaos_io))) {
        return EMSGSIZE;
    }
    hl_chaos_io c;
    memcpy(&c, _DEVCTL_DATA(msg->i), sizeof c);
    c.result = 0;
    c.t_ns = hl_now_ns();
    switch (c.op) {
    case HL_CHAOS_KILL_SENSOR: c.result = do_kill_sensor(&c.t_ns); break;
    case HL_CHAOS_OCCLUDE: c.result = do_occlude(1); break;
    case HL_CHAOS_OCCLUDE_OFF: c.result = do_occlude(0); break;
    default: return EINVAL;
    }
    memset(&msg->o, 0, sizeof msg->o);
    memcpy(_DEVCTL_DATA(msg->o), &c, sizeof c);
    msg->o.nbytes = (int32_t)sizeof c;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof c);
}

int main(int argc, char **argv)
{
    unsigned cpu = 0; /* off the proof core */
    int opt;
    const char *logfile = NULL;
    while ((opt = getopt(argc, argv, "c:o:")) != -1) {
        if (opt == 'c') {
            cpu = (unsigned)atoi(optarg);
        } else if (opt == 'o') {
            logfile = optarg;
        } else {
            fprintf(stderr, "usage: %s [-c cpu] [-o log]\n", argv[0]);
            return 2;
        }
    }
    if (cpu >= 32 || (logfile != NULL && hl_redirect_stdio(logfile) != 0)) {
        return 2;
    }
    (void)pthread_setname_np(pthread_self(), "chaos");
    if (hl_pin_inherit(cpu) == -1) {
        perror("ThreadCtl RUNMASK_GET_AND_SET_INHERIT");
        return 1;
    }
    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_io.devctl = io_devctl;
    g_io.unblock = hl_io_unblock;
    iofunc_attr_init(&g_attr, S_IFNAM | 0660, NULL, NULL);
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (hl_attach(dpp, &rattr, HL_DEV_CHAOS, &g_connect, &g_io, &g_attr) == -1) {
        fprintf(stderr, "chaos: attach %s: %s\n", HL_DEV_CHAOS, strerror(errno));
        return 1;
    }
    printf("chaos: %s attached, pid %d, cpu %u\n", HL_DEV_CHAOS, (int)getpid(), cpu);
    fflush(stdout);
    thread_pool_attr_t tattr;
    memset(&tattr, 0, sizeof tattr);
    tattr.handle = dpp;
    tattr.context_alloc = dispatch_context_alloc;
    tattr.block_func = dispatch_block;
    tattr.unblock_func = dispatch_unblock;
    tattr.handler_func = dispatch_handler;
    tattr.context_free = dispatch_context_free;
    tattr.lo_water = 2;
    tattr.hi_water = 4;
    tattr.increment = 1;
    tattr.maximum = 4;
    thread_pool_t *tpp = thread_pool_create(&tattr, POOL_FLAG_EXIT_SELF);
    if (tpp == NULL) {
        perror("thread_pool_create");
        return 1;
    }
    thread_pool_start(tpp);
    return 0;
}
