#include "xqc_smdp_opt.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_abr_util.h"
#include "xqc_smdp_search.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static xqc_value_t
xqc_smdp_opt_value_rec(const xqc_player_ctx_t *player,
                       xqc_smdp_state_t *s,
                       double B_total_bps,
                       int horizon,
                       int depth,
                       double lambda,
                       const double anchor_B[XQC_FIXED_K],
                       double decision_delay_s,
                       const xqc_value_t *prefix,
                       double out_best_B[XQC_FIXED_K],
                       xqc_bb_ctx_t *bb);

#if XQC_SMDP_LOG_FULL_IO
static void
xqc_smdp_log_full_io_state(const char *phase,
                           const xqc_smdp_state_t *s,
                           double B_total_bps,
                           int horizon,
                           double decision_delay_s)
{
    if (!s) return;

    int k = xqc_smdp_clamp_k(s->k);
    LOGI("SMDP_IO",
         "%s B=%.9fMbps horizon=%d delay=%.9fs k=%d curr=%d",
         phase ? phase : "INPUT",
         B_total_bps * XQC_BPS_TO_Mbps, horizon, decision_delay_s,
         k, s->curr_vidx);

    int v_start = s->curr_vidx;
    if (v_start < 0) v_start = 0;
    int v_end = v_start + k + 1;
    if (v_end > VIDEO_SIZE) v_end = VIDEO_SIZE;
    for (int v = v_start; v < v_end; ++v) {
        LOGI("SMDP_IO",
             "VIDEO idx=%d wall=%.9fs played=%.9fs buffer=%.9fs "
             "last_rep=%d next_chunk=%d",
             v, s->wall_ts[v], s->played_ts[v], s->buffer_s[v],
             s->last_rep_index[v], s->layout_next_chunk[v]);
    }

    for (int i = 0; i < k; ++i) {
        const xqc_inflight_t *a = &s->a[i];
        LOGI("SMDP_IO",
             "SLOT idx=%d valid=%d video=%d chunk=%d rep=%d "
             "dur=%.9fs total=%.9fMbit remain=%.9fMbit "
             "buffered_media=%.9fs frame_dur=%.9fs "
             "first_bits=%.9fMbit first_dur=%.9fs "
             "first_ready=%.9f first_pending=%.9fMbit "
             "bitrate=%.9fMbps",
             i, a->valid, a->video_index, a->chunk_index, a->rep_index,
             a->duration_s, a->total_bits / 1e6, a->remain_bits / 1e6,
             a->buffered_media_s, a->frame_duration_s,
             a->first_frame_bits / 1e6, a->first_frame_duration_s,
             a->first_frame_ready_prob,
             a->first_frame_pending_bits / 1e6, a->bitrate_mbps);
    }
}

static void
xqc_smdp_log_full_io_output(const xqc_smdp_state_t *s,
                            double B_total_bps,
                            const double bestB[XQC_FIXED_K],
                            xqc_value_t v,
                            const xqc_bb_ctx_t *bb)
{
    if (!s || !bestB) return;

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        const xqc_inflight_t *a = &s->a[i];
        double ratio = 0.0;
        if (B_total_bps > XQC_EPS) {
            ratio = bestB[i] / B_total_bps;
        }
        LOGI("SMDP_IO",
             "ACTION slot=%d valid=%d video=%d chunk=%d "
             "bw=%.9fMbps ratio=%.9f",
             i, a->valid, a->video_index, a->chunk_index,
             bestB[i] * XQC_BPS_TO_Mbps, ratio);
    }

    LOGI("SMDP_IO",
         "VALUE Q=%.9f D=%.9fMbit W=%.9fMbit T=%.9fs U=%.9f "
         "score=%.9f objective=%.9f bb=%.9f lambda=%.9f",
         v.Q, v.D / 1e6, v.W / 1e6, v.T, v.U,
         v.score, v.objective,
         bb ? bb->best_score : 0.0,
         bb ? bb->lambda : 0.0);
}
#endif

static inline xqc_value_t
xqc_smdp_value_make_for_state(const xqc_player_ctx_t *player,
                              const xqc_smdp_state_t *s,
                              double Q,
                              double D,
                              double W,
                              double T,
                              double lambda)
{
    (void)player;
    (void)s;
    return xqc_value_make_with_lambda(Q, D, W, T, lambda);
}

static double
xqc_smdp_step_elapsed_s(const xqc_step_eval_t *ev)
{
    if (!ev) return 0.0;
    if (ev->E_U > XQC_EPS && isfinite(ev->E_U)) return ev->E_U;
    if (ev->t_finish > XQC_EPS && isfinite(ev->t_finish)
        && ev->t_finish < DBL_MAX / 4.0)
    {
        return ev->t_finish;
    }
    return 0.0;
}

static inline double
xqc_state_tfin_upper_bound(const xqc_smdp_state_t *s, double B_total_bps)
{
    if (B_total_bps <= XQC_EPS) return 0.0;
    double sum = 0.0;
    int cnt = 0;
    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (s->a[i].valid) {
            sum += s->a[i].remain_bits;
            cnt++;
        }
    }
    if (cnt == 0) return 0.0;
    return sum / B_total_bps;
}

static int
xqc_smdp_find_current_video_slot(const xqc_smdp_state_t *s)
{
    if (!s) return -1;

    int cv = s->curr_vidx;
    if (cv < 0 || cv >= VIDEO_SIZE) return -1;

    int best = -1;
    int best_chunk = INT_MAX;
    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        const xqc_inflight_t *a = &s->a[i];
        if (!a->valid || a->video_index != cv) continue;
        if (best < 0 || a->chunk_index < best_chunk) {
            best = i;
            best_chunk = a->chunk_index;
        }
    }

    return best;
}

static double
xqc_smdp_effective_slot_bandwidth(const xqc_smdp_state_t *s,
                                  double B_total_bps,
                                  const double B_slot_bps[XQC_FIXED_K],
                                  int slot)
{
    if (!s || slot < 0 || slot >= XQC_FIXED_K || B_total_bps <= XQC_EPS) {
        return 0.0;
    }

    int k = xqc_smdp_clamp_k(s->k);
    if (slot >= k || !s->a[slot].valid) return 0.0;

    int valid_cnt = 0;
    double sum_b = 0.0;
    double raw_slot = 0.0;
    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        valid_cnt++;

        double bi = B_slot_bps ? B_slot_bps[i] : 0.0;
        if (!isfinite(bi) || bi < 0.0) bi = 0.0;
        if (i == slot) raw_slot = bi;
        sum_b += bi;
    }

    if (valid_cnt <= 0) return 0.0;
    if (sum_b <= XQC_EPS) {
        return B_total_bps / (double)valid_cnt;
    }

    return raw_slot * B_total_bps / sum_b;
}

#if XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS
static double
xqc_smdp_delay_done_bits(const xqc_inflight_t *a)
{
    if (!a || !(a->total_bits > 0.0)) return 0.0;
    double done = a->total_bits - a->remain_bits;
    if (!isfinite(done) || done < 0.0) done = 0.0;
    if (done > a->total_bits) done = a->total_bits;
    return done;
}

static void
xqc_smdp_delay_advance_slot(xqc_smdp_state_t *s,
                            int slot,
                            double dt_wall,
                            double bi,
                            int current_vid,
                            double current_buffer_before)
{
    if (!s || slot < 0 || slot >= XQC_FIXED_K) return;

    xqc_inflight_t *a = &s->a[slot];
    if (!a->valid) return;

    double progress_bits = bi * dt_wall;
    if (!isfinite(progress_bits) || progress_bits < 0.0) progress_bits = 0.0;

    double done_before = xqc_smdp_delay_done_bits(a);
    double done_after = done_before + progress_bits;
    if (done_after > a->total_bits) done_after = a->total_bits;

    double visible_before = a->buffered_media_s;
    if (!isfinite(visible_before) || visible_before < 0.0) {
        visible_before = xqc_abr_chunk_visible_duration_s(
            done_before, a->total_bits, a->duration_s);
    }
    double visible_after = xqc_abr_chunk_visible_duration_s(
        done_after, a->total_bits, a->duration_s);
    if (visible_after < visible_before) visible_after = visible_before;
    if (visible_after > a->duration_s) visible_after = a->duration_s;

    if (visible_after > visible_before + XQC_EPS) {
        int vid = a->video_index;
        double add_dur = visible_after - visible_before;
        if (vid == current_vid) {
            double base_after = xqc_pos(current_buffer_before - dt_wall);
            double stream_after = xqc_pos(current_buffer_before + add_dur
                                         - dt_wall);
            add_dur = stream_after - base_after;
            if (add_dur < 0.0) add_dur = 0.0;
        }
        if (vid >= 0 && vid < VIDEO_SIZE && add_dur > 0.0) {
            s->buffer_s[vid] += add_dur;
        }
        a->buffered_media_s = visible_after;
    }

    xqc_smdp_advance_first_frame(a, progress_bits);

    a->remain_bits = xqc_pos(a->total_bits - done_after);
}

static void
xqc_smdp_advance_before_decision(xqc_smdp_state_t *s,
                                 double dt_wall,
                                 const double B_slot_bps[XQC_FIXED_K])
{
    if (!s || !B_slot_bps || !(dt_wall > 0.0) || !isfinite(dt_wall)) return;

    int cv = s->curr_vidx;
    double cv_buffer_before = 0.0;
    if (cv >= 0 && cv < VIDEO_SIZE) {
        s->wall_ts[cv] += dt_wall;

        double b = s->buffer_s[cv];
        cv_buffer_before = b;
        double adv_play = dt_wall < b ? dt_wall : b;
        if (adv_play < 0.0) adv_play = 0.0;

        s->played_ts[cv] += adv_play;
        s->buffer_s[cv] = xqc_pos(b - dt_wall);
    }

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;

        double bi = B_slot_bps[i];
        if (!isfinite(bi) || bi < 0.0) bi = 0.0;

        double old_remain = s->a[i].remain_bits;
        if (!(old_remain > 0.0)) {
            s->a[i].remain_bits = 1.0;
            continue;
        }

        xqc_smdp_delay_advance_slot(s, i, dt_wall, bi, cv,
                                    cv_buffer_before);
        double next_remain = s->a[i].remain_bits;
        if (bi > XQC_EPS && next_remain <= XQC_EPS) {
            next_remain = 1.0;
        }
        s->a[i].remain_bits = next_remain;
    }
}
#endif

double
xqc_smdp_terminal_continuation_q(const xqc_player_ctx_t *player,
                                 const xqc_smdp_state_t *s,
                                 double B_total_bps,
                                 const double B_slot_bps[XQC_FIXED_K],
                                 const xqc_step_eval_t *ev)
{
    if (!player || !s || B_total_bps <= XQC_EPS) return 0.0;

    int slot = xqc_smdp_find_current_video_slot(s);
    if (slot < 0) return 0.0;

    const xqc_inflight_t *a = &s->a[slot];
    if (!a->valid || !(a->remain_bits > XQC_EPS)) return 0.0;

    double t = 0.0;
    double stay_prob = 1.0;
    int fin_slot = -1;
    if (ev && isfinite(ev->t_finish) && ev->t_finish > 0.0
        && ev->t_finish < DBL_MAX / 4.0)
    {
        t = ev->t_finish;
        stay_prob = clamp(1.0 - ev->Psw, 0.0, 1.0);
        fin_slot = ev->fin_slot;
    }

    if (stay_prob <= XQC_EPS) return 0.0;

    double bi = xqc_smdp_effective_slot_bandwidth(s, B_total_bps,
                                                  B_slot_bps, slot);
    double remain_after = a->remain_bits - bi * t;
    remain_after = xqc_pos(remain_after);

    int cv = s->curr_vidx;
    double buffer_after = (cv >= 0 && cv < VIDEO_SIZE) ? s->buffer_s[cv] : 0.0;
    if (buffer_after < 0.0) buffer_after = 0.0;

    double done_before = a->total_bits - a->remain_bits;
    if (!isfinite(done_before) || done_before < 0.0) done_before = 0.0;
    if (done_before > a->total_bits) done_before = a->total_bits;
    double done_after = done_before + bi * t;
    if (done_after > a->total_bits) done_after = a->total_bits;

    double visible_before = xqc_abr_chunk_visible_duration_s(
        done_before, a->total_bits, a->duration_s);
    double visible_after = xqc_abr_chunk_visible_duration_s(
        done_after, a->total_bits, a->duration_s);
    if (visible_after < visible_before) visible_after = visible_before;
    double media_add = visible_after - visible_before;
    if (!isfinite(media_add) || media_add < 0.0) media_add = 0.0;

    buffer_after = xqc_pos(buffer_after + media_add - t);

    if (fin_slot == slot && remain_after <= XQC_EPS) {
        remain_after = 0.0;
    }

    if (!(remain_after > XQC_EPS)) return 0.0;

    /* Terminal continuation should inherit the current action's service rate
     * for the current video.  Using total bandwidth here is too optimistic:
     * an action can assign 0 to the current slot, finish future chunks first,
     * and then pretend the current chunk can later drain with full capacity. */
    double tail_bw = bi;
    if (!isfinite(tail_bw) || tail_bw <= XQC_EPS) {
        tail_bw = MIN_BW_Mbps * XQC_Mbps_TO_BPS;
    }

    double tail_time = remain_after / tail_bw;
    double tail_done_after = a->total_bits;
    double tail_visible_after = xqc_abr_chunk_visible_duration_s(
        tail_done_after, a->total_bits, a->duration_s);
    double tail_media_add = tail_visible_after - visible_after;
    if (!isfinite(tail_media_add) || tail_media_add < 0.0) {
        tail_media_add = 0.0;
    }

    double tail_rebuf = tail_time - buffer_after - tail_media_add;
    if (!isfinite(tail_rebuf) || tail_rebuf <= 0.0) return 0.0;

    double startup_factor = 1.0;
    if (cv >= 0 && cv < VIDEO_SIZE
        && s->played_ts[cv] <= 1e-9
        && buffer_after <= 1e-9)
    {
        startup_factor = 2.0;
    }

    double rebuf_penalty = xqc_abr_video_max_bitrate_mbps(
        player, cv, xqc_abr_ladder_max_mbps(player));
    return -stay_prob * rebuf_penalty
           * startup_factor * tail_rebuf;
}

xqc_value_t
xqc_smdp_value_given_action_bb(const xqc_player_ctx_t *player,
                               xqc_smdp_state_t *s,
                               const xqc_sw_prefix_cache_t *swc,
                               double B_total_bps,
                               int horizon,
                               int depth,
                               double lambda,
                               const double B_slot_bps[XQC_FIXED_K],
                               double decision_delay_s,
                               const xqc_value_t *prefix,
                               xqc_bb_ctx_t *bb)
{
    xqc_step_eval_t ev;
    xqc_eval_one_step_strict_cached(player, s, swc, B_total_bps, B_slot_bps, &ev);

    double layer_disc = xqc_smdp_layer_discount(depth);
    double child_disc = xqc_smdp_layer_discount(depth + 1);
    double step_t = xqc_smdp_step_elapsed_s(&ev);

    xqc_value_t zero_prefix = xqc_value_zero(lambda);
    if (!prefix) prefix = &zero_prefix;

    double step_Q = layer_disc * ev.E_qoe;
    double step_D = layer_disc * ev.E_total_bits;
    double step_W = layer_disc * ev.E_waste_bits;
    xqc_value_t base = xqc_value_add_stats(prefix, step_Q, step_D, step_W,
                                           step_t, lambda);

    if (horizon <= 1) {
        double terminal_q = 0.0;
#if XQC_SMDP_ENABLE_TERMINAL_CONTINUATION
        terminal_q = xqc_smdp_terminal_continuation_q(
            player, s, B_total_bps, B_slot_bps, &ev);
#endif

        xqc_value_t leaf = xqc_value_add_stats(&base, child_disc * terminal_q,
                                               0.0, 0.0, 0.0, lambda);
        if (bb && leaf.objective > bb->best_score) {
            bb->best_score = leaf.objective;
        }
        return leaf;
    }

    if (!isfinite(ev.t_finish) || ev.t_finish == DBL_MAX || !(ev.t_finish > 0.0)) {
        if (bb && base.objective > bb->best_score) {
            bb->best_score = base.objective;
        }
        return base;
    }

    double w_fin = clamp(1.0 - ev.Psw, 0.0, 1.0);
    double w_sw  = clamp(ev.Psw, 0.0, 1.0);

    xqc_value_t v_fin = base;
    xqc_value_t v_sw  = base;

    double addQ_fin = 0.0, addQ_sw = 0.0;
#if XQC_SMDP_ENABLE_LAYER_DISCOUNT
    xqc_bb_ctx_t *child_bb = NULL;
#else
    xqc_bb_ctx_t *child_bb = bb;
#endif

    if (w_fin > XQC_SMDP_BRANCH_PROB_EPS) {
        xqc_smdp_delta_t d;
        xqc_smdp_apply_finish_delta(player, s, ev.t_finish, B_slot_bps,
                                    ev.fin_slot, B_total_bps, &d);

        addQ_fin = xqc_qoe_admission_switch_loss_from_before(player, s, d.old_a);

        xqc_value_t fin_prefix = xqc_value_add_stats(
            &base, child_disc * addQ_fin, 0.0, 0.0, 0.0, lambda);

        v_fin = xqc_smdp_opt_value_rec(player, s, B_total_bps, horizon - 1,
                                       depth + 1, lambda, B_slot_bps,
                                       decision_delay_s, &fin_prefix, NULL,
                                       child_bb);

        xqc_smdp_undo_delta(s, &d);
    }

    if (w_sw > XQC_SMDP_BRANCH_PROB_EPS && ev.u_bar > 1e-9) {
        xqc_smdp_delta_t d;
#if XQC_SMDP_ENABLE_SWITCH_STATE_PROJECTION
        xqc_smdp_apply_switch_projected_delta(player, s, swc, &ev,
                                              B_slot_bps, B_total_bps, &d);
#else
        xqc_smdp_apply_switch_delta(player, s, ev.u_bar, B_slot_bps,
                                    B_total_bps, &d);
#endif

        addQ_sw = xqc_qoe_admission_switch_loss_from_before(player, s, d.old_a);

        xqc_value_t sw_prefix = xqc_value_add_stats(
            &base, child_disc * addQ_sw, 0.0, 0.0, 0.0, lambda);

        v_sw = xqc_smdp_opt_value_rec(player, s, B_total_bps, horizon - 1,
                                      depth + 1, lambda, B_slot_bps,
                                      decision_delay_s, &sw_prefix, NULL,
                                      child_bb);

        xqc_smdp_undo_delta(s, &d);
    }

    double Q = w_fin * v_fin.Q + w_sw * v_sw.Q;
    double D = w_fin * v_fin.D + w_sw * v_sw.D;
    double W = w_fin * v_fin.W + w_sw * v_sw.W;
    double T = w_fin * v_fin.T + w_sw * v_sw.T;

    xqc_value_t tot = xqc_value_make_with_lambda(Q, D, W, T, lambda);
    if (bb && tot.objective > bb->best_score) bb->best_score = tot.objective;
    return tot;
}

static xqc_value_t
xqc_smdp_opt_value_rec(const xqc_player_ctx_t *player,
                       xqc_smdp_state_t *s,
                       double B_total_bps,
                       int horizon,
                       int depth,
                       double lambda,
                       const double anchor_B[XQC_FIXED_K],
                       double decision_delay_s,
                       const xqc_value_t *prefix,
                       double out_best_B[XQC_FIXED_K],
                       xqc_bb_ctx_t *bb)
{
    xqc_smdp_state_t delayed_s;
    xqc_smdp_state_t *node = s;
    int use_memo = 1;
    if (prefix
        && (fabs(prefix->Q) > XQC_EPS || fabs(prefix->D) > XQC_EPS
            || fabs(prefix->W) > XQC_EPS || fabs(prefix->T) > XQC_EPS))
    {
        use_memo = 0;
    }
#if XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS
    if (depth > 0 && anchor_B
        && decision_delay_s > 0.0 && isfinite(decision_delay_s))
    {
        delayed_s = *s;
        xqc_smdp_advance_before_decision(&delayed_s, decision_delay_s,
                                         anchor_B);
        node = &delayed_s;
    }
#else
    (void)decision_delay_s;
#endif

#if XQC_SMDP_ENABLE_MEMO
    xqc_value_t mv;
    double mb[XQC_FIXED_K] = {0};
    if (use_memo
        && xqc_memo_get(node, horizon, depth, B_total_bps, lambda, anchor_B,
                     &mv, mb))
    {
        if (out_best_B) memcpy(out_best_B, mb, sizeof(double) * XQC_FIXED_K);
        if (bb && mv.objective > bb->best_score) {
            bb->best_score = mv.objective;
        }
        return mv;
    }
#endif

    xqc_sw_prefix_cache_t swc;
    const xqc_switch_model_t *m = xqc_get_switch_model(player, node->curr_vidx);

    double ts = 0.0;
    if (node->curr_vidx >= 0 && node->curr_vidx < VIDEO_SIZE) {
        ts = node->wall_ts[node->curr_vidx];
    }

    double u_need = xqc_state_tfin_upper_bound(node, B_total_bps);
    if (u_need <= 0.0) u_need = 1.0;

    if (xqc_sw_cache_build(&swc, m, ts, u_need) != 0) {
        xqc_sw_cache_reset(&swc);
    }

    double bestB[XQC_FIXED_K] = {0};
    xqc_value_t v = xqc_maximize_action_bb(player, node, &swc, B_total_bps,
                                           horizon, depth, lambda,
                                           anchor_B, decision_delay_s,
                                           prefix, bestB, bb);

#if XQC_SMDP_ENABLE_MEMO
    if (use_memo) {
        xqc_memo_put(node, horizon, depth, B_total_bps, lambda, anchor_B, v,
                     bestB);
    }
#endif

    if (out_best_B) memcpy(out_best_B, bestB, sizeof(double) * XQC_FIXED_K);
    return v;
}

xqc_value_t
xqc_smdp_opt_value_bb(const xqc_player_ctx_t *player,
                      xqc_smdp_state_t *s,
                      double B_total_bps,
                      int horizon,
                      double decision_delay_s,
                      double out_best_B[XQC_FIXED_K],
                      xqc_bb_ctx_t *bb)
{
#if XQC_SMDP_LOG_FULL_IO
    xqc_smdp_log_full_io_state("INPUT", s, B_total_bps, horizon,
                               decision_delay_s);
#endif

    double lambda = 0.0;
    double bestB[XQC_FIXED_K] = {0.0};
    xqc_bb_ctx_t iter_bb = {
        .best_score = -DBL_MAX,
        .lambda = lambda,
    };

    xqc_value_t best = xqc_smdp_opt_value_rec(
        player, s, B_total_bps, horizon, 0, lambda, NULL,
        decision_delay_s, NULL, bestB, &iter_bb);
    double best_objective = iter_bb.best_score;

    if (out_best_B) {
        memcpy(out_best_B, bestB, sizeof(double) * XQC_FIXED_K);
    }
    if (bb) {
        bb->lambda = lambda;
        bb->best_score = best_objective;
    }

#if XQC_SMDP_LOG_FULL_IO
    xqc_bb_ctx_t log_bb = {
        .best_score = best_objective,
        .lambda = lambda,
    };
    xqc_smdp_log_full_io_output(s, B_total_bps, bestB, best, &log_bb);
#endif

    return best;
}
