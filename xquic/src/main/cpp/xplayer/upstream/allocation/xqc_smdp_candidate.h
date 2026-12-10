#ifndef XQC_SMDP_CANDIDATE_H
#define XQC_SMDP_CANDIDATE_H

#include "xqc_smdp_state.h"

typedef void (*xqc_smdp_candidate_cb)(void *user_data,
                                      const double action[XQC_FIXED_K]);

int xqc_smdp_generate_candidates(const xqc_smdp_state_t *s,
                                 double B_total_bps,
                                 const double anchor_B[XQC_FIXED_K],
                                 xqc_smdp_candidate_cb cb,
                                 void *user_data);

#endif /* XQC_SMDP_CANDIDATE_H */
