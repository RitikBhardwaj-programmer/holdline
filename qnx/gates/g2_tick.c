/* Gate G2: a 10 ms timer-pulse loop that measures its own jitter.
 * Same shape as the real control loop (rt-design.md sections 2 and 4):
 * SCHED_FIFO 50, pinned to one CPU, a CLOCK_MONOTONIC timer that sends
 * a pulse to a fixed-priority channel, and hl_jitter for the statistics.
 * Run it once idle and once next to g2_burn on the same CPU.
 *
 *   g2_tick [-s seconds] [-t period_us] [-c cpu] [-p prio] [-o hist.csv] [-T]
 *   -T adds TraceEvent user events 1 (tick start) and 2 (tick end), for G4. */
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>
#include <sys/trace.h>

#include "../common/jitter.h"

#define PULSE_TICK (_PULSE_CODE_MINAVAIL + 0)

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void die(const char *what)
{
    fprintf(stderr, "g2_tick: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void print_stat(const char *name, const hl_stat *s)
{
    if (s->count == 0) {
        printf("%s: no samples\n", name);
        return;
    }
    printf("%s: n=%" PRIu64 " min=%" PRId64 " mean=%" PRId64 " max=%" PRId64 " (us)\n",
           name, s->count, s->min / 1000, hl_stat_mean(s) / 1000, s->max / 1000);
}

static void write_hist(const char *file, const hl_jitter *j)
{
    FILE *f = fopen(file, "w");
    if (f == NULL) {
        fprintf(stderr, "g2_tick: cannot write %s: %s\n", file, strerror(errno));
        return;
    }
    fprintf(f, "kind,bin_start_us,count\n");
    for (int i = 0; i <= HL_LATE_BINS; i++) {
        fprintf(f, "late,%d,%" PRIu32 "\n", i * HL_JIT_BIN_NS / 1000, j->late_hist[i]);
    }
    for (int i = 0; i < HL_PERIOD_BINS + 2; i++) {
        long start = (long)(j->period_ns - HL_PERIOD_SPAN_NS) / 1000 + (long)(i - 1) * (HL_JIT_BIN_NS / 1000);
        fprintf(f, "period,%ld,%" PRIu32 "\n", start, j->period_hist[i]);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    int seconds = 60;
    long period_us = 10000;
    int cpu = 1;
    int prio = 50;
    const char *hist = NULL;
    bool trace = false;
    int opt;
    while ((opt = getopt(argc, argv, "s:t:c:p:o:T")) != -1) {
        switch (opt) {
        case 's': seconds = atoi(optarg); break;
        case 't': period_us = atol(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 'o': hist = optarg; break;
        case 'T': trace = true; break;
        default:
            fprintf(stderr, "usage: %s [-s sec] [-t period_us] [-c cpu] [-p prio] [-o hist.csv] [-T]\n", argv[0]);
            return 2;
        }
    }
    if (seconds <= 0 || period_us <= 0 || cpu < 0 || cpu > 31) {
        fprintf(stderr, "g2_tick: bad arguments\n");
        return 2;
    }
    const int64_t period = (int64_t)period_us * 1000;

    (void)pthread_setname_np(pthread_self(), "g2_tick");

    /* Pin before raising priority, so we never run hot on the wrong CPU. */
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << cpu)) == -1) {
        die("ThreadCtl RUNMASK");
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK) {
        errno = rc;
        die("pthread_setschedparam");
    }

    int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_PRIVATE);
    if (chid == -1) {
        die("ChannelCreate");
    }
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        die("ConnectAttach");
    }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        die("timer_create");
    }

    /* Absolute first expiry, so tick 0's expected time is exact. */
    const int64_t t0 = now_ns() + 2 * period;
    struct itimerspec its;
    its.it_value.tv_sec = t0 / 1000000000LL;
    its.it_value.tv_nsec = t0 % 1000000000LL;
    its.it_interval.tv_sec = period / 1000000000LL;
    its.it_interval.tv_nsec = period % 1000000000LL;
    int flags = TIMER_ABSTIME;
#ifdef TIMER_PRECISE
    flags |= TIMER_PRECISE; /* ignore the default timer tolerance */
#endif
    static hl_jitter j;
    if (!hl_jitter_init(&j, t0, period, period / 2)) {
        fprintf(stderr, "g2_tick: bad period\n");
        return 2;
    }
    if (timer_settime(tid, flags, &its, NULL) == -1) {
        die("timer_settime");
    }

    printf("g2_tick: T=%ld us, D=%ld us, cpu %d, SCHED_FIFO %d, %d s%s\n",
           period_us, period_us / 2, cpu, prio, seconds, trace ? ", tracing" : "");
    fflush(stdout);

    const int64_t end = t0 + (int64_t)seconds * 1000000000LL;
    struct _pulse pulse;
    for (;;) {
        if (MsgReceivePulse(chid, &pulse, sizeof pulse, NULL) == -1) {
            if (errno == EINTR) {
                continue;
            }
            die("MsgReceivePulse");
        }
        if (pulse.code != PULSE_TICK) {
            continue;
        }
        const int64_t wake = now_ns();
        hl_jitter_tick_info info = hl_jitter_wake(&j, wake);
        if (info.dup) {
            continue;
        }
        if (trace) {
            (void)TraceEvent(_NTO_TRACE_INSERTSUSEREVENT, _NTO_TRACE_USERFIRST + 1,
                             (int)info.n, (int)(info.lateness_ns / 1000));
            (void)TraceEvent(_NTO_TRACE_INSERTSUSEREVENT, _NTO_TRACE_USERFIRST + 2,
                             (int)info.n, 0);
        }
        (void)hl_jitter_done(&j, now_ns());
        if (wake >= end) {
            break;
        }
    }
    (void)timer_delete(tid);

    printf("ticks=%" PRIu64 " misses=%" PRIu64 " skipped=%" PRIu64
           " late_done=%" PRIu64 " dup_pulses=%" PRIu64 "\n",
           j.ticks, j.misses, j.skipped, j.late_done, j.dup_pulses);
    print_stat("lateness", &j.late);
    print_stat("period", &j.period);
    if (hist != NULL) {
        write_hist(hist, &j);
        printf("histograms written to %s\n", hist);
    }
    return j.misses == 0 ? 0 : 3;
}
