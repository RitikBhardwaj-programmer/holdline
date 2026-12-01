#include "jitter.h"

#include <stddef.h>
#include <string.h>

bool hl_jitter_init(hl_jitter *j, int64_t t0_ns, int64_t period_ns, int64_t deadline_ns)
{
    memset(j, 0, sizeof(*j));
    j->t0_ns = t0_ns;
    j->period_ns = period_ns;
    j->deadline_ns = deadline_ns;
    j->last_n = -1;
    return period_ns > 0 && deadline_ns > 0;
}

static void stat_add(hl_stat *s, int64_t v)
{
    if (s->count == 0 || v < s->min) {
        s->min = v;
    }
    if (s->count == 0 || v > s->max) {
        s->max = v;
    }
    s->sum += v;
    s->count++;
}

int64_t hl_stat_mean(const hl_stat *s)
{
    return s->count ? s->sum / (int64_t)s->count : 0;
}

static void late_bin(hl_jitter *j, int64_t late)
{
    int64_t idx = late <= 0 ? 0 : late / HL_JIT_BIN_NS;
    if (idx > HL_LATE_BINS) {
        idx = HL_LATE_BINS;
    }
    j->late_hist[idx]++;
}

static void period_bin(hl_jitter *j, int64_t period)
{
    int64_t off = period - (j->period_ns - HL_PERIOD_SPAN_NS);
    size_t idx;
    if (off < 0) {
        idx = 0;
    } else if (off >= 2 * HL_PERIOD_SPAN_NS) {
        idx = HL_PERIOD_BINS + 1;
    } else {
        idx = 1 + (size_t)(off / HL_JIT_BIN_NS);
    }
    j->period_hist[idx]++;
}

/* Each pulse is taken to be the tick after the last one handled. A wake
 * more than half a period before that tick is a queued duplicate; a wake
 * one or more whole periods after it means ticks were skipped. Lateness is
 * measured against the tick after the last one, so a 15 ms stall shows
 * as 15 ms, not as 15 ms mod T. */
hl_jitter_tick_info hl_jitter_wake(hl_jitter *j, int64_t wake_ns)
{
    hl_jitter_tick_info info = { 0, 0, 0, false };
    int64_t next = j->last_n + 1;
    int64_t expected = j->t0_ns + next * j->period_ns;
    int64_t late = wake_ns - expected;

    info.lateness_ns = late;
    if (late < -(j->period_ns / 2)) {
        info.n = j->last_n;
        info.dup = true;
        j->dup_pulses++;
        return info;
    }

    int64_t skipped = late >= j->period_ns ? late / j->period_ns : 0;
    int64_t n = next + skipped;
    int64_t expected_n = j->t0_ns + n * j->period_ns;
    info.n = n;
    if (skipped > 0) {
        j->skipped += (uint64_t)skipped;
        info.misses += (uint32_t)skipped;
    }

    if (j->ticks > 0) {
        int64_t period = wake_ns - j->last_wake_ns;
        stat_add(&j->period, period);
        period_bin(j, period);
    }
    stat_add(&j->late, late);
    late_bin(j, late);

    j->misses += info.misses;
    j->ticks++;
    j->last_n = n;
    j->last_wake_ns = wake_ns;
    j->pending_expected_ns = expected_n;
    j->pending = true;
    return info;
}

uint32_t hl_jitter_done(hl_jitter *j, int64_t done_ns)
{
    if (!j->pending) {
        return 0; /* no matching wake (dup or a call out of order) */
    }
    j->pending = false;
    if (done_ns > j->pending_expected_ns + j->deadline_ns) {
        j->late_done++;
        j->misses++;
        return 1;
    }
    return 0;
}

hl_jitter_tick_info hl_jitter_tick(hl_jitter *j, int64_t wake_ns, int64_t done_ns)
{
    hl_jitter_tick_info info = hl_jitter_wake(j, wake_ns);
    if (!info.dup) {
        info.misses += hl_jitter_done(j, done_ns);
    }
    return info;
}
