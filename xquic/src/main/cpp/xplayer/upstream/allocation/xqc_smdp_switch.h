#ifndef XQC_SMDP_SWITCH_H
#define XQC_SMDP_SWITCH_H

#include "xqc_smdp_state.h"

struct xqc_step_eval_s;

/* prefix cache (conditional on current wall_ts) */
typedef struct xqc_sw_prefix_cache_s {
    const xqc_switch_model_t *m;
    double ts;
    double Ttotal;
    double Fts;
    double S0;
    double u_cap;
} xqc_sw_prefix_cache_t;

void xqc_sw_cache_reset(xqc_sw_prefix_cache_t *c);

int  xqc_sw_cache_build(xqc_sw_prefix_cache_t *c,
                        const xqc_switch_model_t *m,
                        double ts,
                        double u_need);

void xqc_sw_cache_query(const xqc_sw_prefix_cache_t *c,
                        double u_max,
                        double *out_Psw,
                        double *out_A,
                        double *out_u_bar);

/* probabilities (ONLY via switch_model APIs) */
double xqc_prob_chunk_seen_cached(const xqc_player_ctx_t *player,
                                  const xqc_smdp_state_t *s,
                                  int vid,
                                  int chunk_index,
                                  double dur_s);

double xqc_prob_chunk_used(const xqc_player_ctx_t *player,
                           const xqc_smdp_state_t *s,
                           int vid,
                           int chunk_index,
                           double dur_s);

/* event transitions (delta apply) */
void xqc_smdp_apply_finish_delta(const xqc_player_ctx_t *player,
                                 xqc_smdp_state_t *s,
                                 double dt_wall,
                                 const double B_slot_bps[XQC_FIXED_K],
                                 int finished_slot,
                                 double B_total_bps,
                                 xqc_smdp_delta_t *d);

void xqc_smdp_apply_switch_delta(const xqc_player_ctx_t *player,
                                 xqc_smdp_state_t *s,
                                 double dt_wall,
                                 const double B_slot_bps[XQC_FIXED_K],
                                 double B_total_bps,
                                 xqc_smdp_delta_t *d);

void xqc_smdp_apply_switch_projected_delta(const xqc_player_ctx_t *player,
                                           xqc_smdp_state_t *s,
                                           const xqc_sw_prefix_cache_t *swc,
                                           const struct xqc_step_eval_s *ev,
                                           const double B_slot_bps[XQC_FIXED_K],
                                           double B_total_bps,
                                           xqc_smdp_delta_t *d);

#endif /* XQC_SMDP_SWITCH_H */
