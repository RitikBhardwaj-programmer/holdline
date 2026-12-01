#include "clamp.h"

#include <stddef.h>

bool hl_profile_valid(const hl_profile *p)
{
    if (p == NULL) {
        return false;
    }
    if (p->min_rate_ulh <= 0 || p->min_rate_ulh > p->max_rate_ulh) {
        return false;
    }
    if (p->max_rate_ulh > HL_ABS_MAX_RATE_ULH) {
        return false;
    }
    if (p->bolus_rate_ulh <= p->max_rate_ulh || p->bolus_rate_ulh > HL_ABS_MAX_RATE_ULH) {
        return false;
    }
    if (p->max_bolus_ul <= 0 || p->max_bolus_ul > HL_ABS_MAX_BOLUS_UL) {
        return false;
    }
    if (p->bolus_lockout_s < 0) {
        return false;
    }
    return true;
}

static hl_result result(hl_result_kind kind, hl_reason why, int32_t requested, int32_t applied)
{
    hl_result r = { kind, why, requested, applied };
    return r;
}

hl_result hl_clamp_rate(const hl_profile *p, int32_t rate_ulh)
{
    if (!hl_profile_valid(p)) {
        return result(HL_RES_REJECTED, HL_WHY_NO_PROFILE, rate_ulh, 0);
    }
    if (rate_ulh <= 0) {                                   /* C1 */
        return result(HL_RES_REJECTED, HL_WHY_NONPOSITIVE, rate_ulh, 0);
    }
    if (rate_ulh < p->min_rate_ulh) {                      /* C2 */
        return result(HL_RES_REJECTED, HL_WHY_BELOW_MIN, rate_ulh, 0);
    }
    if (rate_ulh > p->max_rate_ulh) {                      /* C4 */
        return result(HL_RES_CLAMPED, HL_WHY_ABOVE_MAX, rate_ulh, p->max_rate_ulh);
    }
    return result(HL_RES_ACCEPTED, HL_WHY_NONE, rate_ulh, rate_ulh); /* C3 */
}

hl_result hl_clamp_bolus(const hl_profile *p, int32_t bolus_ul)
{
    if (!hl_profile_valid(p)) {
        return result(HL_RES_REJECTED, HL_WHY_NO_PROFILE, bolus_ul, 0);
    }
    if (bolus_ul <= 0) {                                   /* C5 */
        return result(HL_RES_REJECTED, HL_WHY_NONPOSITIVE, bolus_ul, 0);
    }
    if (bolus_ul > p->max_bolus_ul) {                      /* C6 */
        return result(HL_RES_CLAMPED, HL_WHY_ABOVE_MAX, bolus_ul, p->max_bolus_ul);
    }
    return result(HL_RES_ACCEPTED, HL_WHY_NONE, bolus_ul, bolus_ul);
}
