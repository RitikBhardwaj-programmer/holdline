/* Helpers for the resource-manager processes (sensor_mgr, pump_mgr,
 * ai_advisor, chaos): attach through secpol, optional QPLMS heartbeat.
 * Needs -lsecpol -lplms. QNX only. */
#ifndef HOLDLINE_RM_H
#define HOLDLINE_RM_H

#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <unistd.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#define THREAD_POOL_PARAM_T dispatch_context_t
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <secpol/secpol.h>
#include <fsp/plms.h>

#include "hl_qnx.h"

/* secpol_resmgr_attach() works with and without a loaded policy (measured in
 * gate G1) and applies the policy's allow_attach rule when there is one. */
static inline int hl_attach(dispatch_t *dpp, resmgr_attr_t *ra, const char *path,
                            resmgr_connect_funcs_t *c, resmgr_io_funcs_t *io, iofunc_attr_t *a)
{
    return secpol_resmgr_attach(NULL, dpp, ra, path, _FTYPE_ANY, 0, c, io, a, NULL);
}

/* Chaos hooks answer only the processes that are meant to call them. The
 * secpol policy limits who can connect, but not which devctl they send, so
 * the handler also checks the caller's executable (/proc/<pid>/exefile)
 * against a NULL-terminated list of base names. Fails closed. */
static inline bool hl_caller_is(pid_t pid, const char *const *allowed)
{
    char path[48];
    char buf[160];
    snprintf(path, sizeof path, "/proc/%d/exefile", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        return false;
    }
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    const char *base = strrchr(buf, '/');
    base = base != NULL ? base + 1 : buf;
    for (; *allowed != NULL; allowed++) {
        if (strcmp(base, *allowed) == 0) {
            return true;
        }
    }
    return false;
}

/* QPLMS heartbeat thread (rt-design.md section 2: any thread a driver must
 * have runs at priority 20, above the AI at 10, so CPU 1 has no base-priority
 * work). It sends fsp_plms_WatchdogHeartbeat() every 100 ms. Whether QPLMS
 * checks it depends on a `watchdog` task in plms.conf. */
static const char *g_hb_name;

static void *hl_hb_thread(void *arg)
{
    (void)arg;
    char nm[32];
    snprintf(nm, sizeof nm, "%s/hb", g_hb_name);
    (void)pthread_setname_np(pthread_self(), nm);
    errno = 0;
    fsp_plms_HandleType *h = fsp_plms_Connect("plms", FSP_PLMS_SETUP_PROCESS_HB);
    if (h == NULL) {
        fprintf(stderr, "%s: fsp_plms_Connect failed (errno %d): heartbeat off\n", g_hb_name, errno);
        return NULL;
    }
    printf("%s: QPLMS heartbeat connected\n", g_hb_name);
    fflush(stdout);
    for (unsigned n = 0;; n++) {
        fsp_ResultType r = fsp_plms_WatchdogHeartbeat(h);
        if (n == 0 || (r != FSP_OK && n % 50 == 0)) {
            printf("%s: heartbeat #%u result %d\n", g_hb_name, n, (int)r);
            fflush(stdout);
        }
        struct timespec nap = { 0, 100000000 };
        nanosleep(&nap, NULL);
    }
    return NULL;
}

static inline int hl_hb_start(const char *name)
{
    g_hb_name = name;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_RR);
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = 20;
    pthread_attr_setschedparam(&a, &sp);
    return pthread_create(&t, &a, hl_hb_thread, NULL);
}

#endif
