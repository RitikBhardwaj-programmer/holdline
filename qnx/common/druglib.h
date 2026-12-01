/* Synthetic drug library, held on QNX (FR4). Not real drugs or limits. */
#ifndef HOLDLINE_DRUGLIB_H
#define HOLDLINE_DRUGLIB_H

#include "proto.h"

/* NULL when the id is unknown. */
const hl_profile *hl_druglib_get(int32_t id);
int hl_druglib_count(void);
const hl_profile *hl_druglib_at(int index);

#endif
