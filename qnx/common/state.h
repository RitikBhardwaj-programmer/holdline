/* Pure infusion state machine and dose accounting, rt-design.md section 9.
 * No I/O, no clocks: the control loop passes time and driver results in. */
#ifndef HOLDLINE_STATE_H
#define HOLDLINE_STATE_H

#include "proto.h"

#define HL_RECOVER_GOOD 3                     /* good samples in a row */
#define HL_DEGRADED_MAX_NS 5000000000LL       /* 5 s */
#define HL_FLAP_WINDOW_NS 10000000000LL       /* 10 s */
#define HL_FLAP_MAX 3                         /* DEGRADED entries per sliding window */
#define HL_OCCLUSION_PA 80000                 /* synthetic limit */
#define HL_CMD_TTL_PERIODS 2                  /* pump command lifetime */
/* A stall past the pump expiry latches ALARM STALL for a stop_on_fault drug
 * at once; for any other drug only if the tick gap is longer than this, so
 * one VM wake delay does not stop a basal infusion (rt-design 12d). */
#define HL_STALL_LATCH_NS 100000000LL         /* 100 ms */

typedef enum {
    HL_ST_IDLE = 0,
    HL_ST_RUNNING,
    HL_ST_DEGRADED_SAFE,
    HL_ST_ALARM
} hl_state;

/* Alarm cause bits (cleared by STOP, RESUME or START). */
#define HL_ALARM_SENSOR 0x1u
#define HL_ALARM_PUMP 0x2u
#define HL_ALARM_OCCLUSION 0x4u
#define HL_ALARM_DEGRADED_TIMEOUT 0x8u
#define HL_ALARM_SENSOR_FLAP 0x10u
#define HL_ALARM_CLOCK 0x20u                  /* a tick time went backwards */
#define HL_ALARM_STALL 0x40u                  /* the loop stalled past the pump expiry */

typedef struct {
    int64_t now_ns;      /* tick wake time */
    bool sensor_ok;      /* sample arrived in time and passed checks */
    int32_t pressure_pa; /* valid only when sensor_ok */
    bool pump_ok;        /* the previous pump write succeeded */
} hl_tick_in;

/* The pump command for this tick. pump_mgr must enforce expire_ns and
 * cap_nl itself (rt-design.md section 4): if the loop stalls, the pump
 * stops at expire_ns, and a bolus stops at its remaining volume. */
typedef struct {
    int32_t rate_ulh;
    int64_t expire_ns;   /* pump drops to 0 after this time */
    int64_t cap_nl;      /* max volume for this command, -1 = no cap */
    bool state_changed;
    hl_state from;
    hl_state to;
} hl_tick_out;

typedef struct {
    hl_state state;
    int64_t period_ns;

    bool have_profile;
    hl_profile profile;

    int32_t basal_ulh;
    bool bolus_active;
    int64_t bolus_left_nl;
    int64_t bolus_given_nl;   /* delivered by the current or last bolus */
    uint32_t bolus_gen;       /* +1 per accepted bolus */
    bool have_bolus_start;    /* kept across profile reloads (lockout) */
    int64_t last_bolus_start_ns;

    /* last pump command, mirrored so accounting matches the pump */
    int32_t out_rate_ulh;
    bool out_is_bolus;
    uint32_t out_bolus_gen;   /* which bolus that command belonged to */
    int64_t out_expire_ns;
    int64_t out_cap_nl;
    int64_t delivered_nl;     /* total delivered (model of the pump) */
    int64_t dose_rem;

    bool have_tick;
    int64_t last_tick_ns;
    bool last_sensor_ok;
    bool last_pump_ok;
    int32_t last_pressure_pa;

    int good_streak;
    int64_t degraded_since_ns;
    int flap_n;                        /* entries stored, up to HL_FLAP_MAX */
    int flap_next;                     /* ring write index */
    int64_t flap_times[HL_FLAP_MAX];   /* last DEGRADED entry times */
    uint32_t alarms;
    uint32_t clock_backsteps;
    uint32_t stall_count;     /* ticks that found a flowing command expired (latched or not) */
} hl_sm;

/* false if period_ns <= 0 */
bool hl_sm_init(hl_sm *sm, int64_t period_ns);
/* Load a validated profile directly (tests and the library path). */
hl_result hl_sm_load_profile(hl_sm *sm, const hl_profile *p);
hl_result hl_sm_command(hl_sm *sm, const hl_cmd *cmd);
void hl_sm_tick(hl_sm *sm, const hl_tick_in *in, hl_tick_out *out);
const char *hl_state_name(hl_state s);

#endif
