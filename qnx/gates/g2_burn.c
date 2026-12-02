/* Gate G2 load (and later the AC4 contrast run): N threads that spin at
 * 100% on one CPU at a given priority and policy.
 *
 *   g2_burn [-n threads] [-p prio] [-f|-r] [-c cpu] [-s seconds]
 *
 * G2 load:  g2_burn -n 2 -p 10 -r -c 1   (below the loop at 50: no effect expected)
 * Contrast: g2_burn -n 2 -p 50 -f -c 1   (equal priority, FIFO: 736/1000 misses measured).
 * Equal-priority RR burners gave 0 misses on the VM (docs/vm-notes.md). */
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/neutrino.h>

static int g_prio = 10;
static int g_policy = SCHED_RR;
static int g_cpu = 1;
static int64_t g_end_ns;

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *spin(void *arg)
{
    char name[16];
    snprintf(name, sizeof name, "burn%d", (int)(intptr_t)arg);
    (void)pthread_setname_np(pthread_self(), name);
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << g_cpu)) == -1) {
        perror("ThreadCtl RUNMASK");
        exit(1);
    }
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = g_prio;
    int rc = pthread_setschedparam(pthread_self(), g_policy, &sp);
    if (rc != EOK) {
        fprintf(stderr, "pthread_setschedparam: %s\n", strerror(rc));
        exit(1);
    }
    volatile uint64_t x = 0;
    while (now_ns() < g_end_ns) {
        for (int i = 0; i < 10000; i++) {
            x++;
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int n = 2;
    int seconds = 60;
    int opt;
    while ((opt = getopt(argc, argv, "n:p:frc:s:")) != -1) {
        switch (opt) {
        case 'n': n = atoi(optarg); break;
        case 'p': g_prio = atoi(optarg); break;
        case 'f': g_policy = SCHED_FIFO; break;
        case 'r': g_policy = SCHED_RR; break;
        case 'c': g_cpu = atoi(optarg); break;
        case 's': seconds = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-n threads] [-p prio] [-f|-r] [-c cpu] [-s sec]\n", argv[0]);
            return 2;
        }
    }
    if (n < 1 || n > 16 || seconds <= 0 || g_cpu < 0 || g_cpu > 31) {
        fprintf(stderr, "g2_burn: bad arguments\n");
        return 2;
    }
    g_end_ns = now_ns() + (int64_t)seconds * 1000000000LL;
    printf("g2_burn: %d threads, %s %d, cpu %d, %d s\n", n,
           g_policy == SCHED_FIFO ? "SCHED_FIFO" : "SCHED_RR", g_prio, g_cpu, seconds);
    fflush(stdout);

    pthread_t t[16];
    for (int i = 0; i < n; i++) {
        int rc = pthread_create(&t[i], NULL, spin, (void *)(intptr_t)i);
        if (rc != EOK) {
            fprintf(stderr, "pthread_create: %s\n", strerror(rc));
            return 1;
        }
    }
    for (int i = 0; i < n; i++) {
        pthread_join(t[i], NULL);
    }
    return 0;
}
