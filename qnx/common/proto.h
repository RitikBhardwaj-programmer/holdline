/* HoldLine shared types. Pure C17: no QNX headers here, so the host can
 * build and test it. Pulse and message codes that need <sys/neutrino.h>
 * live in a QNX-only header (Stage 3). Design: docs/rt-design.md. */
#ifndef HOLDLINE_PROTO_H
#define HOLDLINE_PROTO_H

#include <stdbool.h>
#include <stdint.h>

/* Units (rt-design.md section 6): rate uL/h, bolus uL, volume nL,
 * time ns (CLOCK_MONOTONIC), pressure Pa. */
#define HL_ABS_MAX_RATE_ULH 999000   /* 999 mL/h */
#define HL_ABS_MAX_BOLUS_UL 50000    /* 50 mL */
#define HL_NS_PER_HOUR 3600000000000LL
#define HL_NL_PER_UL 1000LL

#define HL_PROFILE_NAME_LEN 24

/* A drug profile. Profiles live in the drug library on QNX (druglib.c);
 * the dashboard only picks one by id (FR4: limits are not set by the UI). */
typedef struct {
    int32_t id;
    char name[HL_PROFILE_NAME_LEN];
    int32_t min_rate_ulh;
    int32_t max_rate_ulh;
    int32_t bolus_rate_ulh;
    int32_t max_bolus_ul;
    int32_t bolus_lockout_s; /* minimum time between bolus starts */
    bool stop_on_fault;      /* DEGRADED_SAFE outputs 0 instead of holding basal */
} hl_profile;

typedef enum {
    HL_CMD_SET_PROFILE = 1,  /* value = drug library id */
    HL_CMD_START,            /* value = rate uL/h */
    HL_CMD_SET_RATE,         /* value = rate uL/h */
    HL_CMD_BOLUS,            /* value = bolus uL */
    HL_CMD_STOP,
    HL_CMD_RESUME
} hl_cmd_kind;

/* Every source passes the same clamp. AI_CONFIRMED (an advisory the
 * operator confirmed) may only STOP or SET_RATE (rt-design.md section 8). */
typedef enum {
    HL_SRC_OPERATOR = 1,
    HL_SRC_DASHBOARD,
    HL_SRC_AI_CONFIRMED
} hl_source;

typedef struct {
    hl_cmd_kind kind;
    hl_source source;
    int32_t value;
} hl_cmd;

typedef enum {
    HL_RES_ACCEPTED = 1,
    HL_RES_CLAMPED,
    HL_RES_REJECTED
} hl_result_kind;

typedef enum {
    HL_WHY_NONE = 0,
    HL_WHY_NONPOSITIVE,   /* C1, C5 */
    HL_WHY_BELOW_MIN,     /* C2 */
    HL_WHY_ABOVE_MAX,     /* C4, C6 (clamped) */
    HL_WHY_BOLUS_ACTIVE,  /* C7 */
    HL_WHY_BAD_STATE,     /* C8 */
    HL_WHY_NO_PROFILE,    /* C9 */
    HL_WHY_BAD_PROFILE,   /* unknown library id */
    HL_WHY_NOT_READY,     /* sensor, pump or pressure not good */
    HL_WHY_BAD_COMMAND,
    HL_WHY_LOCKOUT,       /* C10 */
    HL_WHY_SOURCE         /* C11 */
} hl_reason;

typedef struct {
    hl_result_kind kind;
    hl_reason why;
    int32_t requested;
    int32_t applied; /* 0 when rejected */
} hl_result;

#endif
