#ifndef XQC_SMDP_ABR_CACHE_H
#define XQC_SMDP_ABR_CACHE_H

#include "xqc_smdp_state.h"

void xqc_smdp_abr_cache_reset(void);

int xqc_smdp_abr_cache_get(const xqc_smdp_state_t *s,
                           int slot,
                           int vid,
                           int chunk,
                           const double B_slot_bps[XQC_FIXED_K],
                           double B_total_bps,
                           int *out_rep);

void xqc_smdp_abr_cache_put(const xqc_smdp_state_t *s,
                            int slot,
                            int vid,
                            int chunk,
                            const double B_slot_bps[XQC_FIXED_K],
                            double B_total_bps,
                            int rep);

#endif /* XQC_SMDP_ABR_CACHE_H */
