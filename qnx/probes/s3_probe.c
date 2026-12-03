/* s3_probe: Stage 3 experiments for the rt-design.md section 12 checks.
 * Each mode prints measured numbers; nothing here is part of the product.
 *
 *   s3_probe kill <path>              print t_ns, SIGKILL the server of <path>
 *   s3_probe timeout [pool1]          timer_timeout() vs a stuck handler
 *   s3_probe errno <path> [respawn-cmd]  read()/open() errno and time after a kill
 *   s3_probe pi [nopool]              priority inheritance at a busy server
 *   s3_probe pulses                   timer pulses queued during a stall
 *   s3_probe ceiling                  priority ceiling for a non-root uid
 *   s3_probe pumpflags                pump EXPIRED/CAPPED reporting (control_loop stopped) */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <spawn.h>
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
#include <sys/siginfo.h>
#include <sys/wait.h>

#include "../hl_qnx.h"

#define US(x) ((long long)((x) / 1000))

static volatile int g_sleep_ms;
static volatile int g_spin_ms;

static int64_t cpu_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void spin_cpu(int ms)
{
    int64_t end = cpu_ns() + (int64_t)ms * 1000000LL;
    while (cpu_ns() < end) {
    }
}

static void spin_wall(int ms)
{
    int64_t end = hl_now_ns() + (int64_t)ms * 1000000LL;
    while (hl_now_ns() < end) {
    }
}

static void set_prio(int policy, int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), policy, &sp);
    if (rc != EOK) {
        fprintf(stderr, "setschedparam %d: %s\n", prio, strerror(rc));
    }
}

/* ---- in-process probe server ---- */
static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;

static int g_use_custom_unblock;
static int probe_unblock(resmgr_context_t *ctp, io_pulse_t *msg, void *ocb)
{
    (void)msg;
    (void)ocb;
    struct _msg_info info;
    int irc = MsgInfo(ctp->rcvid, &info);
    fprintf(stderr, "probe: unblock handler called, rcvid=%ld MsgInfo=%d unblock_req=%d\n", (long)ctp->rcvid,
            irc, irc != -1 && (info.flags & _NTO_MI_UNBLOCK_REQ) != 0);
    /* PROBE_ERR=m1 tries MsgError(rcvid, -1), which a review claimed delivers the stored unblock errno. */
    const int uerr = getenv("PROBE_ERR") != NULL ? -1 : ETIMEDOUT;
    if (MsgError(ctp->rcvid, uerr) == -1) {
        fprintf(stderr, "probe: MsgError failed: %s\n", strerror(errno));
    }
    return _RESMGR_NOREPLY;
}

static int probe_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if (g_sleep_ms > 0) {
        struct timespec nap = { g_sleep_ms / 1000, (g_sleep_ms % 1000) * 1000000L };
        nanosleep(&nap, NULL);
    }
    if (g_spin_ms > 0) {
        spin_cpu(g_spin_ms);
    }
    static char one[] = "x";
    _IO_SET_READ_NBYTES(ctp, 1);
    SETIOV(ctp->iov, one, 1);
    return _RESMGR_NPARTS(1);
}

static void start_server(const char *path, int pool_threads)
{
    dispatch_t *dpp = dispatch_create();
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_io.read = probe_read;
    if (g_use_custom_unblock) {
        g_io.unblock = probe_unblock;
    }
    /* iofunc_func_init() already installed iofunc_unblock_default. */
    iofunc_attr_init(&g_attr, S_IFNAM | 0666, NULL, NULL);
    resmgr_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.nparts_max = 1;
    ra.msg_max_size = 256;
    if (dpp == NULL || resmgr_attach(dpp, &ra, path, _FTYPE_ANY, 0, &g_connect, &g_io, &g_attr) == -1) {
        perror("probe attach");
        exit(1);
    }
    thread_pool_attr_t ta;
    memset(&ta, 0, sizeof ta);
    ta.handle = dpp;
    ta.context_alloc = dispatch_context_alloc;
    ta.block_func = dispatch_block;
    ta.unblock_func = dispatch_unblock;
    ta.handler_func = dispatch_handler;
    ta.context_free = dispatch_context_free;
    ta.lo_water = pool_threads;
    ta.hi_water = pool_threads;
    ta.increment = 1;
    ta.maximum = pool_threads > 1 ? 4 : 1;
    thread_pool_t *tp = thread_pool_create(&ta, 0);
    if (tp == NULL) {
        perror("probe pool create");
        exit(1);
    }
    int prc = thread_pool_start(tp);
    fprintf(stderr, "probe: thread_pool_start returned %d\n", prc);
    if (getenv("PROBE_WAIT") != NULL) {
        sleep((unsigned)atoi(getenv("PROBE_WAIT")));
    }
}

/* ---- modes ---- */
static pid_t server_pid(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        return -1;
    }
    struct _server_info info;
    pid_t pid = -1;
    if (ConnectServerInfo(0, fd, &info) != -1) {
        pid = info.pid;
    }
    close(fd);
    return pid;
}

static int mode_kill(const char *path)
{
    pid_t pid = server_pid(path);
    if (pid == -1) {
        fprintf(stderr, "no server at %s\n", path);
        return 1;
    }
    int64_t t = hl_now_ns();
    kill(pid, SIGKILL);
    printf("kill pid=%d t_ns=%lld\n", (int)pid, (long long)t);
    return 0;
}

static int mode_timeout(bool pool1)
{
    hl_pin_inherit(HL_PROOF_CPU);
    /* the server runs in another process: "s3_probe serve 2 300 0" (pool, sleep ms, spin ms) */
    int fd = open("/dev/hl_probe", O_RDONLY);
    if (fd == -1) {
        perror("open");
        return 1;
    }
    /* variant 0: absolute, SEND|REPLY (what control_loop uses); 1: relative;
     * 2: absolute, REPLY only; 3: relative, REPLY only. */
    static const char *const vname[] = { "abs SEND|REPLY", "rel SEND|REPLY", "abs REPLY", "rel REPLY" };
    for (int v = 0; v < 4; v++) {
        for (int i = 0; i < 2; i++) {
            char c;
            int64_t t0 = hl_now_ns();
            const int64_t at = t0 + 2000000LL;
            struct timespec ts;
            unsigned st = (v == 0 || v == 1) ? (_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY) : _NTO_TIMEOUT_REPLY;
            if (v == 0 || v == 2) {
                ts.tv_sec = (time_t)(at / 1000000000LL);
                ts.tv_nsec = (long)(at % 1000000000LL);
            } else {
                ts.tv_sec = 0;
                ts.tv_nsec = 2000000L;
            }
            int trc = timer_timeout(CLOCK_MONOTONIC, ((v == 0 || v == 2) ? TIMER_ABSTIME : 0u) | st, NULL, &ts, NULL);
            int terr = errno;
            ssize_t n = read(fd, &c, 1);
            int e = errno;
            int64_t dt = hl_now_ns() - t0;
            printf("%s [%s] try %d: timer_timeout=%d(errno %d) read=%zd errno=%d (%s) after %lld us (budget 2000 us, handler sleeps)\n",
                   pool1 ? "pool=1" : "pool=2", vname[v], i, trc, trc ? terr : 0, n, n < 0 ? e : 0,
                   n < 0 ? strerror(e) : "ok", US(dt));
        }
    }
    return 0;
}

static int mode_errno(const char *path, char *respawn)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        perror("open");
        return 1;
    }
    char buf[64];
    if (read(fd, buf, sizeof buf) <= 0) {
        perror("first read");
        return 1;
    }
    pid_t pid = server_pid(path);
    int64_t tk = hl_now_ns();
    kill(pid, SIGKILL);
    printf("killed pid %d\n", (int)pid);
    for (int i = 0; i < 3; i++) {
        int64_t t0 = hl_now_ns();
        ssize_t n = read(fd, buf, sizeof buf);
        int e = errno;
        printf("read on old fd #%d: %zd errno=%d (%s) took %lld us, %lld us after kill\n", i, n, e,
               strerror(e), US(hl_now_ns() - t0), US(hl_now_ns() - tk));
    }
    close(fd);
    if (respawn != NULL) {
        pid_t child;
        char *argv[] = { respawn, NULL };
        int64_t ts = hl_now_ns();
        if (posix_spawn(&child, respawn, NULL, NULL, argv, NULL) != 0) {
            perror("spawn");
            return 1;
        }
        int last = -2, fails = 0;
        int64_t first_ok = 0, longest = 0;
        for (;;) {
            int64_t t0 = hl_now_ns();
            int f = open(path, O_RDONLY);
            int e = errno;
            int64_t dt = hl_now_ns() - t0;
            if (dt > longest) {
                longest = dt;
            }
            if (f >= 0) {
                first_ok = hl_now_ns();
                close(f);
                break;
            }
            if (e != last) {
                printf("open() failing: errno=%d (%s) first seen %lld us after respawn\n", e, strerror(e),
                       US(hl_now_ns() - ts));
                last = e;
            }
            fails++;
            if (hl_now_ns() - ts > 3000000000LL) {
                printf("open() still failing after 3 s\n");
                return 1;
            }
        }
        printf("open() failed %d times; OK %lld us after respawn, %lld us after kill; longest single open() %lld us\n",
               fails, US(first_ok - ts), US(first_ok - tk), US(longest));
    } else {
        int64_t t0 = hl_now_ns();
        int f = open(path, O_RDONLY);
        int e = errno;
        printf("open() with no restart: %d errno=%d (%s) took %lld us\n", f, e, strerror(e), US(hl_now_ns() - t0));
    }
    return 0;
}

/* priority inheritance */
static int64_t g_lat_h, g_lat_l;

static void *client_thread(void *arg)
{
    int prio = (int)(intptr_t)arg;
    set_prio(SCHED_FIFO, prio);
    int fd = open("/dev/hl_probe", O_RDONLY);
    char c;
    int64_t t0 = hl_now_ns();
    (void)read(fd, &c, 1);
    int64_t dt = hl_now_ns() - t0;
    if (prio == 50) {
        g_lat_h = dt;
    } else {
        g_lat_l = dt;
    }
    return NULL;
}

static void *burn_thread(void *arg)
{
    (void)arg;
    set_prio(SCHED_FIFO, 20);
    spin_wall(400);
    return NULL;
}

static int mode_pi_run(void)
{
    hl_pin_inherit(HL_PROOF_CPU);
    /* server: "s3_probe serve 1 0 30" in another process, base priority 10 */
    set_prio(SCHED_FIFO, 60);
    pthread_t l, h, b;
    pthread_create(&l, NULL, client_thread, (void *)(intptr_t)10);
    struct timespec nap = { 0, 5000000 };
    nanosleep(&nap, NULL); /* L is now inside the 30 ms CPU spin at prio 10 */
    pthread_create(&b, NULL, burn_thread, NULL);
    nap.tv_nsec = 5000000;
    nanosleep(&nap, NULL); /* burner at 20 starves the server thread (10) */
    pthread_create(&h, NULL, client_thread, (void *)(intptr_t)50);
    pthread_join(h, NULL);
    printf("H (FIFO 50) latency %lld us (L spins 30 ms CPU at 10, burner FIFO 20 for 400 ms)\n", US(g_lat_h));
    pthread_join(l, NULL);
    pthread_join(b, NULL);
    printf("L (FIFO 10) latency %lld us\n", US(g_lat_l));
    printf("verdict: %s\n", g_lat_h < 150000000LL
                                ? "server thread was boosted (H waited ~L remainder + own 30 ms, not the 400 ms burner)"
                                : "NO boost: H waited behind the FIFO 20 burner");
    return 0;
}

static int mode_pulses(void)
{
    hl_pin_inherit(HL_PROOF_CPU);
    set_prio(SCHED_FIFO, 50);
    int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, 50, HL_PULSE_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, 10000000 }, { 0, 10000000 } };
    timer_settime(tid, 0, &its, NULL);
    struct _pulse p;
    MsgReceivePulse(chid, &p, sizeof p, NULL); /* first tick */
    const int64_t t_first = hl_now_ns();
    struct timespec nap = { 0, 105000000 };
    nanosleep(&nap, NULL); /* stall 105 ms: about 10 ticks are due */
    int64_t t_end = hl_now_ns();
    int immediate = 0, total = 0;
    for (int i = 0; i < 20; i++) {
        MsgReceivePulse(chid, &p, sizeof p, NULL);
        total++;
        int64_t off = hl_now_ns() - t_first;
        printf("  pulse %2d at +%lld us (phase vs the 10 ms grid: %lld us)\n", i, US(off), US(off % 10000000LL));
        if (hl_now_ns() - t_end < 2000000LL) {
            immediate++;
        }
    }
    printf("stall 105 ms with 10 ms timer: %d of %d later receives returned within 2 ms of the stall ending "
           "(queued pulses are NOT merged if this is about 10)\n",
           immediate, total);
    return 0;
}

static int mode_ceiling(void)
{
    if (setuid(1000) == -1) {
        perror("setuid");
        return 1;
    }
    for (int prio = 62; prio <= 65; prio++) {
        struct sched_param sp;
        memset(&sp, 0, sizeof sp);
        sp.sched_priority = prio;
        int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        printf("uid %d: SCHED_FIFO %d -> %s\n", (int)getuid(), prio, rc == EOK ? "ok" : strerror(rc));
    }
    return 0;
}

/* serve <pool_threads> <sleep_ms> <spin_ms>: /dev/hl_probe, base priority 10, CPU 1. */
static int mode_serve(int pool, int sleep_ms, int spin_ms)
{
    hl_pin_inherit(HL_PROOF_CPU);
    set_prio(SCHED_FIFO, 10);
    g_sleep_ms = sleep_ms;
    g_use_custom_unblock = getenv("PROBE_UNBLOCK") != NULL;
    g_spin_ms = spin_ms;
    start_server("/dev/hl_probe", pool);
    for (;;) {
        sleep(1000);
    }
    return 0;
}

/* clockperiod <us>: set the system clock period (until reboot or the next call). */
static int mode_clockperiod(long us)
{
    struct _clockperiod cur, want;
    if (ClockPeriod(CLOCK_REALTIME, NULL, &cur, 0) == -1) {
        perror("ClockPeriod get");
        return 1;
    }
    printf("ClockPeriod now %lld us\n", (long long)cur.nsec / 1000);
    memset(&want, 0, sizeof want);
    want.nsec = (uint32_t)us * 1000u;
    if (ClockPeriod(CLOCK_REALTIME, &want, NULL, 0) == -1) {
        perror("ClockPeriod set");
        return 1;
    }
    (void)ClockPeriod(CLOCK_REALTIME, NULL, &cur, 0);
    printf("ClockPeriod set to %lld us\n", (long long)cur.nsec / 1000);
    return 0;
}

/* lowrate [uLh] [seconds]: F3 check. SET a low rate every 10 ms (as the loop
 * does), then GET. Per SET the volume is below 1 nl, so a pump that drops the
 * division remainder at each SET delivers about 0. Needs pump_mgr running. */
static int mode_lowrate(int rate, int secs)
{
    int fd = open(HL_DEV_PUMP, O_RDWR);
    if (fd == -1) {
        perror("open " HL_DEV_PUMP);
        return 1;
    }
    hl_pump_io io;
    int64_t t0 = 0;
    const int64_t end = hl_now_ns() + (int64_t)secs * 1000000000LL;
    int64_t next = hl_now_ns();
    int sets = 0;
    while (hl_now_ns() < end) {
        memset(&io, 0, sizeof io);
        io.rate_ulh = rate;
        io.expire_ns = hl_now_ns() + 50000000LL; /* within the pump's 100 ms limit (L2) */
        io.cap_nl = -1;
        int64_t before = hl_now_ns();
        int rc = devctl(fd, HL_DCMD_PUMP_SET, &io, sizeof io, NULL);
        if (rc != EOK) {
            fprintf(stderr, "SET: %s\n", strerror(rc));
            return 1;
        }
        if (sets == 0) {
            t0 = before;
        }
        sets++;
        next += 10000000LL;
        struct timespec ts = { (time_t)(next / 1000000000LL), (long)(next % 1000000000LL) };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    }
    memset(&io, 0, sizeof io);
    int rc = devctl(fd, HL_DCMD_PUMP_GET, &io, sizeof io, NULL);
    int64_t t1 = hl_now_ns();
    if (rc != EOK) {
        fprintf(stderr, "GET: %s\n", strerror(rc));
        return 1;
    }
    const int64_t expect = (int64_t)((__int128)rate * (t1 - t0) * HL_NL_PER_UL / HL_NS_PER_HOUR);
    const int64_t diff = io.delivered_nl - expect;
    printf("lowrate: %d uL/h, %d SETs, %lld ms: delivered=%lld nl, expected=%lld nl, diff=%lld nl -> %s\n",
           rate, sets, (long long)((t1 - t0) / 1000000), (long long)io.delivered_nl, (long long)expect,
           (long long)diff, (diff >= -2 && diff <= 2) ? "PASS" : "FAIL");
    (void)devctl(fd, HL_DCMD_PUMP_SET, &(hl_pump_io){ .rate_ulh = 0, .cap_nl = -1 }, sizeof(hl_pump_io), NULL);
    return (diff >= -2 && diff <= 2) ? 0 : 1;
}

/* pumpflags: pre-ship review finding 1. A SET that expires at once (and one
 * with cap 0) reports its flag in its own reply, and NOT again in the next
 * SET; GET never clears the flags. Run while control_loop is stopped (it
 * writes the pump every tick). Prints each reply's flags. */
static int pump_set(int fd, int32_t rate, int64_t expire, int64_t cap, const char *what)
{
    hl_pump_io io;
    memset(&io, 0, sizeof io);
    io.rate_ulh = rate;
    io.expire_ns = expire;
    io.cap_nl = cap;
    int rc = devctl(fd, HL_DCMD_PUMP_SET, &io, sizeof io, NULL);
    printf("pumpflags: SET %-34s rc=%d flags=0x%x cur_rate=%d\n", what, rc, io.flags, io.cur_rate_ulh);
    return rc == EOK ? (int)io.flags : -1;
}

static int mode_pumpflags(void)
{
    int fd = open(HL_DEV_PUMP, O_RDWR);
    if (fd == -1) {
        perror("open " HL_DEV_PUMP);
        return 1;
    }
    hl_pump_io g;
    int ok = 1;
    (void)pump_set(fd, 0, hl_now_ns() + 20000000LL, -1, "rate 0 (start clean)");
    /* 1. expires at once: reported in its own reply, not in the next SET */
    ok &= pump_set(fd, 1000, hl_now_ns() - 1, -1, "rate 1000, already expired") == (int)HL_PUMP_F_EXPIRED;
    ok &= pump_set(fd, 0, hl_now_ns() + 20000000LL, -1, "rate 0 (next SET)") == 0;
    /* 2. cap 0: same */
    ok &= pump_set(fd, 1000, hl_now_ns() + 20000000LL, 0, "rate 1000, cap 0") == (int)HL_PUMP_F_CAPPED;
    ok &= pump_set(fd, 0, hl_now_ns() + 20000000LL, -1, "rate 0 (next SET)") == 0;
    /* 3. expiry seen by GET: GET reports it twice (never clears it), then
     * the next SET reports it once and clears it */
    ok &= pump_set(fd, 1000, hl_now_ns() + 5000000LL, -1, "rate 1000, expires in 5 ms") == 0;
    usleep(20000);
    for (int i = 0; i < 2; i++) {
        memset(&g, 0, sizeof g);
        (void)devctl(fd, HL_DCMD_PUMP_GET, &g, sizeof g, NULL);
        printf("pumpflags: GET %-34s flags=0x%x cur_rate=%d\n", i ? "(again)" : "after 20 ms", g.flags, g.cur_rate_ulh);
        ok &= g.flags == HL_PUMP_F_EXPIRED;
    }
    ok &= pump_set(fd, 0, hl_now_ns() + 20000000LL, -1, "rate 0 (reports the expiry)") == (int)HL_PUMP_F_EXPIRED;
    ok &= pump_set(fd, 0, hl_now_ns() + 20000000LL, -1, "rate 0 (next SET)") == 0;
    printf("pumpflags: %s\n", ok ? "PASS" : "FAIL");
    close(fd);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "pumpflags") == 0) {
        return mode_pumpflags();
    }
    if (argc >= 2 && strcmp(argv[1], "lowrate") == 0) {
        return mode_lowrate(argc >= 3 ? atoi(argv[2]) : 100, argc >= 4 ? atoi(argv[3]) : 10);
    }
    if (argc >= 3 && strcmp(argv[1], "clockperiod") == 0) {
        return mode_clockperiod(atol(argv[2]));
    }
    if (argc >= 5 && strcmp(argv[1], "serve") == 0) {
        return mode_serve(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
    }
    if (argc < 2) {
        fprintf(stderr, "usage: s3_probe kill|timeout|errno|pi|pulses|ceiling ...\n");
        return 2;
    }
    const char *m = argv[1];
    if (strcmp(m, "kill") == 0 && argc >= 3) return mode_kill(argv[2]);
    if (strcmp(m, "timeout") == 0) return mode_timeout(argc >= 3 && strcmp(argv[2], "pool1") == 0);
    if (strcmp(m, "errno") == 0 && argc >= 3) return mode_errno(argv[2], argc >= 4 ? argv[3] : NULL);
    if (strcmp(m, "pi") == 0) return mode_pi_run();
    if (strcmp(m, "pulses") == 0) return mode_pulses();
    if (strcmp(m, "ceiling") == 0) return mode_ceiling();
    fprintf(stderr, "s3_probe: bad mode\n");
    return 2;
}
