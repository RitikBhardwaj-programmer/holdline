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

/* pid of the process that serves /dev/sensor now, or -1 */
static pid_t sensor_pid(void)
{
    int fd = open_sensor();
    if (fd == -1) {
        return -1;
    }
    struct _server_info info;
    pid_t pid = ConnectServerInfo(0, fd, &info) == -1 ? -1 : info.pid;
    close(fd);
    return pid;
}

/* After the kill, wait for QPLMS to start a new sensor_mgr: poll every 1 ms until an open of
 * /dev/sensor is served by a different pid (measured restart is 4-10 ms in this VM). The
 * gateway waits for this reply in its single thread (CTL_TIMEOUT_NS 500 ms), so the wait is
 * capped at 200 ms: telemetry pauses for the restart time, at worst 200 ms. */
#define BACK_POLL_NS 1000000L
#define BACK_WAIT_NS 200000000LL

static int do_kill_sensor(hl_chaos_io *c)
{
    pid_t old = sensor_pid();
    if (old == -1) {
        return errno;
    }
    c->old_pid = (int32_t)old;
    c->t_ns = hl_now_ns();
    if (kill(old, SIGKILL) == -1) {
        return errno;
    }
    const int64_t give_up = c->t_ns + BACK_WAIT_NS;
    for (;;) {
        const struct timespec ts = { 0, BACK_POLL_NS };
        (void)nanosleep(&ts, NULL);
        pid_t p = sensor_pid();
        const int64_t now = hl_now_ns();
        if (p != -1 && p != old) {
            c->back_ns = now;
            c->new_pid = (int32_t)p;
            break;
        }
        if (now >= give_up) {
            break; /* back_ns stays 0: not back within the wait */
        }
    }
    printf("chaos: SIGKILL pid %d (sensor_mgr) at t_ns=%lld; new pid %d serves /dev/sensor after %lld us\n",
           (int)old, (long long)c->t_ns, (int)c->new_pid,
           c->back_ns != 0 ? (long long)((c->back_ns - c->t_ns) / 1000) : -1LL);
    fflush(stdout);
    return 0;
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
    c.back_ns = 0;
    c.old_pid = 0;
    c.new_pid = 0;
    switch (c.op) {
    case HL_CHAOS_KILL_SENSOR: c.result = do_kill_sensor(&c); break;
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
