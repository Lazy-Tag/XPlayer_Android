#ifndef XQC_SMDP_OPT_H
#define XQC_SMDP_OPT_H

#include "xqc_smdp_eval.h"
#include "xqc_smdp_memo.h"

#include <math.h>

typedef struct xqc_bb_ctx_s {
    double best_score;
    double lambda;
} xqc_bb_ctx_t;

static inline double
xqc_smdp_layer_discount(int depth)
{
#if XQC_SMDP_ENABLE_LAYER_DISCOUNT
    if (depth < 0) depth = 0;
    return exp(-(double)depth);
#else
    (void)depth;
    return 1.0;
#endif
}

/* core recursion (given per-slot bandwidth action) */
xqc_value_t xqc_smdp_value_given_action_bb(const xqc_player_ctx_t *player,
                                           xqc_smdp_state_t *s,
                                           const xqc_sw_prefix_cache_t *swc,
                                           double B_total_bps,
                                           int horizon,
                                           int depth,
                                           double lambda,
                                           const double B_slot_bps[XQC_FIXED_K],
                                           double decision_delay_s,
                                           const xqc_value_t *prefix,
                                           xqc_bb_ctx_t *bb);

double xqc_smdp_terminal_continuation_q(const xqc_player_ctx_t *player,
                                        const xqc_smdp_state_t *s,
                                        double B_total_bps,
                                        const double B_slot_bps[XQC_FIXED_K],
                                        const xqc_step_eval_t *ev);

/* optimize over per-slot bandwidth action */
xqc_value_t xqc_smdp_opt_value_bb(const xqc_player_ctx_t *player,
                                  xqc_smdp_state_t *s,
                                  double B_total_bps,
                                  int horizon,
                                  double decision_delay_s,
                                  double out_best_B[XQC_FIXED_K],
                                  xqc_bb_ctx_t *bb);

#endif /* XQC_SMDP_OPT_H */
