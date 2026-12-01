/* Loop timing statistics, rt-design.md sections 4 and 10.
 * Fixed-size, no allocation: safe to call from the control loop. */
#ifndef HOLDLINE_JITTER_H
#define HOLDLINE_JITTER_H

#include <stdbool.h>
#include <stdint.h>

#define HL_JIT_BIN_NS 25000           /* 25 us bins */
#define HL_LATE_BINS 40               /* 0 .. 1 ms, then one overflow bin */
#define HL_PERIOD_SPAN_NS 500000      /* period histogram covers T +/- 500 us */
#define HL_PERIOD_BINS (2 * HL_PERIOD_SPAN_NS / HL_JIT_BIN_NS)

typedef struct {
    uint64_t count;
    int64_t min;
    int64_t max;
    int64_t sum;
} hl_stat;

typedef struct {
    int64_t t0_ns;        /* expected time of tick 0 = first timer expiry */
    int64_t period_ns;
    int64_t deadline_ns;  /* work must end by expected + deadline */

    int64_t last_n;       /* -1 before the first tick */
    int64_t last_wake_ns;

    hl_stat late;         /* signed: early wakes are negative */
    hl_stat period;
    uint32_t late_hist[HL_LATE_BINS + 1];       /* <=0 in [0], last = overflow */
    uint32_t period_hist[HL_PERIOD_BINS + 2];   /* [0] under, [last] over */

    uint64_t ticks;
    uint64_t misses;      /* skipped ticks + late completions */
    uint64_t skipped;
    uint64_t late_done;
    uint64_t dup_pulses;  /* a queued pulse for a tick already handled */

    int64_t pending_expected_ns; /* expected time of the tick being worked */
    bool pending;                /* hl_jitter_wake() done, hl_jitter_done() not yet */
} hl_jitter;

typedef struct {
    int64_t n;            /* tick number this wake is treated as */
    int64_t lateness_ns;  /* wake - expected time of tick last_n + 1 */
    uint32_t misses;      /* new misses from this tick */
    bool dup;             /* duplicate pulse: no stats recorded */
} hl_jitter_tick_info;

/* false if period_ns <= 0 or deadline_ns <= 0 */
bool hl_jitter_init(hl_jitter *j, int64_t t0_ns, int64_t period_ns, int64_t deadline_ns);
/* Loop use, per tick pulse:
 *   info = hl_jitter_wake(j, wake);
 *   if (info.dup) continue;   // SKIP driver I/O and hl_sm_tick()
 *   ... control work ...
 *   info.misses += hl_jitter_done(j, done);
 * On a dup pulse, back-to-back reads would see a stale sample (false
 * DEGRADED_SAFE) or count 3 good samples in microseconds (premature
 * recovery). rt-design.md section 4. */
hl_jitter_tick_info hl_jitter_wake(hl_jitter *j, int64_t wake_ns);
/* Returns 1 (and counts a miss) if the work ended after the deadline. */
uint32_t hl_jitter_done(hl_jitter *j, int64_t done_ns);
/* wake + done in one call (tests, and code that already has both times). */
hl_jitter_tick_info hl_jitter_tick(hl_jitter *j, int64_t wake_ns, int64_t done_ns);
int64_t hl_stat_mean(const hl_stat *s);

#endif
