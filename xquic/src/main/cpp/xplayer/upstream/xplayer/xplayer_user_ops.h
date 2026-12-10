#ifndef XPLAYER_USER_OPS_H
#define XPLAYER_USER_OPS_H

#include <stddef.h>
#include <stdint.h>

typedef enum xqc_user_op_type_s {
    XQC_USER_OP_NONE = 0,
    XQC_USER_OP_PAUSE,
    XQC_USER_OP_SWIPE_BACK,
    XQC_USER_OP_SEEK_FORWARD,
    XQC_USER_OP_SPEED_UP,
} xqc_user_op_type_t;

typedef struct xqc_user_op_plan_s {
    xqc_user_op_type_t type;
    double trigger_s;
    double amount_s;
    int executed;
} xqc_user_op_plan_t;

void xqc_user_ops_build_plan(xqc_user_op_plan_t *plans,
                             size_t plan_count,
                             uint64_t seed,
                             double event_probability,
                             double amount_s,
                             const double *switch_times_s);

const char *xqc_user_op_name(xqc_user_op_type_t type);

uint64_t xqc_user_ops_plan_signature(const xqc_user_op_plan_t *plans,
                                     size_t plan_count);

#endif /* XPLAYER_USER_OPS_H */
