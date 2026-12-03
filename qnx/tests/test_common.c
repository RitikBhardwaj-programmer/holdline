/* Host unit tests for qnx/common (AC9). Derived from docs/rt-design.md
 * sections 4 and 8-10, not from the implementation. Plain C17.
 * Build: scripts/test-host.sh */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../common/clamp.h"
#include "../common/druglib.h"
#include "../common/jitter.h"
#include "../common/json.h"
#include "../common/state.h"

static int g_checks;
static int g_fails;

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_fails++;                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        int64_t va_ = (int64_t)(a), vb_ = (int64_t)(b);                      \
        g_checks++;                                                          \
        if (va_ != vb_) {                                                    \
            g_fails++;                                                       \
            fprintf(stderr, "FAIL %s:%d: %s == %s (%" PRId64 " vs %" PRId64 ")\n", \
                    __FILE__, __LINE__, #a, #b, va_, vb_);                   \
        }                                                                    \
    } while (0)

#define T_NS 10000000LL /* 10 ms */
#define MS(x) ((int64_t)(x) * 1000000LL)
#define SEC(x) ((int64_t)(x) * 1000000000LL)
#define NS_PER_NL_HOUR 3600000000LL

/* Test drug: 1-100 mL/h, bolus at 500 mL/h, up to 5 mL, no lockout. */
static hl_profile drug(bool stop_on_fault)
{
    hl_profile p;
    memset(&p, 0, sizeof(p));
    p.id = 900;
    strcpy(p.name, "TEST");
    p.min_rate_ulh = 1000;
    p.max_rate_ulh = 100000;
    p.bolus_rate_ulh = 500000;
    p.max_bolus_ul = 5000;
    p.bolus_lockout_s = 0;
    p.stop_on_fault = stop_on_fault;
    return p;
}

static hl_cmd cmd_from(hl_cmd_kind kind, int32_t value, hl_source src)
{
    hl_cmd c;
    memset(&c, 0, sizeof(c));
    c.kind = kind;
    c.source = src;
    c.value = value;
    return c;
}

static hl_result do_cmd(hl_sm *sm, hl_cmd_kind kind, int32_t value)
{
    hl_cmd c = cmd_from(kind, value, HL_SRC_OPERATOR);
    return hl_sm_command(sm, &c);
}

static hl_result do_cmd_src(hl_sm *sm, hl_cmd_kind kind, int32_t value, hl_source src)
{
    hl_cmd c = cmd_from(kind, value, src);
    return hl_sm_command(sm, &c);
}

static int64_t g_now;

static hl_tick_out tick(hl_sm *sm, bool sensor_ok, int32_t pressure, bool pump_ok)
{
    hl_tick_in in = { g_now, sensor_ok, pressure, pump_ok };
    hl_tick_out out;
    hl_sm_tick(sm, &in, &out);
    g_now += T_NS;
    return out;
}

static hl_tick_out good_tick(hl_sm *sm)
{
    return tick(sm, true, 10000, true);
}

/* Good ticks every T up to time t. Time jumps while the pump flows are loop
 * stalls (HL_ALARM_STALL), so tests that only need time to pass tick through it. */
static void good_ticks_until(hl_sm *sm, int64_t t)
{
    while (g_now < t) {
        good_tick(sm);
    }
}

/* RUNNING at `rate` after one good tick. */
static void running(hl_sm *sm, hl_profile p, int32_t rate)
{
    g_now = 0;
    CHECK(hl_sm_init(sm, T_NS));
    CHECK_EQ(hl_sm_load_profile(sm, &p).kind, HL_RES_ACCEPTED);
    good_tick(sm);
    hl_result r = do_cmd(sm, HL_CMD_START, rate);
    CHECK(r.kind != HL_RES_REJECTED);
    CHECK_EQ(sm->state, HL_ST_RUNNING);
}

/* ---------------- clamp and library (rt-design 8) ---------------- */

static void test_profile_valid(void)
{
    hl_profile p = drug(false);
    CHECK(hl_profile_valid(&p));
    CHECK(!hl_profile_valid(NULL));

    hl_profile q = p; q.min_rate_ulh = 0;                 CHECK(!hl_profile_valid(&q));
    q = p; q.min_rate_ulh = q.max_rate_ulh + 1;           CHECK(!hl_profile_valid(&q));
    q = p; q.min_rate_ulh = q.max_rate_ulh;               CHECK(hl_profile_valid(&q));
    q = p; q.max_rate_ulh = HL_ABS_MAX_RATE_ULH + 1;      CHECK(!hl_profile_valid(&q));
    q = p; q.bolus_rate_ulh = q.max_rate_ulh;             CHECK(!hl_profile_valid(&q));
    q = p; q.bolus_rate_ulh = HL_ABS_MAX_RATE_ULH + 1;    CHECK(!hl_profile_valid(&q));
    q = p; q.bolus_rate_ulh = HL_ABS_MAX_RATE_ULH;        CHECK(hl_profile_valid(&q));
    q = p; q.max_bolus_ul = 0;                            CHECK(!hl_profile_valid(&q));
    q = p; q.max_bolus_ul = HL_ABS_MAX_BOLUS_UL + 1;      CHECK(!hl_profile_valid(&q));
    q = p; q.max_bolus_ul = HL_ABS_MAX_BOLUS_UL;          CHECK(hl_profile_valid(&q));
    q = p; q.bolus_lockout_s = -1;                        CHECK(!hl_profile_valid(&q));
}

static void test_clamp_rate(void)
{
    hl_profile p = drug(false);
    hl_result r;

    r = hl_clamp_rate(&p, 0);          CHECK_EQ(r.kind, HL_RES_REJECTED); CHECK_EQ(r.why, HL_WHY_NONPOSITIVE);
    r = hl_clamp_rate(&p, -5);         CHECK_EQ(r.kind, HL_RES_REJECTED); CHECK_EQ(r.applied, 0);
    r = hl_clamp_rate(&p, INT32_MIN);  CHECK_EQ(r.kind, HL_RES_REJECTED);
    r = hl_clamp_rate(&p, 999);        CHECK_EQ(r.kind, HL_RES_REJECTED); CHECK_EQ(r.why, HL_WHY_BELOW_MIN);
    r = hl_clamp_rate(&p, 1000);       CHECK_EQ(r.kind, HL_RES_ACCEPTED); CHECK_EQ(r.applied, 1000);
    r = hl_clamp_rate(&p, 100000);     CHECK_EQ(r.kind, HL_RES_ACCEPTED); CHECK_EQ(r.applied, 100000);
    r = hl_clamp_rate(&p, 100001);     CHECK_EQ(r.kind, HL_RES_CLAMPED);  CHECK_EQ(r.applied, 100000);
    CHECK_EQ(r.requested, 100001);     CHECK_EQ(r.why, HL_WHY_ABOVE_MAX);
    r = hl_clamp_rate(&p, INT32_MAX);  CHECK_EQ(r.kind, HL_RES_CLAMPED);  CHECK_EQ(r.applied, 100000);

    hl_profile bad = p; bad.min_rate_ulh = 0;
    r = hl_clamp_rate(&bad, 5000);     CHECK_EQ(r.kind, HL_RES_REJECTED);
    r = hl_clamp_rate(NULL, 5000);     CHECK_EQ(r.kind, HL_RES_REJECTED);
}

static void test_clamp_bolus(void)
{
    hl_profile p = drug(false);
    hl_result r;
    r = hl_clamp_bolus(&p, 0);         CHECK_EQ(r.kind, HL_RES_REJECTED);
    r = hl_clamp_bolus(&p, -1);        CHECK_EQ(r.kind, HL_RES_REJECTED);
    r = hl_clamp_bolus(&p, 1);         CHECK_EQ(r.kind, HL_RES_ACCEPTED); CHECK_EQ(r.applied, 1);
    r = hl_clamp_bolus(&p, 5000);      CHECK_EQ(r.kind, HL_RES_ACCEPTED); CHECK_EQ(r.applied, 5000);
    r = hl_clamp_bolus(&p, 5001);      CHECK_EQ(r.kind, HL_RES_CLAMPED);  CHECK_EQ(r.applied, 5000);
    r = hl_clamp_bolus(&p, INT32_MAX); CHECK_EQ(r.kind, HL_RES_CLAMPED);  CHECK_EQ(r.applied, 5000);
}

static void test_druglib(void)
{
    CHECK(hl_druglib_count() >= 2);
    for (int i = 0; i < hl_druglib_count(); i++) {
        const hl_profile *p = hl_druglib_at(i);
        CHECK(p != NULL);
        CHECK(hl_profile_valid(p));
        CHECK(hl_druglib_get(p->id) == p);
        CHECK(p->name[HL_PROFILE_NAME_LEN - 1] == '\0');
    }
    CHECK(hl_druglib_at(-1) == NULL);
    CHECK(hl_druglib_at(hl_druglib_count()) == NULL);
    CHECK(hl_druglib_get(0) == NULL);

    /* The dashboard picks a profile by id only (FR4, H2). */
    hl_sm sm;
    g_now = 0;
    hl_sm_init(&sm, T_NS);
    CHECK_EQ(do_cmd(&sm, HL_CMD_SET_PROFILE, 12345).why, HL_WHY_BAD_PROFILE);
    CHECK(!sm.have_profile);
    hl_result r = do_cmd(&sm, HL_CMD_SET_PROFILE, 2);
    CHECK_EQ(r.kind, HL_RES_ACCEPTED);
    CHECK(sm.have_profile);
    CHECK_EQ(sm.profile.max_rate_ulh, hl_druglib_get(2)->max_rate_ulh);
}

/* ---------------- state machine (rt-design 9) ---------------- */

static void test_init(void)
{
    hl_sm sm;
    CHECK(!hl_sm_init(&sm, 0));
    CHECK(!hl_sm_init(&sm, -5));
    CHECK(hl_sm_init(&sm, T_NS));
}

static void test_start_rules(void)
{
    hl_sm sm;
    g_now = 0;
    hl_sm_init(&sm, T_NS);

    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).why, HL_WHY_NO_PROFILE);  /* C9 */

    hl_profile bad = drug(false); bad.max_bolus_ul = 0;
    CHECK_EQ(hl_sm_load_profile(&sm, &bad).why, HL_WHY_BAD_PROFILE);
    CHECK(!sm.have_profile);
    hl_profile ok = drug(false);
    CHECK_EQ(hl_sm_load_profile(&sm, &ok).kind, HL_RES_ACCEPTED);

    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).why, HL_WHY_NOT_READY);   /* no tick yet */
    CHECK_EQ(sm.state, HL_ST_IDLE);

    tick(&sm, false, 0, true);                                         /* sensor bad */
    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).why, HL_WHY_NOT_READY);
    tick(&sm, true, 10000, false);                                     /* pump bad */
    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).why, HL_WHY_NOT_READY);
    tick(&sm, true, HL_OCCLUSION_PA, true);                            /* blocked line */
    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).why, HL_WHY_NOT_READY);
    CHECK_EQ(sm.state, HL_ST_IDLE);

    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 500).why, HL_WHY_BELOW_MIN);    /* C2 */
    hl_result r = do_cmd(&sm, HL_CMD_START, 250000);                   /* C4 on start */
    CHECK_EQ(r.kind, HL_RES_CLAMPED);
    CHECK_EQ(sm.basal_ulh, 100000);
    CHECK_EQ(sm.state, HL_ST_RUNNING);

    /* C8: wrong-state commands */
    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).why, HL_WHY_BAD_STATE);
    CHECK_EQ(do_cmd(&sm, HL_CMD_SET_PROFILE, 1).why, HL_WHY_BAD_STATE);
    CHECK_EQ(hl_sm_load_profile(&sm, &ok).why, HL_WHY_BAD_STATE);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).why, HL_WHY_BAD_STATE);
    hl_cmd junk = cmd_from((hl_cmd_kind)99, 1, HL_SRC_OPERATOR);
    CHECK_EQ(hl_sm_command(&sm, &junk).why, HL_WHY_BAD_COMMAND);
    CHECK_EQ(hl_sm_command(&sm, NULL).why, HL_WHY_BAD_COMMAND);
}

static void test_sources(void)
{
    /* C11: a confirmed AI advisory may only lower risk: STOP, or SET_RATE
     * to a value not above the current rate. */
    hl_sm sm;
    running(&sm, drug(false), 30000);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_BOLUS, 100, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
    CHECK(!sm.bolus_active);
    hl_result r = do_cmd_src(&sm, HL_CMD_SET_RATE, 999999, HL_SRC_AI_CONFIRMED);
    CHECK_EQ(r.kind, HL_RES_REJECTED);                    /* an AI raise is refused */
    CHECK_EQ(r.why, HL_WHY_SOURCE);
    CHECK_EQ(sm.basal_ulh, 30000);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_SET_RATE, 30001, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
    CHECK_EQ(sm.basal_ulh, 30000);
    r = do_cmd_src(&sm, HL_CMD_SET_RATE, 30000, HL_SRC_AI_CONFIRMED);   /* equal: no raise */
    CHECK_EQ(r.kind, HL_RES_ACCEPTED);
    r = do_cmd_src(&sm, HL_CMD_SET_RATE, 20000, HL_SRC_AI_CONFIRMED);   /* lower: allowed */
    CHECK_EQ(r.kind, HL_RES_ACCEPTED);
    CHECK_EQ(sm.basal_ulh, 20000);
    r = do_cmd_src(&sm, HL_CMD_SET_RATE, 500, HL_SRC_AI_CONFIRMED);     /* same clamp for all */
    CHECK_EQ(r.why, HL_WHY_BELOW_MIN);
    CHECK_EQ(sm.basal_ulh, 20000);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_STOP, 0, HL_SRC_AI_CONFIRMED).kind, HL_RES_ACCEPTED);
    CHECK_EQ(sm.state, HL_ST_IDLE);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_SET_PROFILE, 1, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_START, 5000, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_RESUME, 0, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_START, 5000, (hl_source)42).why, HL_WHY_SOURCE);
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_START, 5000, HL_SRC_DASHBOARD).kind, HL_RES_ACCEPTED);
}

static void test_set_rate_and_idle_rules(void)
{
    hl_sm sm;
    running(&sm, drug(false), 20000);
    hl_tick_out o = good_tick(&sm);
    CHECK_EQ(o.rate_ulh, 20000);
    CHECK_EQ(o.cap_nl, -1);
    CHECK_EQ(o.expire_ns, g_now - T_NS + HL_CMD_TTL_PERIODS * T_NS);

    hl_result r = do_cmd(&sm, HL_CMD_SET_RATE, 150000);   /* unsafe from dashboard */
    CHECK_EQ(r.kind, HL_RES_CLAMPED);
    CHECK_EQ(r.applied, 100000);
    CHECK_EQ(good_tick(&sm).rate_ulh, 100000);

    r = do_cmd(&sm, HL_CMD_SET_RATE, 10);                 /* rejected keeps old rate */
    CHECK_EQ(r.kind, HL_RES_REJECTED);
    CHECK_EQ(good_tick(&sm).rate_ulh, 100000);

    CHECK_EQ(do_cmd(&sm, HL_CMD_STOP, 0).kind, HL_RES_ACCEPTED);
    CHECK_EQ(sm.state, HL_ST_IDLE);
    CHECK_EQ(good_tick(&sm).rate_ulh, 0);
    CHECK_EQ(do_cmd(&sm, HL_CMD_SET_RATE, 5000).why, HL_WHY_BAD_STATE);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).why, HL_WHY_BAD_STATE);

    /* IDLE + faults: no state change, output 0, readiness tracked */
    hl_tick_out f = tick(&sm, false, 0, false);
    CHECK_EQ(sm.state, HL_ST_IDLE);
    CHECK(!f.state_changed);
    CHECK_EQ(f.rate_ulh, 0);
    CHECK(!sm.last_sensor_ok);
    CHECK(!sm.last_pump_ok);
}

static void test_dose_accounting_exact(void)
{
    /* 1 uL/h for one hour in 10 ms ticks = exactly 1000 nL. */
    hl_profile p = drug(false);
    p.min_rate_ulh = 1;
    hl_sm sm;
    running(&sm, p, 1);
    /* The pump gets the new rate at the first tick after START; that tick
     * still accounts the IDLE interval at 0. Measure from it. */
    CHECK_EQ(good_tick(&sm).rate_ulh, 1);
    CHECK_EQ(sm.delivered_nl, 0);
    int64_t start = sm.delivered_nl;
    for (int i = 0; i < 360000; i++) {
        good_tick(&sm);
    }
    CHECK_EQ(sm.delivered_nl - start, 1000);

    /* 100 mL/h for 36 s = 1 mL */
    running(&sm, drug(false), 100000);
    good_tick(&sm);
    start = sm.delivered_nl;
    for (int i = 0; i < 3600; i++) {
        good_tick(&sm);
    }
    CHECK_EQ(sm.delivered_nl - start, 1000000);
}

static void test_stall_basal(void)
{
    /* H1: a 10 s loop stall. The pump stops at expire_ns (2 T after the
     * last command), so only 2 T of volume flows, not 10 s. */
    hl_sm sm;
    running(&sm, drug(false), 100000);
    good_tick(&sm);
    int64_t start = sm.delivered_nl;
    g_now += SEC(10);
    hl_tick_out o = good_tick(&sm);
    CHECK_EQ(sm.delivered_nl - start, 100000LL * HL_CMD_TTL_PERIODS * T_NS / NS_PER_NL_HOUR);
    CHECK_EQ(o.to, HL_ST_ALARM);                          /* the pump stopped: say so */
    CHECK(sm.alarms & HL_ALARM_STALL);
    CHECK_EQ(o.rate_ulh, 0);

    /* 3 h gap at a high rate: still capped, no overflow. */
    hl_profile big = drug(false);
    big.max_rate_ulh = 900000;
    big.bolus_rate_ulh = HL_ABS_MAX_RATE_ULH;
    running(&sm, big, 900000);
    good_tick(&sm);
    start = sm.delivered_nl;
    g_now += SEC(3 * 3600);
    o = good_tick(&sm);
    CHECK_EQ(sm.delivered_nl - start, 900000LL * HL_CMD_TTL_PERIODS * T_NS / NS_PER_NL_HOUR);
    CHECK_EQ(o.to, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_STALL);
}

static void test_stall_alarm_needs_resume(void)
{
    /* H1 (pre-ship review, rule decided 2026-12-03): a stall longer than the
     * command expiry stops the pump on its watchdog. A stop_on_fault drug
     * latches ALARM STALL at once; any other drug only for a tick gap above
     * HL_STALL_LATCH_NS (100 ms). Every such stall is counted. Only an
     * operator RESUME clears the alarm. "A 20 ms stall" below = the wake comes
     * 20 ms late: tick gap 3T = 30 ms, 10 ms past the 2T expiry. */
    struct { bool sof; int64_t extra_ns; bool latches; } cases[] = {
        { true, 2 * T_NS, true },                         /* stop_on_fault, 20 ms stall */
        { false, 2 * T_NS, false },                       /* basal, 20 ms stall */
        { false, MS(150), true },                         /* basal, 150 ms stall */
        { false, HL_STALL_LATCH_NS - T_NS, false },       /* basal, gap exactly 100 ms */
        { false, HL_STALL_LATCH_NS - T_NS + 1, true },    /* basal, gap 100 ms + 1 ns */
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        hl_sm sm;
        running(&sm, drug(cases[k].sof), 30000);
        good_tick(&sm);
        CHECK_EQ(good_tick(&sm).rate_ulh, 30000);
        CHECK_EQ(sm.stall_count, 0);
        g_now += cases[k].extra_ns;                       /* gap = T + extra */
        hl_tick_out o = good_tick(&sm);
        CHECK_EQ(sm.stall_count, 1);                      /* every stall is visible */
        if (!cases[k].latches) {
            /* the pump's watchdog stopped it; the loop restarts it, counted */
            CHECK(!o.state_changed);
            CHECK_EQ(sm.state, HL_ST_RUNNING);
            CHECK(!(sm.alarms & HL_ALARM_STALL));
            CHECK_EQ(o.rate_ulh, 30000);
            CHECK_EQ(good_tick(&sm).rate_ulh, 30000);
            CHECK_EQ(sm.stall_count, 1);                  /* no stall, no count */
            continue;
        }
        CHECK(o.state_changed);
        CHECK_EQ(o.from, HL_ST_RUNNING);
        CHECK_EQ(o.to, HL_ST_ALARM);
        CHECK(sm.alarms & HL_ALARM_STALL);
        CHECK_EQ(o.rate_ulh, 0);
        for (int i = 0; i < 100; i++) {                   /* 1 s of good ticks */
            o = good_tick(&sm);
            CHECK_EQ(o.rate_ulh, 0);                      /* no silent restart */
            CHECK_EQ(sm.state, HL_ST_ALARM);
        }
        CHECK_EQ(do_cmd_src(&sm, HL_CMD_RESUME, 0, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
        CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).kind, HL_RES_ACCEPTED);
        CHECK_EQ(sm.state, HL_ST_RUNNING);
        CHECK_EQ(sm.alarms, 0);
        CHECK_EQ(good_tick(&sm).rate_ulh, 30000);
        CHECK_EQ(sm.stall_count, 1);                      /* STOP/RESUME keep the count */
    }

    /* A gap of exactly the expiry (one skipped tick) is not a stall alarm.
     * pump_mgr may already have stopped at that instant (it expires at
     * now >= expire_ns, judged when the SET lands); that short stop is a
     * documented limit (rt-design 12d). */
    hl_sm sm;
    running(&sm, drug(false), 30000);
    good_tick(&sm);
    g_now += T_NS;                                        /* gap 2T */
    hl_tick_out o = good_tick(&sm);
    CHECK_EQ(o.to, HL_ST_RUNNING);
    CHECK(!(sm.alarms & HL_ALARM_STALL));
    CHECK_EQ(sm.stall_count, 0);

    /* A stall in DEGRADED_SAFE with a held basal rate also alarms. */
    running(&sm, drug(false), 30000);
    good_tick(&sm);
    tick(&sm, false, 0, true);
    CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);
    g_now += SEC(1);
    o = tick(&sm, false, 0, true);
    CHECK_EQ(o.to, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_STALL);

    /* No flow, no stall alarm: IDLE, or a stop-on-fault drug held at 0. */
    hl_sm_init(&sm, T_NS);
    g_now = 0;
    good_tick(&sm);
    g_now += SEC(5);
    CHECK(!good_tick(&sm).state_changed);
    CHECK_EQ(sm.alarms, 0);
    running(&sm, drug(true), 30000);
    good_tick(&sm);
    tick(&sm, false, 0, true);                            /* DEGRADED, rate 0 */
    g_now += SEC(1);
    tick(&sm, false, 0, true);
    CHECK(!(sm.alarms & HL_ALARM_STALL));
}

static void test_stall_bolus(void)
{
    /* H1 confirmed by review: 1 uL bolus, then a 2 s stall. The pump cap
     * must stop the bolus at its volume. */
    hl_sm sm;
    running(&sm, drug(false), 20000);
    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 1).kind, HL_RES_ACCEPTED);
    hl_tick_out o = good_tick(&sm);  /* accounts basal, then starts the bolus */
    int64_t before = sm.delivered_nl;
    CHECK_EQ(o.cap_nl, 1000);
    g_now += SEC(2);
    o = good_tick(&sm);
    CHECK(sm.bolus_given_nl <= 1000);
    CHECK(sm.bolus_given_nl >= 999);                      /* it was delivered */
    CHECK(sm.delivered_nl - before >= 999);
    CHECK(sm.delivered_nl - before <= 1000);              /* no basal during cap */
    CHECK(!sm.bolus_active);
    CHECK_EQ(o.to, HL_ST_ALARM);                          /* H1: the stall is reported */
    CHECK(sm.alarms & HL_ALARM_STALL);
    CHECK_EQ(o.rate_ulh, 0);

    /* 5 mL bolus with a 2 s stall near its end. Since the H1 fix the stall
     * ends the bolus with ALARM STALL (it never continues by itself); the
     * cap still bounds the volume, and nothing flows after the stall. */
    running(&sm, drug(false), 20000);
    good_tick(&sm);
    do_cmd(&sm, HL_CMD_BOLUS, 5000);
    for (int i = 0; i < 3500; i++) {
        good_tick(&sm);
    }
    CHECK(sm.bolus_active);
    const int64_t given_before = sm.bolus_given_nl;
    g_now += SEC(2);
    o = good_tick(&sm);
    CHECK_EQ(o.to, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_STALL);
    CHECK(!sm.bolus_active);
    /* only the 2 T before the pump expiry flowed: 500 mL/h * 20 ms = 2778 nL */
    CHECK(sm.bolus_given_nl - given_before <= 500000LL * HL_CMD_TTL_PERIODS * T_NS / NS_PER_NL_HOUR + 1);
    CHECK(sm.bolus_given_nl <= 5000LL * 1000);
    const int64_t after_stall = sm.delivered_nl;
    for (int i = 0; i < 300; i++) {
        CHECK_EQ(good_tick(&sm).rate_ulh, 0);
    }
    CHECK_EQ(sm.delivered_nl, after_stall);
}

static void test_bolus_exact(void)
{
    hl_sm sm;
    running(&sm, drug(false), 20000);
    good_tick(&sm);
    int64_t before = sm.delivered_nl;
    hl_result r = do_cmd(&sm, HL_CMD_BOLUS, 9000);        /* above max 5000 */
    CHECK_EQ(r.kind, HL_RES_CLAMPED);
    CHECK_EQ(r.applied, 5000);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).why, HL_WHY_BOLUS_ACTIVE); /* C7 */

    int bolus_ticks = 0;
    for (int i = 0; i < 10000 && sm.bolus_active; i++) {
        hl_tick_out o = good_tick(&sm);
        CHECK(o.rate_ulh <= 500000);
        if (sm.out_is_bolus) {
            CHECK(o.cap_nl == sm.bolus_left_nl);
            bolus_ticks++;
        }
    }
    CHECK(!sm.bolus_active);
    /* 5 mL at 500 mL/h = 36 s = 3600 ticks */
    CHECK(bolus_ticks >= 3599 && bolus_ticks <= 3601);
    CHECK(sm.bolus_given_nl <= 5000LL * 1000);
    CHECK(sm.bolus_given_nl >= 5000LL * 1000 - 1000);     /* within 1 uL */
    /* total = basal for the tick before the bolus started + the bolus */
    int64_t basal_tick = 20000LL * T_NS / NS_PER_NL_HOUR;
    CHECK(sm.delivered_nl - before >= sm.bolus_given_nl + basal_tick - 1);
    CHECK(sm.delivered_nl - before <= sm.bolus_given_nl + 2 * basal_tick + 1);
    CHECK_EQ(good_tick(&sm).rate_ulh, 20000);             /* back to basal */
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).kind, HL_RES_ACCEPTED);
}

static void test_bolus_partial_last_tick(void)
{
    /* 1001 uL at 500 mL/h is 720.72 ticks: the last tick runs slower. */
    hl_sm sm;
    running(&sm, drug(false), 20000);
    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 1001).kind, HL_RES_ACCEPTED);
    bool saw_partial = false;
    for (int i = 0; i < 2000 && sm.bolus_active; i++) {
        hl_tick_out o = good_tick(&sm);
        if (sm.out_is_bolus && o.rate_ulh < 500000) {
            saw_partial = true;
        }
    }
    CHECK(saw_partial);
    CHECK(sm.bolus_given_nl <= 1001LL * 1000);
    CHECK(sm.bolus_given_nl >= 1001LL * 1000 - 2);
}

static void test_bolus_lockout(void)
{
    /* C10 (M3): a second bolus inside the lockout window is refused. */
    hl_profile p = drug(false);
    p.bolus_lockout_s = 60;
    hl_sm sm;
    running(&sm, p, 20000);
    good_tick(&sm);
    int64_t t_start = g_now - T_NS;                       /* last tick time */
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).kind, HL_RES_ACCEPTED);
    while (sm.bolus_active) {
        good_tick(&sm);
    }
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).why, HL_WHY_LOCKOUT);
    while (g_now - T_NS - t_start < SEC(60)) {
        CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).why, HL_WHY_LOCKOUT);
        good_tick(&sm);
    }
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).kind, HL_RES_ACCEPTED);

    /* Antigravity F8 (confirmed): STOP, reload the same drug, START must not
     * reset the lockout. SYN-B (library id 2) has a 300 s lockout. */
    g_now = 0;
    hl_sm_init(&sm, T_NS);
    CHECK_EQ(do_cmd(&sm, HL_CMD_SET_PROFILE, 2).kind, HL_RES_ACCEPTED);
    good_tick(&sm);
    do_cmd(&sm, HL_CMD_START, 5000);
    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).kind, HL_RES_ACCEPTED);
    good_tick(&sm);
    do_cmd(&sm, HL_CMD_STOP, 0);
    CHECK_EQ(do_cmd(&sm, HL_CMD_SET_PROFILE, 2).kind, HL_RES_ACCEPTED);
    CHECK_EQ(do_cmd(&sm, HL_CMD_START, 5000).kind, HL_RES_ACCEPTED);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).why, HL_WHY_LOCKOUT);
    /* the lockout follows the loaded profile: SYN-A has 60 s */
    do_cmd(&sm, HL_CMD_STOP, 0);
    do_cmd(&sm, HL_CMD_SET_PROFILE, 1);
    do_cmd(&sm, HL_CMD_START, 5000);
    good_ticks_until(&sm, g_now + SEC(61));
    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).kind, HL_RES_ACCEPTED);
}

static void test_bolus_counts_only_bolus_volume(void)
{
    hl_sm sm;
    /* A bolus accepted between ticks has not reached the pump yet. */
    running(&sm, drug(false), 100000);
    good_tick(&sm);
    do_cmd(&sm, HL_CMD_BOLUS, 1000);
    good_tick(&sm);
    CHECK_EQ(sm.bolus_given_nl, 0);

    /* L2: old bolus still flowing, then STOP, START, BOLUS before the next
     * tick: the old bolus volume must not count toward the new one. */
    for (int i = 0; i < 10; i++) {
        good_tick(&sm);
    }
    CHECK(sm.out_is_bolus);
    do_cmd(&sm, HL_CMD_STOP, 0);
    do_cmd(&sm, HL_CMD_START, 20000);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 1000).kind, HL_RES_ACCEPTED);
    good_tick(&sm);
    CHECK_EQ(sm.bolus_given_nl, 0);
    CHECK_EQ(sm.bolus_left_nl, 1000LL * 1000);
}

static void test_sensor_loss_degraded(void)
{
    hl_sm sm;
    running(&sm, drug(false), 30000);
    good_tick(&sm);
    do_cmd(&sm, HL_CMD_BOLUS, 2000);
    good_tick(&sm);
    CHECK(sm.bolus_active);

    /* AC2: the first bad sample enters DEGRADED_SAFE in the same tick. */
    hl_tick_out o = tick(&sm, false, 0, true);
    CHECK(o.state_changed);
    CHECK_EQ(o.from, HL_ST_RUNNING);
    CHECK_EQ(o.to, HL_ST_DEGRADED_SAFE);
    CHECK(!sm.bolus_active);                              /* bolus stops */
    CHECK_EQ(o.rate_ulh, 30000);                          /* holds basal */
    CHECK_EQ(o.cap_nl, -1);
    CHECK(sm.alarms & HL_ALARM_SENSOR);

    CHECK_EQ(do_cmd(&sm, HL_CMD_SET_RATE, 5000).why, HL_WHY_BAD_STATE);
    CHECK_EQ(do_cmd(&sm, HL_CMD_BOLUS, 100).why, HL_WHY_BAD_STATE);

    /* 2 good, 1 bad resets the streak; then 3 good recover. */
    good_tick(&sm);
    good_tick(&sm);
    tick(&sm, false, 0, true);
    CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);
    good_tick(&sm);
    good_tick(&sm);
    CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);
    o = good_tick(&sm);
    CHECK_EQ(o.to, HL_ST_RUNNING);
    CHECK_EQ(o.rate_ulh, 30000);
    CHECK(!sm.bolus_active);                              /* bolus not revived */
    CHECK(!(sm.alarms & HL_ALARM_SENSOR));
}

static void test_sensor_flapping(void)
{
    /* L5: fail 1 sample in 4. Each 3-good recovery resets the 5 s timer, so
     * only the flap count can raise the alarm. */
    hl_sm sm;
    running(&sm, drug(false), 30000);
    int entries = 0;
    for (int i = 0; i < 40 && sm.state != HL_ST_ALARM; i++) {
        hl_tick_out o = tick(&sm, false, 0, true);
        if (o.to == HL_ST_DEGRADED_SAFE && o.state_changed) {
            entries++;
        }
        good_tick(&sm);
        good_tick(&sm);
        good_tick(&sm);
    }
    CHECK_EQ(entries, HL_FLAP_MAX);
    CHECK_EQ(sm.state, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_SENSOR_FLAP);

    /* Sliding window (Antigravity F7, confirmed): entries at 0, 9.8, 9.9 and
     * 10.1 s span 10.1 s, so no alarm; a 5th at 10.2 s makes 4 entries in
     * 0.4 s... and 4 in the last 10 s (9.8-10.2): alarm. The old fixed
     * window reset at 10 s and missed it. */
    running(&sm, drug(false), 30000);
    int64_t base = g_now;
    int64_t at_ms[] = { 0, 9800, 9900, 10100, 10200 };
    for (int k = 0; k < 5; k++) {
        good_ticks_until(&sm, base + MS(at_ms[k]));
        tick(&sm, false, 0, true);
        if (k < 4) {
            CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);
            good_tick(&sm);
            good_tick(&sm);
            good_tick(&sm);
            CHECK_EQ(sm.state, HL_ST_RUNNING);
        }
    }
    CHECK_EQ(sm.state, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_SENSOR_FLAP);

    /* Entries every 4 s never put 4 in one 10 s window: no alarm, even after
     * the ring wraps (catches comparing against the wrong ring slot). */
    running(&sm, drug(false), 30000);
    base = g_now;
    for (int k = 0; k < 8; k++) {
        good_ticks_until(&sm, base + SEC(4) * k);
        tick(&sm, false, 0, true);
        CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);
        good_tick(&sm);
        good_tick(&sm);
        good_tick(&sm);
        CHECK_EQ(sm.state, HL_ST_RUNNING);
    }

    /* episodes further apart than the window do not add up */
    running(&sm, drug(false), 30000);
    for (int k = 0; k < 6; k++) {
        tick(&sm, false, 0, true);
        good_tick(&sm);
        good_tick(&sm);
        good_tick(&sm);
        CHECK_EQ(sm.state, HL_ST_RUNNING);
        for (int i = 0; i < (int)(HL_FLAP_WINDOW_NS / T_NS); i++) {
            good_tick(&sm);
        }
    }
    CHECK_EQ(sm.state, HL_ST_RUNNING);
}

static void test_stop_on_fault(void)
{
    /* D2: a stop-on-fault drug stops and waits for an operator RESUME. */
    hl_sm sm;
    running(&sm, drug(true), 30000);
    good_tick(&sm);
    hl_tick_out o = tick(&sm, false, 0, true);
    CHECK_EQ(o.to, HL_ST_DEGRADED_SAFE);
    CHECK_EQ(o.rate_ulh, 0);

    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).why, HL_WHY_NOT_READY); /* 1 good */
    good_tick(&sm);
    o = good_tick(&sm);                                   /* 3 good samples */
    CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);              /* no self-restart */
    CHECK_EQ(o.rate_ulh, 0);
    for (int i = 0; i < 50; i++) {
        CHECK_EQ(good_tick(&sm).rate_ulh, 0);
    }
    CHECK_EQ(do_cmd_src(&sm, HL_CMD_RESUME, 0, HL_SRC_AI_CONFIRMED).why, HL_WHY_SOURCE);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).kind, HL_RES_ACCEPTED);
    CHECK_EQ(sm.state, HL_ST_RUNNING);
    CHECK_EQ(good_tick(&sm).rate_ulh, 30000);

    /* not resumed: still latches ALARM after 5 s, RESUME works from there */
    running(&sm, drug(true), 30000);
    tick(&sm, false, 0, true);
    for (int i = 0; i < (int)(HL_DEGRADED_MAX_NS / T_NS) + 1; i++) {
        good_tick(&sm);
    }
    CHECK_EQ(sm.state, HL_ST_ALARM);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).kind, HL_RES_ACCEPTED);

    /* a hold-rate drug still recovers by itself, and RESUME in DEGRADED
     * is refused for it */
    running(&sm, drug(false), 30000);
    tick(&sm, false, 0, true);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).why, HL_WHY_BAD_STATE);
}

static void test_degraded_timeout(void)
{
    hl_sm sm;
    running(&sm, drug(false), 30000);
    good_tick(&sm);
    int64_t entered = g_now;
    tick(&sm, false, 0, true);
    while (g_now - entered < HL_DEGRADED_MAX_NS) {
        tick(&sm, false, 0, true);
        CHECK_EQ(sm.state, HL_ST_DEGRADED_SAFE);          /* up to 5 s - T */
    }
    CHECK_EQ(g_now - entered, HL_DEGRADED_MAX_NS);
    tick(&sm, false, 0, true);                            /* exactly 5 s */
    CHECK_EQ(sm.state, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_DEGRADED_TIMEOUT);
    CHECK_EQ(good_tick(&sm).rate_ulh, 0);
}

static void test_pump_failure_and_resume(void)
{
    hl_sm sm;
    running(&sm, drug(false), 30000);
    good_tick(&sm);
    do_cmd(&sm, HL_CMD_BOLUS, 1000);
    good_tick(&sm);
    hl_tick_out o = tick(&sm, true, 10000, false);
    CHECK_EQ(o.to, HL_ST_ALARM);
    CHECK_EQ(o.rate_ulh, 0);
    CHECK(!sm.bolus_active);
    CHECK(sm.alarms & HL_ALARM_PUMP);

    /* Driver back: ALARM stays latched, output 0 until RESUME. */
    o = good_tick(&sm);
    CHECK_EQ(sm.state, HL_ST_ALARM);
    CHECK_EQ(o.rate_ulh, 0);

    tick(&sm, false, 0, true);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).why, HL_WHY_NOT_READY);
    good_tick(&sm);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).kind, HL_RES_ACCEPTED);
    CHECK_EQ(sm.state, HL_ST_RUNNING);
    CHECK_EQ(sm.alarms, 0);
    CHECK_EQ(good_tick(&sm).rate_ulh, 30000);
    CHECK(!sm.bolus_active);
}

static void test_pump_failure_beats_sensor_failure(void)
{
    hl_sm sm;
    running(&sm, drug(false), 30000);
    hl_tick_out o = tick(&sm, false, 0, false);
    CHECK_EQ(o.to, HL_ST_ALARM);
    CHECK(sm.alarms & HL_ALARM_PUMP);
}

static void test_occlusion(void)
{
    hl_sm sm;
    running(&sm, drug(false), 30000);
    CHECK_EQ(tick(&sm, true, HL_OCCLUSION_PA - 1, true).to, HL_ST_RUNNING);
    hl_tick_out o = tick(&sm, true, HL_OCCLUSION_PA, true);
    CHECK_EQ(o.to, HL_ST_ALARM);
    CHECK_EQ(o.rate_ulh, 0);
    CHECK(sm.alarms & HL_ALARM_OCCLUSION);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).why, HL_WHY_NOT_READY);

    running(&sm, drug(false), 30000);                     /* also ends DEGRADED */
    tick(&sm, false, 0, true);
    CHECK_EQ(tick(&sm, true, HL_OCCLUSION_PA + 5, true).to, HL_ST_ALARM);
}

static void test_stop_from_any_state(void)
{
    hl_sm sm;
    running(&sm, drug(false), 30000);
    tick(&sm, false, 0, true);
    CHECK_EQ(do_cmd(&sm, HL_CMD_STOP, 0).kind, HL_RES_ACCEPTED);
    CHECK_EQ(sm.state, HL_ST_IDLE);
    running(&sm, drug(false), 30000);
    tick(&sm, true, 10000, false);
    do_cmd(&sm, HL_CMD_STOP, 0);
    CHECK_EQ(sm.state, HL_ST_IDLE);
    CHECK_EQ(sm.alarms, 0);
    CHECK_EQ(good_tick(&sm).rate_ulh, 0);
    CHECK_EQ(do_cmd(&sm, HL_CMD_RESUME, 0).why, HL_WHY_BAD_STATE);
}

static void test_clock_backwards(void)
{
    /* L1: ticks at 2T, then T, then 3T must not count volume twice. */
    hl_sm sm;
    running(&sm, drug(false), 36000);                     /* 36 mL/h = 100 nL per T */
    good_tick(&sm);
    int64_t start = sm.delivered_nl;
    int64_t t = g_now;
    g_now = t + T_NS;     good_tick(&sm);                 /* +2T from last: 200 nL? no: TTL */
    g_now = t;            good_tick(&sm);                 /* backwards */
    g_now = t + 2 * T_NS; good_tick(&sm);
    CHECK_EQ(sm.clock_backsteps, 1);
    CHECK(sm.alarms & HL_ALARM_CLOCK);
    /* real span is 3T at 100 nL per T: exactly 300 nL, counted once */
    CHECK_EQ(sm.delivered_nl - start, 300);
}

/* Random commands, faults and stalls: safety bounds hold on every tick. */
static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;
static uint32_t rnd(uint32_t n)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng % n);
}

static void test_random_safety(void)
{
    int short_stalls = 0;
    for (int run = 0; run < 200; run++) {
        hl_profile p = drug(run % 2 == 0);
        p.bolus_lockout_s = (int32_t)(run % 3) * 5;
        hl_sm sm;
        g_now = 0;
        hl_sm_init(&sm, T_NS);
        hl_sm_load_profile(&sm, &p);

        int64_t bolus_applied_nl = 0;
        int64_t bolus_sum_nl = 0;
        int64_t bolus_allow_nl = 0;
        int64_t basal_bound_nl = 0;

        for (int i = 0; i < 4000; i++) {
          /* 1-3 commands between two ticks (e.g. STOP, START, BOLUS) */
          int burst = 1 + (int)rnd(3);
          for (int b = 0; b < burst; b++) {
            uint32_t c = rnd(100);
            hl_source src = (hl_source)(1 + rnd(3));
            if (c < 3) {
                do_cmd_src(&sm, HL_CMD_START, (int32_t)rnd(300000) - 1000, src);
            } else if (c < 6) {
                const int32_t basal_before = sm.basal_ulh;
                do_cmd_src(&sm, HL_CMD_SET_RATE, (int32_t)rnd(300000) - 1000, src);
                if (src == HL_SRC_AI_CONFIRMED) {
                    CHECK(sm.basal_ulh <= basal_before);  /* C11: the AI never raises */
                }
            } else if (c < 9) {
                hl_result r = do_cmd_src(&sm, HL_CMD_BOLUS, (int32_t)rnd(20000) - 100, src);
                if (r.kind != HL_RES_REJECTED) {
                    CHECK(src != HL_SRC_AI_CONFIRMED);
                    CHECK(r.applied <= p.max_bolus_ul);
                    bolus_applied_nl = (int64_t)r.applied * 1000;
                    bolus_allow_nl += bolus_applied_nl;
                }
            } else if (c < 10) {
                do_cmd_src(&sm, HL_CMD_STOP, 0, src);
            } else if (c < 11) {
                do_cmd_src(&sm, HL_CMD_RESUME, 0, src);
            }
            CHECK(sm.basal_ulh >= 0 && sm.basal_ulh <= p.max_rate_ulh);
          }

            bool sensor = rnd(100) >= 5;
            bool pump = rnd(100) >= 2;
            int32_t pressure = rnd(200) == 0 ? HL_OCCLUSION_PA : 20000;
            int64_t dt = T_NS + (int64_t)rnd(2000000) - 1000000;   /* jitter */
            if (rnd(200) == 0) {
                dt = MS(50) + (int64_t)rnd(3000) * 1000000;       /* stall */
            }

            bool prev_bolus = sm.out_is_bolus;
            int32_t prev_rate = sm.out_rate_ulh;
            int64_t prev_expire = sm.out_expire_ns;
            int64_t prev_tick = sm.last_tick_ns;
            int64_t before = sm.delivered_nl;
            const hl_state state_before = sm.state;
            const uint32_t stalls_before = sm.stall_count;

            hl_tick_in in = { g_now, sensor, pressure, pump };
            hl_tick_out o;
            hl_sm_tick(&sm, &in, &o);

            /* H1: a stall past the expiry of a flowing command is always
             * counted; it latches ALARM STALL for a stop_on_fault drug, or
             * for a tick gap above HL_STALL_LATCH_NS. */
            const bool stalled = i > 0 && prev_rate > 0 && g_now > prev_expire;
            CHECK_EQ(sm.stall_count - stalls_before, stalled ? 1 : 0);
            if (stalled && (state_before == HL_ST_RUNNING || state_before == HL_ST_DEGRADED_SAFE) &&
                (p.stop_on_fault || g_now - prev_tick > HL_STALL_LATCH_NS)) {
                CHECK_EQ(sm.state, HL_ST_ALARM);
                CHECK(sm.alarms & HL_ALARM_STALL);
                CHECK_EQ(o.rate_ulh, 0);
            }
            if (stalled && !p.stop_on_fault && g_now - prev_tick <= HL_STALL_LATCH_NS) {
                short_stalls++;                           /* allowed to restart */
            }

            int64_t delta = sm.delivered_nl - before;
            CHECK(delta >= 0);
            if (i > 0) {
                int64_t end = g_now < prev_expire ? g_now : prev_expire;
                int64_t run_ns = end > prev_tick ? end - prev_tick : 0;
                CHECK(run_ns <= HL_CMD_TTL_PERIODS * T_NS);
                if (prev_bolus) {
                    bolus_sum_nl += delta;
                } else {
                    /* basal phase: at most the commanded rate, at most max */
                    CHECK(prev_rate <= p.max_rate_ulh);
                    CHECK(delta <= (int64_t)prev_rate * run_ns / NS_PER_NL_HOUR + 1);
                    basal_bound_nl += (int64_t)p.max_rate_ulh * run_ns / NS_PER_NL_HOUR + 1;
                }
            }
            CHECK(sm.bolus_given_nl <= bolus_applied_nl);

            CHECK(o.rate_ulh >= 0);
            if (sm.state == HL_ST_IDLE || sm.state == HL_ST_ALARM) {
                CHECK_EQ(o.rate_ulh, 0);
                CHECK(!sm.bolus_active);
            }
            if (sm.state == HL_ST_DEGRADED_SAFE) {
                CHECK(!sm.bolus_active);
                CHECK(o.rate_ulh == (p.stop_on_fault ? 0 : sm.basal_ulh));
            }
            if (sm.out_is_bolus) {
                CHECK(o.rate_ulh <= p.bolus_rate_ulh);
                CHECK(o.cap_nl >= 0 && o.cap_nl <= bolus_applied_nl);
            } else {
                CHECK(o.rate_ulh <= p.max_rate_ulh);
                CHECK_EQ(o.cap_nl, -1);
            }
            g_now += dt;
        }
        CHECK(bolus_sum_nl <= bolus_allow_nl);
        CHECK(sm.delivered_nl <= basal_bound_nl + bolus_allow_nl);
    }
    CHECK(short_stalls > 0); /* the random stalls also hit the short, non-latching case */
}

/* ---------------- gateway request lines (protocol.md) ---------------- */

static void test_json_line(void)
{
    /* Codex pre-ship Low: one complete flat object per line, nothing else. */
    CHECK(hl_json_line_ok("{\"op\":\"cmd\",\"id\":\"c1\",\"kind\":\"start\",\"value\":1000}"));
    CHECK(hl_json_line_ok("{\"op\": \"confirm\", \"id\": \"c-adv\", \"advisory\": 7, \"epoch\": null}"));
    CHECK(hl_json_line_ok("  {\"op\":\"cmd\",\"value\":-5}  \r"));
    CHECK(hl_json_line_ok("{\"a\":\"x\\\"y\\\\\",\"b\":true,\"c\":false}"));
    CHECK(hl_json_line_ok("{}"));

    CHECK(!hl_json_line_ok("{\"op\":\"cmd\",\"id\":\"x\",\"kind\":\"start\",\"value\":1000")); /* no '}' */
    CHECK(!hl_json_line_ok("{\"op\":\"cmd\",\"id\":\"x\""));
    CHECK(!hl_json_line_ok("{\"op\":\"cmd\"} {\"op\":\"cmd\"}"));   /* two objects */
    CHECK(!hl_json_line_ok("{\"op\":\"cmd\"}x"));                  /* trailing bytes */
    CHECK(!hl_json_line_ok("{\"op\":\"cmd\",}"));                  /* trailing comma */
    CHECK(!hl_json_line_ok("{\"op\" \"cmd\"}"));                   /* no colon */
    CHECK(!hl_json_line_ok("{\"op\":\"cmd\" \"id\":\"x\"}"));      /* no comma */
    CHECK(!hl_json_line_ok("{\"v\":{\"a\":1}}"));                  /* nested object */
    CHECK(!hl_json_line_ok("{\"v\":[1]}"));                        /* array */
    CHECK(!hl_json_line_ok("{\"v\":1.5}"));                        /* not an integer */
    CHECK(!hl_json_line_ok("{\"v\":+1}"));
    CHECK(!hl_json_line_ok("{\"v\":-true}"));                      /* '-' needs a digit */
    CHECK(!hl_json_line_ok("{\"v\":-}"));
    CHECK(!hl_json_line_ok("{\"v\":\"a\\q\"}"));                   /* bad escape */
    CHECK(!hl_json_line_ok("{\"v\":\"a\tb\"}"));                   /* raw control byte */
    CHECK(!hl_json_line_ok("{\"v\":\"open"));
    CHECK(!hl_json_line_ok("{op:1}"));
    CHECK(!hl_json_line_ok("[]"));
    CHECK(!hl_json_line_ok(""));

    long v = 0;
    char str[16];
    CHECK(hl_json_int("{\"op\":\"cmd\",\"value\":1000}", "value", &v));
    CHECK_EQ(v, 1000);
    CHECK(hl_json_int("{\"value\" : 42 , \"op\":\"cmd\"}", "value", &v));
    CHECK_EQ(v, 42);
    v = 7;
    CHECK(!hl_json_int("{\"op\":\"cmd\",\"value\":1000", "value", &v));   /* unterminated */
    CHECK_EQ(v, 7);
    CHECK(!hl_json_int("{\"value\":12abc}", "value", &v));
    CHECK(!hl_json_int("{\"value\":\"12\"}", "value", &v));
    CHECK(!hl_json_int("{\"id\":\"value\"}", "value", &v));              /* key position only */
    CHECK(hl_json_str("{\"op\":\"cmd\",\"kind\":\"stop\"}", "kind", str, sizeof str));
    CHECK(strcmp(str, "stop") == 0);
    CHECK(!hl_json_str("{\"kind\":\"averyveryverylongvalue\"}", "kind", str, sizeof str)); /* does not fit */
    CHECK(!hl_json_str("{\"kind\":5}", "kind", str, sizeof str));

    /* Request ids (gateway reqid[24]): present + not a string or too long =
     * refused (preship review finding 4). */
    char id[24];
    CHECK(hl_json_has("{\"op\":\"cmd\",\"id\":\"x\"}", "id"));
    CHECK(hl_json_has("{\"id\":5}", "id"));
    CHECK(!hl_json_has("{\"op\":\"cmd\"}", "id"));
    CHECK(!hl_json_has("{\"op\":\"id\"}", "id"));                    /* value, not key */
    CHECK(hl_json_str("{\"id\":\"abcdefghijklmnopqrstuvw\"}", "id", id, sizeof id));   /* 23 */
    CHECK_EQ(strlen(id), 23);
    CHECK(!hl_json_str("{\"id\":\"abcdefghijklmnopqrstuvwx\"}", "id", id, sizeof id)); /* 24 */
    CHECK(!hl_json_str("{\"id\":5}", "id", id, sizeof id));
}

/* ---------------- jitter (rt-design 4, 10) ---------------- */

static void test_jitter_init(void)
{
    hl_jitter j;
    CHECK(!hl_jitter_init(&j, 0, 0, 1));
    CHECK(!hl_jitter_init(&j, 0, T_NS, 0));
    CHECK(hl_jitter_init(&j, 0, T_NS, T_NS / 2));
}

static void test_jitter_perfect(void)
{
    hl_jitter j;
    hl_jitter_init(&j, MS(100), T_NS, T_NS / 2);
    for (int n = 0; n < 100; n++) {
        int64_t wake = MS(100) + n * T_NS;
        hl_jitter_tick_info t = hl_jitter_tick(&j, wake, wake + MS(1));
        CHECK_EQ(t.n, n);
        CHECK_EQ(t.lateness_ns, 0);
        CHECK_EQ(t.misses, 0);
        CHECK(!t.dup);
    }
    CHECK_EQ(j.ticks, 100);
    CHECK_EQ(j.misses, 0);
    CHECK_EQ(j.late.max, 0);
    CHECK_EQ(j.period.count, 99);
    CHECK_EQ(j.period.min, T_NS);
    CHECK_EQ(j.period.max, T_NS);
    CHECK_EQ(hl_stat_mean(&j.period), T_NS);
    CHECK_EQ(j.late_hist[0], 100);
    CHECK_EQ(j.period_hist[1 + HL_PERIOD_SPAN_NS / HL_JIT_BIN_NS], 99);
}

static void test_jitter_early_wake(void)
{
    /* M1: a wake 1 ns early is tick n with lateness -1, not a duplicate,
     * and it must not cause a false skip on the next tick. */
    hl_jitter j;
    hl_jitter_init(&j, 0, T_NS, T_NS / 2);
    hl_jitter_tick(&j, 0, 10);
    hl_jitter_tick(&j, T_NS, T_NS + 10);
    hl_jitter_tick_info t = hl_jitter_tick(&j, 2 * T_NS - 1, 2 * T_NS + 10);
    CHECK(!t.dup);
    CHECK_EQ(t.n, 2);
    CHECK_EQ(t.lateness_ns, -1);
    t = hl_jitter_tick(&j, 3 * T_NS, 3 * T_NS + 10);
    CHECK_EQ(t.n, 3);
    CHECK_EQ(t.misses, 0);
    CHECK_EQ(j.misses, 0);
    CHECK_EQ(j.late.min, -1);
}

static void test_jitter_late_and_deadline(void)
{
    hl_jitter j;
    hl_jitter_init(&j, 0, T_NS, T_NS / 2);
    hl_jitter_tick(&j, 0, 100);
    /* woke 30 us late, work done exactly at the 5 ms deadline */
    hl_jitter_tick_info t = hl_jitter_tick(&j, T_NS + 30000, T_NS + T_NS / 2);
    CHECK_EQ(t.lateness_ns, 30000);
    CHECK_EQ(t.misses, 0);
    CHECK_EQ(j.late_hist[1], 1);                          /* 25-50 us bin */
    /* done 1 ns after the deadline */
    t = hl_jitter_tick(&j, 2 * T_NS, 2 * T_NS + T_NS / 2 + 1);
    CHECK_EQ(t.misses, 1);
    CHECK_EQ(j.late_done, 1);
    /* woke 2 ms late: lateness overflow bin, no skip */
    t = hl_jitter_tick(&j, 3 * T_NS + MS(2), 3 * T_NS + MS(3));
    CHECK_EQ(t.misses, 0);
    CHECK_EQ(j.late_hist[HL_LATE_BINS], 1);
    CHECK_EQ(j.late.max, MS(2));
    CHECK_EQ(j.misses, 1);
}

static void test_jitter_stall(void)
{
    /* M1: a 15 ms late wake reports 15 ms lateness and one skipped tick. */
    hl_jitter j;
    hl_jitter_init(&j, 0, T_NS, T_NS / 2);
    hl_jitter_tick(&j, 0, 10);
    hl_jitter_tick_info t = hl_jitter_tick(&j, T_NS + MS(15), T_NS + MS(15) + 10);
    CHECK_EQ(t.lateness_ns, MS(15));
    CHECK_EQ(t.n, 2);
    /* tick 1 skipped, and tick 2 starts 5 ms after e_2, so its work ends
     * after the 5 ms deadline too */
    CHECK_EQ(t.misses, 2);
    CHECK_EQ(j.late.max, MS(15));
    CHECK_EQ(j.skipped, 1);
    CHECK_EQ(j.late_done, 1);

    /* a 35 ms stall after tick 2: ticks 3, 4, 5 skipped, tick 6 runs */
    t = hl_jitter_tick(&j, 6 * T_NS + 100, 6 * T_NS + 200);
    CHECK_EQ(t.n, 6);
    CHECK_EQ(t.misses, 3);
    CHECK_EQ(j.skipped, 4);
    CHECK_EQ(j.period_hist[HL_PERIOD_BINS + 1], 2);       /* period overflow */
    /* queued pulses arrive at once: duplicates, no stats */
    t = hl_jitter_tick(&j, 6 * T_NS + 300, 6 * T_NS + 400);
    CHECK(t.dup);
    t = hl_jitter_tick(&j, 6 * T_NS + 500, 6 * T_NS + 600);
    CHECK(t.dup);
    CHECK_EQ(j.dup_pulses, 2);
    CHECK_EQ(j.ticks, 3);
    CHECK_EQ(j.misses, 5);
    /* back on time */
    t = hl_jitter_tick(&j, 7 * T_NS, 7 * T_NS + 10);
    CHECK_EQ(t.n, 7);
    CHECK_EQ(t.misses, 0);
}

static void test_jitter_wake_done_split(void)
{
    /* The loop calls wake() before the work, so it can skip a dup pulse
     * without doing driver I/O, then done() after the work. */
    hl_jitter j;
    hl_jitter_init(&j, 0, T_NS, T_NS / 2);
    hl_jitter_tick_info w = hl_jitter_wake(&j, 0);
    CHECK(!w.dup);
    CHECK_EQ(hl_jitter_done(&j, MS(1)), 0);
    CHECK_EQ(hl_jitter_done(&j, MS(9)), 0);             /* no pending wake */
    w = hl_jitter_wake(&j, T_NS + MS(3));                /* stall 3 ms */
    CHECK(!w.dup);
    CHECK_EQ(hl_jitter_done(&j, T_NS + MS(6)), 1);      /* past e_1 + 5 ms */
    w = hl_jitter_wake(&j, T_NS + MS(3) + 50);           /* queued dup */
    CHECK(w.dup);
    CHECK_EQ(hl_jitter_done(&j, T_NS + MS(9)), 0);      /* dup: nothing to judge */
    CHECK_EQ(j.misses, 1);
    CHECK_EQ(j.late_done, 1);
    CHECK_EQ(j.ticks, 2);
}

static void test_jitter_startup_miss(void)
{
    /* M2: the first handled tick is tick 5: ticks 0-4 were missed. */
    hl_jitter j;
    hl_jitter_init(&j, MS(100), T_NS, T_NS / 2);
    hl_jitter_tick_info t = hl_jitter_tick(&j, MS(100) + 5 * T_NS, MS(100) + 5 * T_NS + 10);
    CHECK_EQ(t.n, 5);
    CHECK_EQ(t.misses, 5);
    CHECK_EQ(j.skipped, 5);
    /* a wake long before t0 is not tick 0 */
    hl_jitter_init(&j, MS(100), T_NS, T_NS / 2);
    t = hl_jitter_tick(&j, MS(90), MS(90) + 10);
    CHECK(t.dup);
    t = hl_jitter_tick(&j, MS(100), MS(100) + 10);
    CHECK(!t.dup);
    CHECK_EQ(t.n, 0);
}

static void test_jitter_period_bins(void)
{
    hl_jitter j;
    hl_jitter_init(&j, 0, T_NS, T_NS / 2);
    hl_jitter_tick(&j, 0, 10);
    hl_jitter_tick(&j, T_NS + 400000, T_NS + 400010);      /* period T+400us */
    hl_jitter_tick(&j, 2 * T_NS, 2 * T_NS + 10);            /* period T-400us */
    CHECK_EQ(j.period_hist[1 + (HL_PERIOD_SPAN_NS + 400000) / HL_JIT_BIN_NS], 1);
    CHECK_EQ(j.period_hist[1 + (HL_PERIOD_SPAN_NS - 400000) / HL_JIT_BIN_NS], 1);
    hl_jitter_tick(&j, 3 * T_NS + 600000, 3 * T_NS + 600010);
    hl_jitter_tick(&j, 4 * T_NS, 4 * T_NS + 10);            /* period T-600us */
    CHECK_EQ(j.period_hist[0], 1);
    CHECK_EQ(j.period_hist[HL_PERIOD_BINS + 1], 1);         /* T+600us */
    CHECK_EQ(j.period.min, T_NS - 600000);
    CHECK_EQ(j.misses, 0);
}

int main(void)
{
    test_profile_valid();
    test_clamp_rate();
    test_clamp_bolus();
    test_druglib();
    test_init();
    test_start_rules();
    test_sources();
    test_set_rate_and_idle_rules();
    test_dose_accounting_exact();
    test_stall_basal();
    test_stall_bolus();
    test_stall_alarm_needs_resume();
    test_bolus_exact();
    test_bolus_partial_last_tick();
    test_bolus_lockout();
    test_bolus_counts_only_bolus_volume();
    test_sensor_loss_degraded();
    test_sensor_flapping();
    test_stop_on_fault();
    test_degraded_timeout();
    test_pump_failure_and_resume();
    test_pump_failure_beats_sensor_failure();
    test_occlusion();
    test_stop_from_any_state();
    test_clock_backwards();
    test_random_safety();
    test_json_line();
    test_jitter_init();
    test_jitter_perfect();
    test_jitter_early_wake();
    test_jitter_late_and_deadline();
    test_jitter_stall();
    test_jitter_wake_done_split();
    test_jitter_startup_miss();
    test_jitter_period_bins();

    printf("%d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
