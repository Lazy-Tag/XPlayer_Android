#ifndef XQC_SMDP_EVAL_H
#define XQC_SMDP_EVAL_H

#include "xqc_smdp_switch.h"
#include "xqc_smdp_abr.h"

typedef struct xqc_step_eval_s {
    double t_finish;
    int    fin_slot;

    double Psw;
    double A;
    double u_bar;
    double sw_E_u;
    double sw_E_play;
    double sw_E_stall;

    double E_U;
    double E_stall;
    double E_ttff;
    double E_rebuf;

    double E_total_bits;
    double E_waste_bits;
    double waste_rate;

    double E_qoe;
} xqc_step_eval_t;

int  xqc_is_new_task_in_slot(const xqc_inflight_t *before, const xqc_inflight_t *after);

double xqc_qoe_admission_switch_loss_from_before(const xqc_player_ctx_t *player,
                                                 const xqc_smdp_state_t *s_after,
                                                 const xqc_inflight_t before_a[XQC_FIXED_K]);

void xqc_eval_one_step_strict_cached(const xqc_player_ctx_t *player,
                                     const xqc_smdp_state_t *s,
                                     const xqc_sw_prefix_cache_t *swc,
                                     double B_total_bps,
                                     const double B_slot_bps[XQC_FIXED_K],
                                     xqc_step_eval_t *out);

#endif /* XQC_SMDP_EVAL_H */
