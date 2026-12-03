#include "state.h"

#include <stddef.h>
#include <string.h>

#include "clamp.h"
#include "druglib.h"

/* rate [uL/h] * dt [ns] / NS_PER_NL_HOUR = volume [nL] */
#define NS_PER_NL_HOUR (HL_NS_PER_HOUR / HL_NL_PER_UL)
/* Keep rate*dt inside int64: 999000 uL/h * 1e12 ns < 9.2e18. */
#define ACCOUNT_CHUNK_NS 1000000000000LL
#define NS_PER_S 1000000000LL

bool hl_sm_init(hl_sm *sm, int64_t period_ns)
{
    memset(sm, 0, sizeof(*sm));
    sm->state = HL_ST_IDLE;
    sm->period_ns = period_ns;
    sm->out_cap_nl = -1;
    return period_ns > 0;
}

const char *hl_state_name(hl_state s)
{
    switch (s) {
    case HL_ST_IDLE: return "IDLE";
    case HL_ST_RUNNING: return "RUNNING";
    case HL_ST_DEGRADED_SAFE: return "DEGRADED_SAFE";
    case HL_ST_ALARM: return "ALARM";
    }
    return "?";
}

static hl_result result(hl_result_kind kind, hl_reason why, int32_t requested, int32_t applied)
{
    hl_result r = { kind, why, requested, applied };
    return r;
}

static void cancel_bolus(hl_sm *sm)
{
    sm->bolus_active = false;
    sm->bolus_left_nl = 0;
}

static void reset_fault_tracking(hl_sm *sm)
{
    sm->alarms = 0;
    sm->good_streak = 0;
    sm->flap_n = 0;
    sm->flap_next = 0;
}

/* Volume the pump delivered since the last tick. It mirrors what pump_mgr
 * does with the last command: run at out_rate until out_expire_ns, and
 * never past out_cap_nl. A failed write is still counted (upper bound). */
static void account(hl_sm *sm, int64_t now_ns)
{
    int64_t end = now_ns < sm->out_expire_ns ? now_ns : sm->out_expire_ns;
    int64_t dt_ns = end - sm->last_tick_ns;
    int64_t nl = 0;

    while (dt_ns > 0) {
        int64_t step = dt_ns > ACCOUNT_CHUNK_NS ? ACCOUNT_CHUNK_NS : dt_ns;
        int64_t total = (int64_t)sm->out_rate_ulh * step + sm->dose_rem;
        nl += total / NS_PER_NL_HOUR;
        sm->dose_rem = total % NS_PER_NL_HOUR;
        dt_ns -= step;
    }
    if (sm->out_cap_nl >= 0 && nl >= sm->out_cap_nl) {
        nl = sm->out_cap_nl;
        sm->dose_rem = 0;
    }
    sm->delivered_nl += nl;
    /* Only volume from a command of the CURRENT bolus counts toward it. */
    if (sm->out_is_bolus && sm->bolus_active && sm->out_bolus_gen == sm->bolus_gen) {
        sm->bolus_given_nl += nl;
        sm->bolus_left_nl -= nl;
        if (sm->bolus_left_nl <= 0) {
            cancel_bolus(sm);
        }
    }
}

static void enter_alarm(hl_sm *sm, uint32_t cause)
{
    cancel_bolus(sm);
    sm->state = HL_ST_ALARM;
    sm->alarms |= cause;
}

static void enter_degraded(hl_sm *sm, int64_t now_ns)
{
    /* A sensor that keeps failing and recovering never reaches the 5 s
     * timeout. Sliding window: if this is the (HL_FLAP_MAX+1)th entry within
     * HL_FLAP_WINDOW_NS, raise the alarm. The ring holds the last entries;
     * at flap_next sits the oldest of them once the ring is full. */
    bool flapping = sm->flap_n == HL_FLAP_MAX &&
                    now_ns - sm->flap_times[sm->flap_next] < HL_FLAP_WINDOW_NS;
    sm->flap_times[sm->flap_next] = now_ns;
    sm->flap_next = (sm->flap_next + 1) % HL_FLAP_MAX;
    if (sm->flap_n < HL_FLAP_MAX) {
        sm->flap_n++;
    }
    if (flapping) {
        enter_alarm(sm, HL_ALARM_SENSOR | HL_ALARM_SENSOR_FLAP);
        return;
    }
    cancel_bolus(sm);
    sm->state = HL_ST_DEGRADED_SAFE;
    sm->alarms |= HL_ALARM_SENSOR;
    sm->good_streak = 0;
    sm->degraded_since_ns = now_ns;
}

/* Bolus rate, lowered on the last tick so the bolus ends on time. The pump
 * cap (cap_nl) is what guarantees no overshoot; this only keeps it smooth. */
static int32_t bolus_rate_now(const hl_sm *sm)
{
    int32_t rate = sm->profile.bolus_rate_ulh;
    int64_t need = sm->bolus_left_nl * NS_PER_NL_HOUR / sm->period_ns;
    if (need < rate) {
        rate = (int32_t)need;
    }
    return rate;
}

void hl_sm_tick(hl_sm *sm, const hl_tick_in *in, hl_tick_out *out)
{
    hl_state from = sm->state;
    int64_t now = in->now_ns;
    /* The loop stalled past the expiry of a flowing command: the pump stopped
     * on its own watchdog. A stop_on_fault drug never restarts by itself; any
     * other drug latches only for a gap above HL_STALL_LATCH_NS. Every such
     * stall is counted, so a short one stays visible in telemetry. */
    const bool stalled = sm->have_tick && sm->out_rate_ulh > 0 && now > sm->out_expire_ns;
    const bool latch = stalled && (sm->profile.stop_on_fault || now - sm->last_tick_ns > HL_STALL_LATCH_NS);
    if (stalled) {
        sm->stall_count++;
    }

    if (sm->have_tick && now < sm->last_tick_ns) {
        /* Never move time backwards: that would count volume twice. */
        sm->clock_backsteps++;
        sm->alarms |= HL_ALARM_CLOCK;
        now = sm->last_tick_ns;
    }
    if (sm->have_tick) {
        account(sm, now);
    }
    sm->have_tick = true;
    sm->last_tick_ns = now;
    sm->last_sensor_ok = in->sensor_ok;
    sm->last_pump_ok = in->pump_ok;
    if (in->sensor_ok) {
        sm->last_pressure_pa = in->pressure_pa;
    }

    if (sm->state == HL_ST_RUNNING || sm->state == HL_ST_DEGRADED_SAFE) {
        if (latch) {
            /* Leaving it needs an operator RESUME, as for D2. */
            enter_alarm(sm, HL_ALARM_STALL);
        } else if (!in->pump_ok) {
            enter_alarm(sm, HL_ALARM_PUMP);
        } else if (in->sensor_ok && in->pressure_pa >= HL_OCCLUSION_PA) {
            enter_alarm(sm, HL_ALARM_OCCLUSION);
        } else if (sm->state == HL_ST_RUNNING && !in->sensor_ok) {
            enter_degraded(sm, now);
        } else if (sm->state == HL_ST_DEGRADED_SAFE) {
            sm->good_streak = in->sensor_ok ? sm->good_streak + 1 : 0;
            /* D2: a stop-on-fault drug never restarts by itself; it waits
             * in DEGRADED_SAFE (rate 0) for an operator RESUME. */
            if (sm->good_streak >= HL_RECOVER_GOOD && !sm->profile.stop_on_fault) {
                sm->state = HL_ST_RUNNING;
                sm->alarms &= ~HL_ALARM_SENSOR;
            } else if (now - sm->degraded_since_ns >= HL_DEGRADED_MAX_NS) {
                enter_alarm(sm, HL_ALARM_DEGRADED_TIMEOUT);
            }
        }
    }

    int32_t rate = 0;
    bool is_bolus = false;
    if (sm->state == HL_ST_RUNNING) {
        if (sm->bolus_active) {
            rate = bolus_rate_now(sm);
            is_bolus = rate > 0;
            if (!is_bolus) {
                cancel_bolus(sm); /* less than one tick of volume left */
                rate = sm->basal_ulh;
            }
        } else {
            rate = sm->basal_ulh;
        }
    } else if (sm->state == HL_ST_DEGRADED_SAFE) {
        rate = sm->profile.stop_on_fault ? 0 : sm->basal_ulh;
    }
    /* IDLE and ALARM write 0 on every tick; a write that succeeds again is
     * how the loop learns the pump driver is back. */

    sm->out_rate_ulh = rate;
    sm->out_is_bolus = is_bolus;
    sm->out_bolus_gen = sm->bolus_gen;
    sm->out_expire_ns = now + HL_CMD_TTL_PERIODS * sm->period_ns;
    sm->out_cap_nl = is_bolus ? sm->bolus_left_nl : -1;

    out->rate_ulh = rate;
    out->expire_ns = sm->out_expire_ns;
    out->cap_nl = sm->out_cap_nl;
    out->from = from;
    out->to = sm->state;
    out->state_changed = from != sm->state;
}

static bool ready(const hl_sm *sm)
{
    return sm->have_tick && sm->last_sensor_ok && sm->last_pump_ok &&
           sm->last_pressure_pa < HL_OCCLUSION_PA;
}

hl_result hl_sm_load_profile(hl_sm *sm, const hl_profile *p)
{
    if (sm->state != HL_ST_IDLE) {
        return result(HL_RES_REJECTED, HL_WHY_BAD_STATE, 0, 0);
    }
    if (!hl_profile_valid(p)) {
        return result(HL_RES_REJECTED, HL_WHY_BAD_PROFILE, 0, 0);
    }
    sm->profile = *p;
    sm->profile.name[HL_PROFILE_NAME_LEN - 1] = '\0';
    sm->have_profile = true;
    /* have_bolus_start is kept on purpose: STOP, SET_PROFILE, START must not
     * reset the bolus lockout (C10). The new profile's lockout applies. */
    return result(HL_RES_ACCEPTED, HL_WHY_NONE, p->id, p->id);
}

/* C11: a confirmed AI advisory may only lower risk: STOP, or SET_RATE to a
 * value not above the current basal rate. */
static bool source_allowed(const hl_sm *sm, hl_source src, hl_cmd_kind kind, int32_t value)
{
    switch (src) {
    case HL_SRC_OPERATOR:
    case HL_SRC_DASHBOARD:
        return true;
    case HL_SRC_AI_CONFIRMED:
        return kind == HL_CMD_STOP || (kind == HL_CMD_SET_RATE && value <= sm->basal_ulh);
    }
    return false;
}

hl_result hl_sm_command(hl_sm *sm, const hl_cmd *cmd)
{
    if (cmd == NULL) {
        return result(HL_RES_REJECTED, HL_WHY_BAD_COMMAND, 0, 0);
    }
    if (!source_allowed(sm, cmd->source, cmd->kind, cmd->value)) {
        return result(HL_RES_REJECTED, HL_WHY_SOURCE, cmd->value, 0);
    }
    hl_result r;

    switch (cmd->kind) {
    case HL_CMD_SET_PROFILE: {
        const hl_profile *p = hl_druglib_get(cmd->value);
        if (p == NULL) {
            return result(HL_RES_REJECTED, HL_WHY_BAD_PROFILE, cmd->value, 0);
        }
        return hl_sm_load_profile(sm, p);
    }

    case HL_CMD_START:
        if (sm->state != HL_ST_IDLE) {
            return result(HL_RES_REJECTED, HL_WHY_BAD_STATE, cmd->value, 0);
        }
        if (!sm->have_profile) {
            return result(HL_RES_REJECTED, HL_WHY_NO_PROFILE, cmd->value, 0);
        }
        r = hl_clamp_rate(&sm->profile, cmd->value);
        if (r.kind == HL_RES_REJECTED) {
            return r;
        }
        if (!ready(sm)) {
            return result(HL_RES_REJECTED, HL_WHY_NOT_READY, cmd->value, 0);
        }
        sm->basal_ulh = r.applied;
        cancel_bolus(sm);
        reset_fault_tracking(sm);
        sm->state = HL_ST_RUNNING;
        return r;

    case HL_CMD_SET_RATE:
        if (sm->state != HL_ST_RUNNING) {
            return result(HL_RES_REJECTED, HL_WHY_BAD_STATE, cmd->value, 0);
        }
        r = hl_clamp_rate(&sm->profile, cmd->value);
        if (r.kind != HL_RES_REJECTED) {
            sm->basal_ulh = r.applied;
        }
        return r;

    case HL_CMD_BOLUS:
        if (sm->state != HL_ST_RUNNING) {
            return result(HL_RES_REJECTED, HL_WHY_BAD_STATE, cmd->value, 0);
        }
        if (sm->bolus_active) {
            return result(HL_RES_REJECTED, HL_WHY_BOLUS_ACTIVE, cmd->value, 0);
        }
        if (sm->have_bolus_start &&
            sm->last_tick_ns - sm->last_bolus_start_ns <
                (int64_t)sm->profile.bolus_lockout_s * NS_PER_S) {
            return result(HL_RES_REJECTED, HL_WHY_LOCKOUT, cmd->value, 0); /* C10 */
        }
        r = hl_clamp_bolus(&sm->profile, cmd->value);
        if (r.kind != HL_RES_REJECTED) {
            sm->bolus_active = true;
            sm->bolus_left_nl = (int64_t)r.applied * HL_NL_PER_UL;
            sm->bolus_given_nl = 0;
            sm->bolus_gen++;
            sm->have_bolus_start = true;
            sm->last_bolus_start_ns = sm->last_tick_ns;
        }
        return r;

    case HL_CMD_STOP:
        cancel_bolus(sm);
        sm->basal_ulh = 0;
        reset_fault_tracking(sm);
        sm->state = HL_ST_IDLE;
        return result(HL_RES_ACCEPTED, HL_WHY_NONE, 0, 0);

    case HL_CMD_RESUME: {
        /* From ALARM, or (D2) from DEGRADED_SAFE for a stop-on-fault drug
         * once the sensor has recovered (HL_RECOVER_GOOD good samples). */
        bool held = sm->state == HL_ST_DEGRADED_SAFE && sm->profile.stop_on_fault;
        if ((sm->state != HL_ST_ALARM && !held) || sm->basal_ulh <= 0) {
            return result(HL_RES_REJECTED, HL_WHY_BAD_STATE, 0, 0);
        }
        if (!ready(sm) || (held && sm->good_streak < HL_RECOVER_GOOD)) {
            return result(HL_RES_REJECTED, HL_WHY_NOT_READY, 0, 0);
        }
        reset_fault_tracking(sm);
        sm->state = HL_ST_RUNNING;
        return result(HL_RES_ACCEPTED, HL_WHY_NONE, 0, sm->basal_ulh);
    }
    }
    return result(HL_RES_REJECTED, HL_WHY_BAD_COMMAND, cmd->value, 0);
}
