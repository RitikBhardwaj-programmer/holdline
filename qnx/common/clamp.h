/* Drug-limit clamp, rt-design.md section 8 (rules C1-C6). */
#ifndef HOLDLINE_CLAMP_H
#define HOLDLINE_CLAMP_H

#include "proto.h"

bool hl_profile_valid(const hl_profile *p);
hl_result hl_clamp_rate(const hl_profile *p, int32_t rate_ulh);
hl_result hl_clamp_bolus(const hl_profile *p, int32_t bolus_ul);

#endif
