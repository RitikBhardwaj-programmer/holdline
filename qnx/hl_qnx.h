/* QNX-only definitions shared by sensor_mgr, pump_mgr, control_loop and the
 * tools (rt-design.md sections 4, 5 and 7). Never include this from
 * qnx/common: that code must build on the host. */
#ifndef HOLDLINE_QNX_H
#define HOLDLINE_QNX_H

#include <devctl.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <sys/trace.h>

#include "common/jitter.h"
#include "common/proto.h"
#include "common/state.h"

#define HL_DEV_SENSOR "/dev/sensor"
#define HL_DEV_PUMP "/dev/pump"
#define HL_SHM_NAME "/holdline_telemetry"

/* Timing (rt-design.md section 4). */
#define HL_PERIOD_NS 10000000LL          /* T = 10 ms */
#define HL_DEADLINE_NS (HL_PERIOD_NS / 2) /* D = 5 ms */
#define HL_SENSOR_BUDGET_NS 2000000LL    /* open + read share 2 ms */
#define HL_PUMP_BUDGET_NS 4000000LL      /* devctl deadline = wake + 4 ms */

#define HL_LOOP_PRIO 50
#define HL_DRIVER_PRIO 10
#define HL_PROOF_CPU 1

/* Pulse codes, message type, trace events (rt-design.md section 5). */
#define HL_PULSE_TICK (_PULSE_CODE_MINAVAIL + 0)
#define HL_PULSE_SHUTDOWN (_PULSE_CODE_MINAVAIL + 1)
#define HL_MSG_CMD (_IO_MAX + 1)

#define HL_TE_TICK_START 1
#define HL_TE_TICK_END 2
#define HL_TE_DEADLINE_MISS 3
#define HL_TE_STATE 4
#define HL_TE_CLAMP 5

/* QPLMS starts a process without a terminal and `stdout` is not usable in its
 * config (docs/vm-notes.md), so every process can append its output to a file. */
static inline int hl_redirect_stdio(const char *path)
{
    if (freopen(path, "a", stdout) == NULL || freopen(path, "a", stderr) == NULL) {
        return -1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    return 0;
}

static inline void hl_trace(int code, int a, int b)
{
    (void)TraceEvent(_NTO_TRACE_INSERTSUSEREVENT, _NTO_TRACE_USERFIRST + code, a, b);
}

static inline int64_t hl_now_ns(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* One-shot timeout for the NEXT blocking send/reply call (rt-design.md
 * section 4). Call it again right before every call. */
static inline void hl_arm_timeout(int64_t abs_ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(abs_ns / 1000000000LL);
    ts.tv_nsec = (long)(abs_ns % 1000000000LL);
    (void)timer_timeout(CLOCK_MONOTONIC, TIMER_ABSTIME | _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                        NULL, &ts, NULL);
}

/* Unblock handler for the drivers (rt-design.md section 4). Measured
 * 2026-12-02: with iofunc_unblock_default a client whose timer_timeout()
 * fired stayed REPLY-blocked until the stuck handler returned, even with a
 * second pool thread free to take the unblock pulse. This handler, run by
 * that other thread, fails the client at once. ctp->rcvid is the client. */
#ifndef HL_UNBLOCK_ERRNO
#define HL_UNBLOCK_ERRNO (-1) /* kernel-stored unblock errno: measured ETIMEDOUT for a timer_timeout */
#endif
static inline int hl_io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, void *ocb)
{
    (void)msg;
    (void)ocb;
    /* Only fail the client if the kernel still marks this rcvid as having an
     * unblock request: otherwise the worker already replied and the rcvid may
     * belong to a new request. */
    struct _msg_info info;
    if (MsgInfo(ctp->rcvid, &info) != -1 && (info.flags & _NTO_MI_UNBLOCK_REQ) != 0) {
        (void)MsgError(ctp->rcvid, HL_UNBLOCK_ERRNO);
    }
    return _RESMGR_NOREPLY;
}

/* Pin this thread and every thread it creates later to one CPU. Call it
 * BEFORE creating any thread (rt-design.md section 2). */
static inline int hl_pin_inherit(unsigned cpu)
{
    unsigned buf[3];
    buf[0] = 1; /* RMSK_SIZE for up to 32 CPUs: the `size` int */
    buf[1] = 1u << cpu;
    buf[2] = 1u << cpu;
    return ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET_INHERIT, buf);
}

/* Chaos hooks answer only the processes that are meant to call them. The
 * secpol policy limits who can connect, but not which devctl they send, so
 * the handler also checks the caller's executable (/proc/<pid>/exefile)
 * against a NULL-terminated list of base names. Fails closed. The gateway
 * uses it too, to check the pid it reads from the shm (H2). */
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

/* ---- /dev/sensor ---- */
typedef struct {
    uint64_t seq;        /* grows by 1 per read */
    int64_t t_ns;        /* CLOCK_MONOTONIC when the sample was computed */
    int32_t pressure_pa;
    int32_t flow_ulh;    /* synthetic, informational */
} hl_sensor_sample;

/* ---- /dev/pump ---- */
/* SET: in = rate, expire_ns, cap_nl. Out (both commands) = the rest. */
typedef struct {
    int32_t rate_ulh;
    int32_t pad0;
    int64_t expire_ns;      /* drops to 0 after this time */
    int64_t cap_nl;         /* max volume for this command, -1 = none */
    /* out: */
    int64_t delivered_nl;   /* total delivered by the pump */
    int32_t cur_rate_ulh;   /* rate after lazy expiry / cap */
    uint32_t flags;         /* HL_PUMP_F_* */
} hl_pump_io;

#define HL_PUMP_F_EXPIRED 0x1u
#define HL_PUMP_F_CAPPED 0x2u
/* pump_mgr refuses a SET whose expire_ns is later than now + this (L2). The
 * loop sends 2 periods, so the period must stay at or below half of it. */
#define HL_PUMP_MAX_TTL_NS 100000000LL

#define HL_DCMD_PUMP_SET __DIOTF(_DCMD_MISC, 0x40, hl_pump_io)
#define HL_DCMD_PUMP_GET __DIOF(_DCMD_MISC, 0x41, hl_pump_io)

/* ---- /dev/sensor test hook (chaos: occlusion ramp). Compiled only with -DHOLDLINE_CHAOS ---- */
/* arg 0 = normal triangle wave, 1 = pressure ramps up 5 kPa/s from the
 * current value (the AI rule fires, then the loop alarms at 80 kPa). */
#define HL_DCMD_SENSOR_INJECT __DIOT(_DCMD_MISC, 0x42, int32_t)
#define HL_OCCLUSION_RAMP_PA_S 5000

/* ---- /dev/advisor (ai_advisor, rt-design.md sections 2 and 3) ---- */
#define HL_DEV_ADVISOR "/dev/advisor"
#define HL_DEV_CHAOS "/dev/chaos"
#define HL_GW_PORT 9750

enum { HL_ADV_NONE = 0, HL_ADV_OCCLUSION_TREND = 1 };

/* A read returns the newest advisory. `id` grows by 1 per new advisory
 * (0 = none yet); `active` is 1 while the condition holds. The AI only
 * recommends: rec_cmd/rec_value is what a Confirm would send (rule C11:
 * STOP or SET_RATE only). It never sends anything itself. */
typedef struct {
    uint64_t id;
    int64_t t_ns;
    int32_t kind;
    int32_t active;
    int32_t rec_cmd;     /* hl_cmd_kind */
    int32_t rec_value;
    int32_t pressure_pa;
    int32_t slope_pa_s;
    int64_t epoch_ns;    /* when this ai_advisor started: `id` restarts at 1 after a restart, so
                          * an advisory is (epoch_ns, id) */
} hl_advisory;

/* ai_advisor control (devctl on /dev/advisor), used by the gateway chaos hooks.
 * Compiled only with -DHOLDLINE_CHAOS; other builds answer ENOSYS. */
enum { HL_ADV_OP_TRY_PUMP = 1, HL_ADV_OP_BURN_RR = 2, HL_ADV_OP_BURN_FIFO50 = 3, HL_ADV_OP_BURN_OFF = 4 };
typedef struct {
    int32_t op;
    int32_t arg;     /* burn: number of threads */
    int32_t result;  /* TRY_PUMP: 0 = open succeeded, else the errno; BURN_*: 0 or the errno */
    int32_t seconds; /* BURN_*: stop by itself after this long (0 = until BURN_OFF; a FIFO 50
                      * burn starves every lower-priority thread of CPU 1, so it needs a limit) */
} hl_adv_ctl;
#define HL_DCMD_ADV_CTL __DIOTF(_DCMD_MISC, 0x50, hl_adv_ctl)

/* chaos process (/dev/chaos), built only with -DHOLDLINE_CHAOS */
enum { HL_CHAOS_KILL_SENSOR = 1, HL_CHAOS_OCCLUDE = 2, HL_CHAOS_OCCLUDE_OFF = 3 };
typedef struct {
    int32_t op;
    int32_t result;  /* 0 = done, else errno */
    int64_t t_ns;    /* CLOCK_MONOTONIC when the action was done (KILL_SENSOR: just before kill()) */
    /* KILL_SENSOR only: when a NEW sensor_mgr pid first answered an open of /dev/sensor (0 = not
     * within the 200 ms wait), polled every 1 ms, so it is late by up to about 1 ms. */
    int64_t back_ns;
    int32_t old_pid;
    int32_t new_pid;
} hl_chaos_io;
#define HL_DCMD_CHAOS __DIOTF(_DCMD_MISC, 0x60, hl_chaos_io)

/* ---- control_loop message ---- */
typedef struct {
    uint16_t type;   /* HL_MSG_CMD */
    uint16_t pad;
    hl_cmd cmd;
} hl_msg_cmd;

/* ---- telemetry (seqlock in shm, rt-design.md section 7) ---- */
typedef struct {
    int32_t state;          /* hl_state */
    int32_t rate_ulh;       /* last command sent to the pump */
    int64_t delivered_nl;   /* the state machine's model (upper bound) */
    int64_t pump_delivered_nl; /* from the last pump reply */
    int32_t pressure_pa;
    int32_t profile_id;
    uint32_t alarms;
    uint32_t last_sensor_ok;
    uint32_t last_pump_ok;
    uint32_t bolus_active;
    int64_t bolus_left_nl;
    int64_t tick_n;
    uint64_t ticks;
    uint64_t misses;
    uint64_t skipped;
    uint64_t dup_pulses;
    int64_t last_lateness_ns;
    int32_t clamp_req;      /* last clamp: requested */
    int32_t clamp_applied;  /* last clamp: applied */
    uint32_t clamp_count;
    uint32_t stall_count;   /* ticks that found a flowing pump command expired (state.h) */
    /* Latched fault events (Stage 5). A SYN-A kill-to-RUNNING episode lasts about 40 ms, so
     * a 50 ms telemetry poll can miss the state; these fields keep it. The counters only grow
     * while this control_loop lives (a loop restart starts them at 0 again). Times are
     * CLOCK_MONOTONIC ns, the same clock as chaos's kill time; 0 = never. */
    uint32_t degraded_count;    /* entries into DEGRADED_SAFE */
    uint32_t sensor_fail_count; /* sensor good -> failed transitions (any state, also IDLE) */
    int32_t last_sensor_errno;  /* errno of the last failed sensor read (0 = none yet) */
    int64_t degraded_t_ns;      /* last entry into DEGRADED_SAFE */
    int64_t running_t_ns;       /* last return DEGRADED_SAFE -> RUNNING (tick or RESUME) */
    int64_t sensor_fail_t_ns;   /* last sensor good -> failed transition */
    hl_stat late;
    hl_stat period;
    uint32_t late_hist[HL_LATE_BINS + 1];
    uint32_t period_hist[HL_PERIOD_BINS + 2];
} hl_telemetry;

typedef struct {
    _Atomic uint32_t ready;  /* 1 once the object is fully initialised */
    int32_t ctl_pid;         /* where the gateway connects (Stage 4) */
    int32_t ctl_chid;
    _Atomic uint32_t seq;    /* odd while the writer is copying */
    hl_telemetry d;
} hl_shm;

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "seq must be lock-free");

/* Map the telemetry read-only. Checks the object size first: a reader that
 * maps before the writer's ftruncate would get SIGBUS (rt-design.md section 7).
 * NULL on any failure. */
static inline const hl_shm *hl_shm_map_ro(void)
{
    int fd = shm_open(HL_SHM_NAME, O_RDONLY, 0);
    if (fd == -1) {
        return NULL;
    }
    struct stat st;
    const hl_shm *s = NULL;
    if (fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(hl_shm)) {
        void *p = mmap(NULL, sizeof(hl_shm), PROT_READ, MAP_SHARED, fd, 0);
        if (p != MAP_FAILED) {
            s = p;
        }
    }
    close(fd);
    return s;
}

/* Reader side: up to 3 tries; false = busy (rt-design.md section 7). */
static inline bool hl_telemetry_read(const hl_shm *s, hl_telemetry *out)
{
    if (atomic_load_explicit(&((hl_shm *)s)->ready, memory_order_acquire) != 1) {
        return false; /* not published yet, or being re-initialised */
    }
    for (int i = 0; i < 3; i++) {
        uint32_t a = atomic_load_explicit(&((hl_shm *)s)->seq, memory_order_acquire);
        if (a & 1u) {
            continue;
        }
        __builtin_memcpy(out, &s->d, sizeof *out);
        atomic_thread_fence(memory_order_acquire);
        uint32_t b = atomic_load_explicit(&((hl_shm *)s)->seq, memory_order_relaxed);
        if (a == b) {
            return true;
        }
    }
    return false;
}

#endif
