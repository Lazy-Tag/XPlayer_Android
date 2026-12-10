#include "xqc_smdp_search.h"
#include "xqc_smdp_candidate.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct xqc_topk_candidate_s {
    double action[XQC_FIXED_K];
    xqc_value_t one_step;
    xqc_step_eval_t ev;
    int used;
} xqc_topk_candidate_t;

typedef struct xqc_action_search_ctx_s {
    const xqc_player_ctx_t *player;
    xqc_smdp_state_t *s;
    const xqc_sw_prefix_cache_t *swc;
    double B_total_bps;
    int horizon;
    int depth;
    double lambda;
    double decision_delay_s;
    const xqc_value_t *prefix;
    xqc_bb_ctx_t *bb;

    int64_t seen[2048][XQC_FIXED_K];
    int nseen;

    xqc_value_t bestV;
    double bestB[XQC_FIXED_K];
    int evaluated;
    int found_valid;
} xqc_action_search_ctx_t;

typedef struct xqc_topk_prefilter_ctx_s {
    const xqc_player_ctx_t *player;
    const xqc_smdp_state_t *s;
    const xqc_sw_prefix_cache_t *swc;
    double B_total_bps;
    int depth;
    double lambda;
    const xqc_value_t *prefix;

    int64_t seen[2048][XQC_FIXED_K];
    int nseen;

    xqc_topk_candidate_t top[XQC_SMDP_TOPK_CANDIDATES];
    int top_cap;
    int top_n;
    int generated;
    int evaluated;
} xqc_topk_prefilter_ctx_t;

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

static int
xqc_value_is_search_candidate_valid(xqc_value_t v)
{
    if (!isfinite(v.score) || !isfinite(v.objective)
        || !isfinite(v.Q) || !isfinite(v.D) || !isfinite(v.W)
        || !isfinite(v.T) || !isfinite(v.U) || v.T < 0.0)
    {
        return 0;
    }

    return v.score > -DBL_MAX / 4.0 && v.Q > -DBL_MAX / 4.0;
}

static int
xqc_step_eval_has_valid_finish(const xqc_step_eval_t *ev)
{
    if (!ev) return 0;
    return ev->fin_slot >= 0
           && isfinite(ev->t_finish)
           && ev->t_finish > 0.0
           && ev->t_finish < DBL_MAX / 4.0;
}

static int
xqc_topk_cap_for_depth(int depth)
{
    (void)depth;
    int topk = XQC_SMDP_TOPK_CANDIDATES;
    if (topk <= 0) return 0;
    return topk;
}

static int
xqc_seen_actionq(xqc_action_search_ctx_t *ctx, const double B[XQC_FIXED_K])
{
    int64_t q[XQC_FIXED_K];
    for (int i = 0; i < XQC_FIXED_K; ++i) q[i] = xqc_q_bps(B[i], XQC_Q_BPS);

    for (int r = 0; r < ctx->nseen; ++r) {
        int same = 1;
        for (int i = 0; i < XQC_FIXED_K; ++i) {
            if (ctx->seen[r][i] != q[i]) {
                same = 0;
                break;
            }
        }
        if (same) return 1;
    }

    if (ctx->nseen < (int)(sizeof(ctx->seen) / sizeof(ctx->seen[0]))) {
        for (int i = 0; i < XQC_FIXED_K; ++i) {
            ctx->seen[ctx->nseen][i] = q[i];
        }
        ctx->nseen++;
    }
    return 0;
}

static int
xqc_seen_actionq_raw(int64_t seen[][XQC_FIXED_K], int *nseen, int seen_cap,
                     const double B[XQC_FIXED_K])
{
    if (!seen || !nseen || seen_cap <= 0) return 0;

    int64_t q[XQC_FIXED_K];
    for (int i = 0; i < XQC_FIXED_K; ++i) q[i] = xqc_q_bps(B[i], XQC_Q_BPS);

    for (int r = 0; r < *nseen; ++r) {
        int same = 1;
        for (int i = 0; i < XQC_FIXED_K; ++i) {
            if (seen[r][i] != q[i]) {
                same = 0;
                break;
            }
        }
        if (same) return 1;
    }

    if (*nseen < seen_cap) {
        for (int i = 0; i < XQC_FIXED_K; ++i) {
            seen[*nseen][i] = q[i];
        }
        (*nseen)++;
    }
    return 0;
}

static int
xqc_topk_candidate_dominates(const xqc_topk_candidate_t *a,
                             const xqc_topk_candidate_t *b)
{
    if (!a || !b || !a->used || !b->used) return 0;
    if (!xqc_step_eval_has_valid_finish(&a->ev)
        || !xqc_step_eval_has_valid_finish(&b->ev))
    {
        return 0;
    }
    if (a->ev.fin_slot != b->ev.fin_slot) return 0;

    const double t_eps = 1e-9;
    const double q_eps = 1e-9;
    const double bits_eps = 1.0;
    const double rate_eps = 1e-9;

    if (a->ev.t_finish > b->ev.t_finish + t_eps) return 0;
    if (a->ev.E_qoe + q_eps < b->ev.E_qoe) return 0;
    if (a->ev.E_waste_bits > b->ev.E_waste_bits + bits_eps) return 0;
    if (a->ev.waste_rate > b->ev.waste_rate + rate_eps) return 0;
    if (a->one_step.objective + q_eps < b->one_step.objective) return 0;

    int strictly_better = a->ev.t_finish + t_eps < b->ev.t_finish
                       || a->ev.E_qoe > b->ev.E_qoe + q_eps
                       || a->one_step.objective > b->one_step.objective + q_eps
                       || a->ev.E_waste_bits + bits_eps < b->ev.E_waste_bits
                       || a->ev.waste_rate + rate_eps < b->ev.waste_rate;
    return strictly_better;
}

static int
xqc_topk_candidate_is_dominated(const xqc_topk_prefilter_ctx_t *ctx,
                                const xqc_topk_candidate_t *cand)
{
    if (!ctx || !cand) return 0;
    for (int i = 0; i < ctx->top_n; ++i) {
        if (xqc_topk_candidate_dominates(&ctx->top[i], cand)) {
            return 1;
        }
    }
    return 0;
}

static void
xqc_topk_remove_at(xqc_topk_prefilter_ctx_t *ctx, int idx)
{
    if (!ctx || idx < 0 || idx >= ctx->top_n) return;
    for (int i = idx; i + 1 < ctx->top_n; ++i) {
        ctx->top[i] = ctx->top[i + 1];
    }
    ctx->top_n--;
    if (ctx->top_n >= 0 && ctx->top_n < XQC_SMDP_TOPK_CANDIDATES) {
        memset(&ctx->top[ctx->top_n], 0, sizeof(ctx->top[ctx->top_n]));
    }
}

static void
xqc_topk_remove_dominated(xqc_topk_prefilter_ctx_t *ctx,
                          const xqc_topk_candidate_t *cand)
{
    if (!ctx || !cand) return;
    for (int i = 0; i < ctx->top_n; ) {
        if (xqc_topk_candidate_dominates(cand, &ctx->top[i])) {
            xqc_topk_remove_at(ctx, i);
        } else {
            i++;
        }
    }
}

static double
xqc_topk_action_distance(const xqc_topk_prefilter_ctx_t *ctx,
                         const double a[XQC_FIXED_K],
                         const double b[XQC_FIXED_K])
{
    if (!ctx || !a || !b || !(ctx->B_total_bps > XQC_EPS)) return 0.0;

    double dist = 0.0;
    int k = xqc_smdp_clamp_k(ctx->s ? ctx->s->k : XQC_FIXED_K);
    for (int i = 0; i < k; ++i) {
        dist += fabs(a[i] - b[i]);
    }

    dist /= ctx->B_total_bps;
    if (!isfinite(dist) || dist < 0.0) dist = 0.0;
    return dist;
}

static double
xqc_topk_min_action_distance(void)
{
    double d = XQC_SMDP_TOPK_MIN_ACTION_DISTANCE;
    if (!isfinite(d) || d < 0.0) d = 0.0;
    if (d > 2.0) d = 2.0;
    return d;
}

static int
xqc_topk_reject_or_remove_close(xqc_topk_prefilter_ctx_t *ctx,
                                const double action[XQC_FIXED_K],
                                xqc_value_t one_step)
{
    if (!ctx || !action) return 1;

    double min_dist = xqc_topk_min_action_distance();
    if (min_dist <= XQC_EPS) return 0;

    for (int i = 0; i < ctx->top_n; ) {
        double dist = xqc_topk_action_distance(ctx, action, ctx->top[i].action);
        if (dist >= min_dist) {
            i++;
            continue;
        }

        if (ctx->top[i].one_step.objective >= one_step.objective) {
            return 1;
        }

        xqc_topk_remove_at(ctx, i);
    }

    return 0;
}

static void
xqc_insert_topk_candidate(xqc_topk_prefilter_ctx_t *ctx,
                          const double action[XQC_FIXED_K],
                          xqc_value_t one_step,
                          const xqc_step_eval_t *ev)
{
    if (!ctx || !action) return;

    int cap = ctx->top_cap;
    if (cap <= 0) return;
    if (xqc_topk_reject_or_remove_close(ctx, action, one_step)) return;

    int pos = ctx->top_n;
    if (pos >= cap) {
        if (one_step.objective <= ctx->top[cap - 1].one_step.objective) return;
        pos = cap - 1;
    } else {
        ctx->top_n++;
    }

    while (pos > 0
           && one_step.objective > ctx->top[pos - 1].one_step.objective)
    {
        ctx->top[pos] = ctx->top[pos - 1];
        pos--;
    }

    memcpy(ctx->top[pos].action, action, sizeof(double) * XQC_FIXED_K);
    ctx->top[pos].one_step = one_step;
    if (ev) ctx->top[pos].ev = *ev;
    else memset(&ctx->top[pos].ev, 0, sizeof(ctx->top[pos].ev));
    ctx->top[pos].used = 1;
}

static void
xqc_prefilter_topk_candidate(void *user_data, const double action[XQC_FIXED_K])
{
    xqc_topk_prefilter_ctx_t *ctx = (xqc_topk_prefilter_ctx_t *)user_data;
    if (!ctx || !action) return;
    ctx->generated++;

    if (xqc_seen_actionq_raw(ctx->seen, &ctx->nseen,
                             (int)(sizeof(ctx->seen) / sizeof(ctx->seen[0])),
                             action))
    {
        return;
    }

    xqc_step_eval_t ev;
    xqc_eval_one_step_strict_cached(ctx->player, ctx->s, ctx->swc,
                                    ctx->B_total_bps, action, &ev);
    double terminal_q = 0.0;
#if XQC_SMDP_ENABLE_TERMINAL_CONTINUATION
    terminal_q = xqc_smdp_terminal_continuation_q(
        ctx->player, ctx->s, ctx->B_total_bps, action, &ev);
#endif
    double layer_disc = xqc_smdp_layer_discount(ctx->depth);
    double child_disc = xqc_smdp_layer_discount(ctx->depth + 1);
    xqc_value_t zero_prefix = xqc_value_zero(ctx->lambda);
    const xqc_value_t *prefix = ctx->prefix ? ctx->prefix : &zero_prefix;
    xqc_value_t v = xqc_value_add_stats(
        prefix,
        layer_disc * ev.E_qoe + child_disc * terminal_q,
        layer_disc * ev.E_total_bits,
        layer_disc * ev.E_waste_bits,
        xqc_smdp_step_elapsed_s(&ev),
        ctx->lambda);
    ctx->evaluated++;

    if (!xqc_value_is_search_candidate_valid(v)) {
        return;
    }

    xqc_topk_candidate_t cand;
    memset(&cand, 0, sizeof(cand));
    memcpy(cand.action, action, sizeof(double) * XQC_FIXED_K);
    cand.one_step = v;
    cand.ev = ev;
    cand.used = 1;

    if (xqc_topk_candidate_is_dominated(ctx, &cand)) {
        return;
    }
    xqc_topk_remove_dominated(ctx, &cand);
    xqc_insert_topk_candidate(ctx, action, v, &ev);
}

static int
xqc_prefilter_topk_candidates(const xqc_player_ctx_t *player,
                              xqc_smdp_state_t *s,
                              const xqc_sw_prefix_cache_t *swc,
                              double B_total_bps,
                              int depth,
                              double lambda,
                              const xqc_value_t *prefix,
                              int top_cap,
                              xqc_topk_prefilter_ctx_t *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (top_cap <= 0) return 0;
    if (top_cap > XQC_SMDP_TOPK_CANDIDATES) top_cap = XQC_SMDP_TOPK_CANDIDATES;

    out->player = player;
    out->s = s;
    out->swc = swc;
    out->B_total_bps = B_total_bps;
    out->depth = depth;
    out->lambda = lambda;
    out->prefix = prefix;
    out->top_cap = top_cap;

    /* Always enumerate the full grid here. Non-root nodes also use Top-K
     * prefiltering instead of anchor-neighbor search. */
    (void)xqc_smdp_generate_candidates(s, B_total_bps, NULL,
                                       xqc_prefilter_topk_candidate, out);
    return out->top_n;
}

#if XQC_SMDP_LOG_ROOT_TOPK
static void
xqc_log_root_topk_candidates(const xqc_topk_prefilter_ctx_t *pre,
                             const xqc_smdp_state_t *s,
                             double B_total_bps)
{
    if (!pre || !s) return;

    LOGI("SMDP",
         "RootTopK generated=%d evaluated=%d kept=%d B=%.3fMbps",
         pre->generated, pre->evaluated, pre->top_n,
         B_total_bps * XQC_BPS_TO_Mbps);

    int k = xqc_smdp_clamp_k(s->k);
    for (int r = 0; r < pre->top_n; ++r) {
        const xqc_topk_candidate_t *cand = &pre->top[r];
        if (!cand->used) continue;

        char action_buf[256];
        size_t off = 0;
        action_buf[0] = '\0';
        for (int i = 0; i < k && off < sizeof(action_buf); ++i) {
            if (!s->a[i].valid) continue;
            int vid = s->a[i].video_index;
            double mbps = cand->action[i] * XQC_BPS_TO_Mbps;
            int n = snprintf(action_buf + off, sizeof(action_buf) - off,
                             "%sV[%d]=%.3f", off ? "|" : "",
                             vid, mbps);
            if (n < 0) break;
            if ((size_t)n >= sizeof(action_buf) - off) {
                off = sizeof(action_buf) - 1;
                break;
            }
            off += (size_t)n;
        }

        int fin_slot = cand->ev.fin_slot;
        int fin_vid = -1;
        if (fin_slot >= 0 && fin_slot < k && s->a[fin_slot].valid) {
            fin_vid = s->a[fin_slot].video_index;
        }

        LOGI("SMDP",
             "RootTopK[%d] %s | fin=slot%d/V[%d] t=%.3fs Psw=%.3f "
             "Q=%.4f D=%.3fMbit W=%.3fMbit wr=%.3f score=%.4f obj=%.4f",
             r, action_buf, fin_slot, fin_vid,
             cand->ev.t_finish, cand->ev.Psw,
             cand->ev.E_qoe,
             cand->ev.E_total_bits / 1e6,
             cand->ev.E_waste_bits / 1e6,
             cand->ev.waste_rate,
             cand->one_step.score,
             cand->one_step.objective);
    }
}
#endif

static void
xqc_eval_candidate(void *user_data, const double action[XQC_FIXED_K])
{
    xqc_action_search_ctx_t *ctx = (xqc_action_search_ctx_t *)user_data;
    if (!ctx) return;
    if (xqc_seen_actionq(ctx, action)) return;

    xqc_value_t v = xqc_smdp_value_given_action_bb(ctx->player, ctx->s, ctx->swc,
                                                   ctx->B_total_bps, ctx->horizon,
                                                   ctx->depth, ctx->lambda,
                                                   action, ctx->decision_delay_s,
                                                   ctx->prefix,
                                                   ctx->bb);
    ctx->evaluated++;
    if (!xqc_value_is_search_candidate_valid(v)) {
        return;
    }

    if (v.objective > ctx->bestV.objective) {
        ctx->bestV = v;
        memcpy(ctx->bestB, action, sizeof(double) * XQC_FIXED_K);
        ctx->found_valid = 1;
    }
}

xqc_value_t
xqc_maximize_action_bb(const xqc_player_ctx_t *player,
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
                       xqc_bb_ctx_t *bb)
{
    xqc_action_search_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    ctx.player = player;
    ctx.s = s;
    ctx.swc = swc;
    ctx.B_total_bps = B_total_bps;
    ctx.horizon = horizon;
    ctx.depth = depth;
    ctx.lambda = lambda;
    ctx.decision_delay_s = decision_delay_s;
    ctx.prefix = prefix;
    ctx.bb = bb;
    ctx.bestV = xqc_value_make_full(-DBL_MAX, 1.0, 0.0, 0.0,
                                    -DBL_MAX, lambda);

    int generated = 0;
    (void)anchor_B;

    int top_cap = xqc_topk_cap_for_depth(depth);
    if (horizon > 1 && top_cap > 0) {
        xqc_topk_prefilter_ctx_t pre;
        generated = xqc_prefilter_topk_candidates(player, s, swc,
                                                  B_total_bps, depth, lambda,
                                                  prefix, top_cap, &pre);
#if XQC_SMDP_LOG_ROOT_TOPK
        if (depth == 0) {
            xqc_log_root_topk_candidates(&pre, s, B_total_bps);
        }
#endif
        for (int i = 0; i < pre.top_n; ++i) {
            if (!pre.top[i].used) continue;
            xqc_eval_candidate(&ctx, pre.top[i].action);
        }
    } else {
        generated = xqc_smdp_generate_candidates(s, B_total_bps, NULL,
                                                 xqc_eval_candidate, &ctx);
    }

    if (generated <= 0 || ctx.evaluated <= 0 || !ctx.found_valid) {
        xqc_value_t zero = prefix ? *prefix : xqc_value_zero(lambda);
        if (bb && zero.objective > bb->best_score) {
            bb->best_score = zero.objective;
        }
        if (out_best_B) memset(out_best_B, 0, sizeof(double) * XQC_FIXED_K);
        return zero;
    }

    if (out_best_B) memcpy(out_best_B, ctx.bestB, sizeof(double) * XQC_FIXED_K);
    return ctx.bestV;
}
