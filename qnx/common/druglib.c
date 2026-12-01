#include "druglib.h"

#include <stddef.h>

/* Synthetic profiles for the demo. Names are invented on purpose. */
static const hl_profile k_lib[] = {
    /* id name        min     max     bolus   maxbol lockout stop */
    { 1, "SYN-A basal",  1000, 100000, 500000,  5000,  60, false },
    { 2, "SYN-B potent",  500,  20000, 100000,  1000, 300, true  },
    { 3, "SYN-C fluid",  10000, 250000, 999000, 20000, 600, false },
};

#define LIB_COUNT ((int)(sizeof(k_lib) / sizeof(k_lib[0])))

const hl_profile *hl_druglib_get(int32_t id)
{
    for (int i = 0; i < LIB_COUNT; i++) {
        if (k_lib[i].id == id) {
            return &k_lib[i];
        }
    }
    return NULL;
}

int hl_druglib_count(void)
{
    return LIB_COUNT;
}

const hl_profile *hl_druglib_at(int index)
{
    return (index >= 0 && index < LIB_COUNT) ? &k_lib[index] : NULL;
}
