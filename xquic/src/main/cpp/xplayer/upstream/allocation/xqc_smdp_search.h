#ifndef XQC_SMDP_SEARCH_H
#define XQC_SMDP_SEARCH_H

#include "xqc_smdp_opt.h"

xqc_value_t xqc_maximize_action_bb(const xqc_player_ctx_t *player,
                                   xqc_smdp_state_t *s,
                                   const xqc_sw_prefix_cache_t *swc,
                                   double B_total_bps,
                                   int horizon,
                                   int depth,
                                   double lambda,
                                   const double anchor_B[XQC_FIXED_K],
                                   double decision_delay_s,
                                   const xqc_value_t *prefix,
                                   double out_best_B[XQC_FIXED_K],
                                   xqc_bb_ctx_t *bb);

#endif /* XQC_SMDP_SEARCH_H */
