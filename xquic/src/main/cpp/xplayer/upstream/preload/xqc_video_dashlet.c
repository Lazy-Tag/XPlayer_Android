#include "xqc_video_dashlet.h"
#include "xqc_abr_util.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_abr_common.h"
#include "xqc_request_queue.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

/* ========================= Dashlet-style tunables ========================= */
#define XQC_DASHLET_GRID_DT 0.05
#define XQC_EPS 1e-9
/* Caps discretization resolution only; grid_init still spans the full horizon. */
#define XQC_MAX_GRID 512
#define XQC_MAX_CAND 32
#define XQC_DASHLET_DETAIL_LOG 0
#define XQC_DASHLET_GAIN_TOPK 3

static double
dashlet_lookahead_s(const xqc_player_ctx_t *player)
{
    double chunk_duration_s = player ? player->duration : 0.0;
    if (chunk_duration_s <= XQC_EPS) chunk_duration_s = 1.0;
    return (double)HORIZON * chunk_duration_s;
}

static int
dashlet_video_scan_end(const xqc_player_ctx_t *player, int curr)
{
    int nvideos = HORIZON;
    if (nvideos <= 0) nvideos = 1;

    int end = curr + nvideos;
    int limit = xqc_player_download_video_count(player);
    if (end > limit) end = limit;
    return end;
}

static double
dashlet_min_bitrate_reward(const xqc_player_ctx_t *player)
{
    const xqc_abr_ctx_t *abr = player ? player->abr : NULL;
    if (!abr || abr->bitrate_nums <= 0) return 0.0;

    int n = abr->bitrate_nums;
    if (n > MAX_BITRATES) n = MAX_BITRATES;

    double min_mbps = 0.0;
    for (int i = 0; i < n; ++i) {
        if (abr->bitrates[i] <= 0) continue;

        double mbps = (double)abr->bitrates[i] / 1000.0;
        if (min_mbps <= 0.0 || mbps < min_mbps) {
            min_mbps = mbps;
        }
    }

    if (min_mbps <= 0.0) return 0.0;

    double chunk_duration_s = player ? player->duration : 0.0;
    if (chunk_duration_s <= XQC_EPS) chunk_duration_s = 1.0;

    double norm_duration_s = XQC_NORM_DURATION;
    if (norm_duration_s <= XQC_EPS) norm_duration_s = chunk_duration_s;

    return min_mbps * chunk_duration_s / norm_duration_s;
}

static double
dashlet_candidate_threshold(const xqc_player_ctx_t *player)
{
    double min_reward = dashlet_min_bitrate_reward(player);
    const xqc_abr_ctx_t *abr = player ? player->abr : NULL;
    double rebuf_pen = xqc_abr_max_bitrate_mbps(
        abr ? abr->bitrates : NULL,
        abr ? abr->bitrate_nums : 0,
        1.0);

    if (min_reward > XQC_EPS) {
        return min_reward / rebuf_pen;
    }

    return 1.0 / rebuf_pen;
}

static inline double
survival_played(const xqc_video_ctx_t *vc, double t_played)
{
    if (!vc || !vc->switch_model) return 0.0;
    double F = xqc_switch_model_cdf(vc->switch_model, t_played);
    return clamp01(1.0 - F);
}

/* discretized pdf from CDF: f(t) ~ (F(t+dt)-F(t))/dt, clipped */
static inline double
pdf_from_cdf(const xqc_video_ctx_t *vc, double t, double dt)
{
    if (!vc || !vc->switch_model) return 0.0;
    double F0 = xqc_switch_model_cdf(vc->switch_model, t);
    double F1 = xqc_switch_model_cdf(vc->switch_model, t + dt);
    double dF = F1 - F0;
    if (dF < 0.0) dF = 0.0;
    return dF / fmax(dt, 1e-12);
}

/* ========================= request_queue ops (minimal) ========================= */
static void
rq_clear(xqc_request_queue_t *q)
{
    if (!q) return;
    q->head = 0;
    q->tail = 0;
    q->size = 0;
}

static int
rq_push_req(xqc_request_queue_t *q, xqc_request_state_t req)
{
    if (!q || !q->data || q->capacity == 0) return -1;
    if (q->size >= q->capacity) return -1;
    q->data[q->tail] = req;
    q->tail = (q->tail + 1) % q->capacity;
    q->size++;
    return 0;
}

static void
xqc_request_queue_dump(const xqc_request_queue_t *q, const char *tag)
{
    if (!q || !q->data || q->capacity == 0) {
        LOGW(tag ? tag : "Demand", "request_queue: (null)");
        return;
    }

    LOGD(tag ? tag : "Demand", "request_queue: size=%zu cap=%zu head=%zu tail=%zu",
         (size_t)q->size, (size_t)q->capacity, (size_t)q->head, (size_t)q->tail);

    size_t n = q->size;
    for (size_t i = 0; i < n; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        const xqc_request_state_t *r = &q->data[idx];
        LOGD(tag ? tag : "Demand",
             "  [%zu] video=%d chunk=%d rep=%d size=%zu inflight=%d dur=%.3fs",
             i, r->video_index, r->chunk_index, r->rep_index,
             r->request_size, r->is_inflight, r->duration);
    }
}

/* ========================= Dashlet: build G-hat (play-start pdfs) ========================= */

typedef struct xqc_grid_s {
    double dt;
    int    n;                  /* number of points: 0..n-1 */
    double t[XQC_MAX_GRID];    /* t[k] = k*dt */
} xqc_grid_t;

static void
grid_init(xqc_grid_t *g, double F, double dt)
{
    memset(g, 0, sizeof(*g));
    if (F <= XQC_EPS) F = dt;
    int n = (int)ceil(F / dt) + 1;
    if (n < 2) n = 2;
    if (n > XQC_MAX_GRID) n = XQC_MAX_GRID;
    g->dt = F / (double)(n - 1);
    g->n = n;
    for (int k = 0; k < n; ++k) g->t[k] = k * g->dt;
}

static void
pdf_zero(double *a, int n) { memset(a, 0, sizeof(double) * (size_t)n); }

/* normalize to probability mass <= 1 on the grid (discrete integral sum f*dt) */
static void
pdf_normalize(double *a, int n, double dt)
{
    double mass = 0.0;
    for (int k = 0; k < n; ++k) mass += a[k] * dt;
    if (mass <= 1e-12) return;
    /* keep as-is; we only need relative magnitudes and total mass <= 1 is fine */
}

/* discrete convolution: h = f (*) g on [0..F] with step dt */
static void
pdf_convolve(const double *f, const double *g, double *h, int n, double dt)
{
    pdf_zero(h, n);
    for (int k = 0; k < n; ++k) {
        double s = 0.0;
        for (int i = 0; i <= k; ++i) {
            s += f[i] * g[k - i];
        }
        h[k] = s * dt; /* Riemann sum */
    }
}

/* build unconditional swipe-time pdf κ for video v on the grid */
static void
build_kappa_pdf_uncond(const xqc_grid_t *grid,
                       const xqc_video_ctx_t *vc,
                       double *out_pdf)
{
    pdf_zero(out_pdf, grid->n);
    if (!vc || !vc->switch_model) return;

    double total_len_s = vc->switch_model->total_len_s;
    double dt = grid->dt;

    for (int k = 0; k < grid->n; ++k) {
        double t = grid->t[k];
        if (t >= total_len_s) break;
        out_pdf[k] = pdf_from_cdf(vc, t, dt);
    }

    /* dump any remaining tail mass to the last valid bin within total_len */
    double F_end = xqc_switch_model_cdf(vc->switch_model, fmax(0.0, total_len_s - 1e-6));
    double tail = clamp01(1.0 - F_end);
    if (tail > 0.0) {
        int k_tail = (int)floor(fmin(total_len_s, grid->t[grid->n - 1]) / dt);
        if (k_tail < 0) k_tail = 0;
        if (k_tail >= grid->n) k_tail = grid->n - 1;
        out_pdf[k_tail] += tail / dt;
    }

    pdf_normalize(out_pdf, grid->n, dt);
}

/* build conditional residual swipe-time pdf for CURRENT video: f_res(u|tau) */
static void
build_kappa_pdf_residual_cond(const xqc_grid_t *grid,
                              const xqc_video_ctx_t *vc,
                              double tau_played,
                              double *out_pdf)
{
    pdf_zero(out_pdf, grid->n);
    if (!vc || !vc->switch_model) return;

    double S_tau = survival_played(vc, tau_played);
    if (S_tau < 1e-12) return;

    double total_len_s = vc->switch_model->total_len_s;
    double dt = grid->dt;

    for (int k = 0; k < grid->n; ++k) {
        double u = grid->t[k];
        double t = tau_played + u;
        if (t >= total_len_s) break;
        double f_t = pdf_from_cdf(vc, t, dt);
        out_pdf[k] = f_t / S_tau;
    }

    /* tail mass at end-of-video (conditioned) */
    double F_end = xqc_switch_model_cdf(vc->switch_model, fmax(0.0, total_len_s - 1e-6));
    double tail_uncond = clamp01(1.0 - F_end);
    double tail_cond = tail_uncond / S_tau;
    if (tail_cond > 0.0) {
        double u_tail = fmax(0.0, total_len_s - tau_played);
        int k_tail = (int)floor(fmin(u_tail, grid->t[grid->n - 1]) / dt);
        if (k_tail < 0) k_tail = 0;
        if (k_tail >= grid->n) k_tail = grid->n - 1;
        out_pdf[k_tail] += tail_cond / dt;
    }

    pdf_normalize(out_pdf, grid->n, dt);
}

/* ========================= Expected rebuffer function using g_hat ========================= */

typedef struct xqc_chunk_pdf_s {
    int    vid;
    int    chk;                    /* 0-based chunk index */
    int    is_inflight;
    int    rep_index;
    size_t request_size;
    double reach_prob;
    double g[XQC_MAX_GRID];        /* play-start pdf on grid (may integrate <1) */
    double mass_pref[XQC_MAX_GRID];
    double mom_pref[XQC_MAX_GRID];
} xqc_chunk_pdf_t;

static void
prefix_build(const xqc_grid_t *grid, xqc_chunk_pdf_t *c)
{
    double dt = grid->dt;
    double m = 0.0;
    double s = 0.0;
    for (int k = 0; k < grid->n; ++k) {
        double t = grid->t[k];
        double gk = c->g[k];
        if (gk < 0.0) gk = 0.0;
        m += gk * dt;
        s += (t * gk) * dt;
        c->mass_pref[k] = m;
        c->mom_pref[k]  = s;
    }
}

static inline double
prefix_query_mass(const xqc_grid_t *grid, const xqc_chunk_pdf_t *c, double x)
{
    if (x <= 0.0) return 0.0;
    double dt = grid->dt;
    int k = (int)floor(x / dt);
    if (k < 0) return 0.0;
    if (k >= grid->n) return c->mass_pref[grid->n - 1];
    return c->mass_pref[k];
}

static inline double
prefix_query_mom(const xqc_grid_t *grid, const xqc_chunk_pdf_t *c, double x)
{
    if (x <= 0.0) return 0.0;
    double dt = grid->dt;
    int k = (int)floor(x / dt);
    if (k < 0) return 0.0;
    if (k >= grid->n) return c->mom_pref[grid->n - 1];
    return c->mom_pref[k];
}

static inline double
E_rebuf(const xqc_grid_t *grid, const xqc_chunk_pdf_t *c, double tf)
{
    tf = fmax(0.0, tf);
    double M = prefix_query_mass(grid, c, tf);
    double S = prefix_query_mom (grid, c, tf);
    double e = tf * M - S;
    return e > 0.0 ? e : 0.0;
}

static inline double
chunk_pdf_mass(const xqc_grid_t *grid, const xqc_chunk_pdf_t *c)
{
    if (!grid || !c || grid->n <= 0) return 0.0;
    double m = c->mass_pref[grid->n - 1];
    return m > 0.0 ? m : 0.0;
}

static inline double
chunk_pdf_mean_t(const xqc_grid_t *grid, const xqc_chunk_pdf_t *c)
{
    double m = chunk_pdf_mass(grid, c);
    if (m <= XQC_EPS) return -1.0;
    return c->mom_pref[grid->n - 1] / m;
}

static double
chunk_pdf_peak_t(const xqc_grid_t *grid, const xqc_chunk_pdf_t *c)
{
    if (!grid || !c || grid->n <= 0) return -1.0;

    int best = 0;
    double best_g = c->g[0];
    for (int k = 1; k < grid->n; ++k) {
        if (c->g[k] > best_g) {
            best_g = c->g[k];
            best = k;
        }
    }

    return best_g > 0.0 ? grid->t[best] : -1.0;
}

static int
dashlet_current_chunk_index(const xqc_player_ctx_t *player)
{
    if (!player || player->curr_index < 0 || player->curr_index >= VIDEO_SIZE) {
        return 0;
    }

    double L = player->duration;
    if (L <= XQC_EPS) L = 1.0;

    xqc_video_ctx_t *vc = player->videos[player->curr_index];
    double wall_ts = vc ? vc->wall_ts : 0.0;
    int chunk = (int)floor(wall_ts / L);
    return chunk > 0 ? chunk : 0;
}

static int
dashlet_chunk_distance_step(int curr_vid, int curr_chunk, const xqc_chunk_pdf_t *c)
{
    if (!c) return 0;
    if (c->vid <= curr_vid) {
        int d = c->chk - curr_chunk;
        return d > 0 ? d : 0;
    }

    int d = c->vid - curr_vid + c->chk;
    return d > 0 ? d : 0;
}

static int
dashlet_candidate_precedes(const xqc_grid_t *grid,
                           const xqc_chunk_pdf_t *lhs,
                           const xqc_chunk_pdf_t *rhs,
                           double F,
                           int curr_vid,
                           int curr_chunk)
{
    if (!lhs) return 0;
    if (!rhs) return 1;

    double lp = E_rebuf(grid, lhs, F);
    double rp = E_rebuf(grid, rhs, F);
    if (lp > rp + XQC_EPS) return 1;
    if (lp + XQC_EPS < rp) return 0;

    int ld = dashlet_chunk_distance_step(curr_vid, curr_chunk, lhs);
    int rd = dashlet_chunk_distance_step(curr_vid, curr_chunk, rhs);
    if (ld < rd) return 1;
    if (ld > rd) return 0;

    double lm = chunk_pdf_mean_t(grid, lhs);
    double rm = chunk_pdf_mean_t(grid, rhs);
    if (lm >= 0.0 && rm < 0.0) return 1;
    if (lm < 0.0 && rm >= 0.0) return 0;
    if (lm >= 0.0 && rm >= 0.0) {
        if (lm + XQC_EPS < rm) return 1;
        if (lm > rm + XQC_EPS) return 0;
    }

    if (lhs->vid < rhs->vid) return 1;
    if (lhs->vid > rhs->vid) return 0;
    return lhs->chk < rhs->chk;
}

static int
dashlet_gain_rank_better(const xqc_grid_t *grid,
                         const xqc_chunk_pdf_t *cands,
                         int lhs_idx,
                         double lhs_gain,
                         int rhs_idx,
                         double rhs_gain,
                         double F,
                         int curr_vid,
                         int curr_chunk)
{
    if (lhs_idx < 0) return 0;
    if (rhs_idx < 0) return 1;

    if (lhs_gain > rhs_gain + XQC_EPS) return 1;
    if (lhs_gain + XQC_EPS < rhs_gain) return 0;

    return dashlet_candidate_precedes(grid,
                                      &cands[lhs_idx],
                                      &cands[rhs_idx],
                                      F,
                                      curr_vid,
                                      curr_chunk);
}

static const char *
chunk_transfer_state_name(const xqc_chunk_pdf_t *c)
{
    if (!c) return "unknown";
    return c->is_inflight ? "INFLIGHT" : "PENDING";
}

/* ========================= Dashlet buffer sequence + request_queue ========================= */

static double
estimate_T_mbps(const xqc_player_ctx_t *player)
{
    const xqc_abr_ctx_t *abr = player ? player->abr : NULL;
    if (abr && abr->bw_estimator.tp_len > 0) {
        return xqc_abr_bw_estimate(
            &abr->bw_estimator,
            MIN_BW_Mbps,
            1,
            NULL, NULL);
    }

    int curr = player ? player->curr_index : 0;
    xqc_video_ctx_t *vc = (player && curr >= 0 && curr < VIDEO_SIZE) ? player->videos[curr] : NULL;
    if (abr && vc && vc->last_rep_index >= 0 && vc->last_rep_index < MAX_BITRATES) {
        double br = xqc_abr_video_action_bitrate_kbps(
            player, curr, vc->last_rep_index);
        if (br > 0.0) return br / 1000.0;
    }
    return 2.0;
}

static void
dashlet_fill_chunk_transfer_state(const xqc_video_ctx_t *vc,
                                  int chunk_idx,
                                  xqc_chunk_pdf_t *out)
{
    if (!vc || !out) return;

    out->is_inflight = 0;
    out->rep_index = -1;
    out->request_size = 0;

    if (!xqc_chunk_state_is_inflight(
            xqc_video_get_chunk_state(vc, chunk_idx)))
    {
        return;
    }

    out->is_inflight = 1;
    if (vc->chunks && vc->chunks[chunk_idx]) {
        xqc_chunk_t *chunk = vc->chunks[chunk_idx];
        out->rep_index = chunk->abr_rep_index;
        if (out->rep_index < 0 && vc->bitrates) {
            int video_index = -1;
            if (vc->player) {
                for (int i = 0; i < VIDEO_SIZE; ++i) {
                    if (vc->player->videos[i] == vc) {
                        video_index = i;
                        break;
                    }
                }
            }
            out->rep_index = xqc_abr_video_rep_to_action(
                vc->player, video_index, vc->bitrates[chunk_idx]);
        }
        if (chunk->request_size > chunk->recv_size) {
            out->request_size = chunk->request_size - chunk->recv_size;
        }
    }
}

/* first chunk that is not DOWNLOADED; inflight chunks remain candidates */
static inline int
first_not_downloaded_chunk_index(const xqc_video_ctx_t *vc)
{
    if (!vc) return 0;
    int r = xqc_video_next_pending_chunk_index(vc);
    int first = vc->consumed_index + 1;
    if (first < 0) first = 0;
    for (int i = first; i < r; ++i) {
        if (!xqc_chunk_state_is_downloaded(xqc_video_get_chunk_state(vc, i))) {
            return i;
        }
    }
    return r;
}

/* Build g_hat for chunk (vid, chk) onto grid; chk is 0-based */
static void
build_chunk_playstart_pdf(const xqc_grid_t *grid,
                          const xqc_player_ctx_t *player,
                          int vid,
                          int chk_0based,
                          const double start_pdf_first[VIDEO_SIZE][XQC_MAX_GRID],
                          xqc_chunk_pdf_t *out)
{
    memset(out, 0, sizeof(*out));
    out->vid = vid;
    out->chk = chk_0based;
    out->rep_index = -1;

    double dt = grid->dt;
    int n = grid->n;

    xqc_video_ctx_t *vc = player->videos[vid];
    if (!vc) return;
    dashlet_fill_chunk_transfer_state(vc, chk_0based, out);

    double L = player->duration;
    if (L <= 1e-9) L = 1.0;

    /* 0-based: chunk start time in played axis = chk * L */
    double shift = (double)chk_0based * L;

    double reach = 0.0;

    if (vid == player->curr_index) {
        /* current video: conditional survival from wall_ts */
        double tau = fmax(vc->wall_ts, 0.0);
        double S_tau = survival_played(vc, tau);
        if (S_tau < 1e-12) return;

        /* time-from-now to reach this chunk start */
        double t_det = shift - tau;
        if (t_det < 0.0) t_det = 0.0;

        /* P(reach) = S(shift)/S(tau) when shift>=tau else 1 */
        if (shift <= tau + 1e-12) {
            reach = 1.0;
        } else {
            double S_shift = survival_played(vc, shift);
            reach = clamp01(S_shift / S_tau);
        }
        out->reach_prob = reach;

        int k = (int)floor(t_det / dt);
        if (k < 0) k = 0;
        if (k >= n) k = n - 1;
        out->g[k] += reach / dt;

    } else {
        /* future video: reach probability is S_v(shift) from 0 */
        reach = survival_played(vc, shift);
        out->reach_prob = reach;

        /* g_hat(t) = start_pdf_first[vid](t-shift) * reach */
        for (int k = 0; k < n; ++k) {
            double t = grid->t[k];
            double x = t - shift;
            if (x < 0.0) continue;
            int ix = (int)floor(x / dt);
            if (ix < 0) continue;
            if (ix >= n) continue;
            out->g[k] = start_pdf_first[vid][ix] * reach;
        }
    }

    prefix_build(grid, out);
}

static void
dashlet_log_candidates(const xqc_grid_t *grid,
                       const xqc_player_ctx_t *player,
                       const xqc_chunk_pdf_t *cands,
                       int n_cand,
                       double F,
                       double threshold)
{
#if XQC_DASHLET_DETAIL_LOG
    if (!grid || !player || !cands || n_cand <= 0) return;

    int curr = player->curr_index;
    xqc_video_ctx_t *curr_vc =
        (curr >= 0 && curr < VIDEO_SIZE) ? player->videos[curr] : NULL;
    LOGI("DashletDetail",
         "curr=%d wall=%.3fs played=%.3fs buf=%.3fs F=%.3fs dt=%.3fs cand=%d thr=%.6f",
         curr,
         curr_vc ? curr_vc->wall_ts : 0.0,
         curr_vc ? curr_vc->played_ts : 0.0,
         curr_vc ? curr_vc->buffered_time : 0.0,
         F, grid->dt, n_cand, threshold);

    double L = player->duration > XQC_EPS ? player->duration : 1.0;
    for (int i = 0; i < n_cand; ++i) {
        const xqc_chunk_pdf_t *c = &cands[i];
        double mass = chunk_pdf_mass(grid, c);
        double mean_t = chunk_pdf_mean_t(grid, c);
        double peak_t = chunk_pdf_peak_t(grid, c);
        double penF = E_rebuf(grid, c, F);
        double start_play = (double)c->chk * L;

        LOGI("DashletCand",
             "#%02d v=%d c=%d state=%s reach=%.6f mass=%.6f mean=%.3fs peak=%.3fs play_start=%.3fs penF=%.6f rep=%d rem=%zu",
             i, c->vid, c->chk, chunk_transfer_state_name(c),
             c->reach_prob, mass, mean_t, peak_t, start_play, penF,
             c->rep_index, c->request_size);
    }
#else
    (void)grid;
    (void)player;
    (void)cands;
    (void)n_cand;
    (void)F;
    (void)threshold;
#endif
}

/* Candidate selection */
static int
dashlet_build_candidates(const xqc_grid_t *grid,
                         const xqc_player_ctx_t *player,
                         const double start_pdf_first[VIDEO_SIZE][XQC_MAX_GRID],
                         xqc_chunk_pdf_t *cands,
                         int max_cands)
{
    int curr = player->curr_index;
    if (curr < 0) curr = 0;
    if (curr >= xqc_player_download_video_count(player)) return 0;

    double F = dashlet_lookahead_s(player);
    double thr = dashlet_candidate_threshold(player);
    int end_v = dashlet_video_scan_end(player, curr);

    int cnt = 0;

    for (int v = curr; v < end_v; ++v) {
        xqc_video_ctx_t *vc = player->videos[v];
        if (!vc) continue;
        if (vc->state == XQC_VIDEO_FINISH) continue;

        int r = first_not_downloaded_chunk_index(vc);
        int next = r;                              /* 0-based: next missing chunk index */
        if (next < 0) next = 0;
        if (next >= vc->chunk_count) continue;     /* all chunks are buffered */

        /* scan chunks after r (j >= r), j is 0-based */
        for (int j = next; j < vc->chunk_count; ++j) {

            if (cnt >= max_cands) return cnt;

            xqc_chunk_pdf_t tmp;
            build_chunk_playstart_pdf(grid, player, v, j, start_pdf_first, &tmp);

            /* penalty if NOT downloaded by end of horizon: tf = F */
            double penF = E_rebuf(grid, &tmp, F);

            if (tmp.is_inflight || penF > thr) {
                /* reachability closure inside a video:
                 * if we include j, also include all missing predecessors (next..j)
                 */
                for (int k = next; k <= j; ++k) {
                    int exists = 0;
                    for (int u = 0; u < cnt; ++u) {
                        if (cands[u].vid == v && cands[u].chk == k) { exists = 1; break; }
                    }
                    if (exists) continue;
                    if (cnt >= max_cands) return cnt;
                    build_chunk_playstart_pdf(grid, player, v, k, start_pdf_first, &cands[cnt]);
                    cnt++;
                }
            }
        }
    }

    return cnt;
}

/* Greedy ordering */
static int
dashlet_greedy_buffer_order(const xqc_grid_t *grid,
                            const xqc_player_ctx_t *player,
                            xqc_chunk_pdf_t *cands,
                            int n_cand,
                            int *order_idx_out,   /* output: indices into cands[] */
                            int max_out)
{
    if (n_cand <= 0) return 0;
    if (n_cand > max_out) n_cand = max_out;

    double F = grid->t[grid->n - 1];
    double slot = F / (double)n_cand;
    int curr_vid = player ? player->curr_index : 0;
    int curr_chunk = dashlet_current_chunk_index(player);

    uint8_t *sel = (uint8_t*)calloc((size_t)n_cand, 1);
    if (!sel) return 0;

    int out_n = 0;

    for (int s = 1; s <= n_cand; ++s) {
        double t_i   = (double)s * slot;
        double t_ip1 = (double)(s + 1) * slot;

        int best = -1;
        double best_gain = -1.0;
        int top_idx[XQC_DASHLET_GAIN_TOPK];
        double top_gain[XQC_DASHLET_GAIN_TOPK];
        for (int i = 0; i < XQC_DASHLET_GAIN_TOPK; ++i) {
            top_idx[i] = -1;
            top_gain[i] = -1.0;
        }

        for (int u = 0; u < n_cand; ++u) {
            if (sel[u]) continue;

            double g = E_rebuf(grid, &cands[u], t_ip1) - E_rebuf(grid, &cands[u], t_i);
            for (int r = 0; r < XQC_DASHLET_GAIN_TOPK; ++r) {
                if (!dashlet_gain_rank_better(grid, cands,
                                              u, g,
                                              top_idx[r], top_gain[r],
                                              F, curr_vid, curr_chunk))
                {
                    continue;
                }
                for (int m = XQC_DASHLET_GAIN_TOPK - 1; m > r; --m) {
                    top_gain[m] = top_gain[m - 1];
                    top_idx[m] = top_idx[m - 1];
                }
                top_gain[r] = g;
                top_idx[r] = u;
                break;
            }

            if (dashlet_gain_rank_better(grid, cands,
                                         u, g,
                                         best, best_gain,
                                         F, curr_vid, curr_chunk))
            {
                best_gain = g;
                best = u;
            }
        }

        if (best < 0) break;

#if XQC_DASHLET_DETAIL_LOG
        char top_buf[256];
        size_t off = 0;
        top_buf[0] = '\0';
        for (int r = 0; r < XQC_DASHLET_GAIN_TOPK && off < sizeof(top_buf); ++r) {
            int idx = top_idx[r];
            if (idx < 0) continue;
            xqc_chunk_pdf_t *tc = &cands[idx];
            int n = snprintf(top_buf + off, sizeof(top_buf) - off,
                             "%s#%d:v%dc%d,g=%.6f,m=%.4f,mean=%.2f",
                             off ? " | " : "",
                             idx, tc->vid, tc->chk, top_gain[r],
                             chunk_pdf_mass(grid, tc),
                             chunk_pdf_mean_t(grid, tc));
            if (n < 0) break;
            if ((size_t)n >= sizeof(top_buf) - off) {
                off = sizeof(top_buf) - 1;
                top_buf[off] = '\0';
                break;
            }
            off += (size_t)n;
        }
        LOGI("DashletGain",
             "slot=%d window=[%.3f,%.3f] select=#%d v=%d c=%d gain=%.6f top={%s}",
             s, t_i, t_ip1, best, cands[best].vid, cands[best].chk,
             best_gain, top_buf);
#endif

        sel[best] = 1;
        order_idx_out[out_n++] = best;
    }

    free(sel);
    return out_n;
}

/* Build start_pdf_first[v] for each video v: convolution chain */
static void
dashlet_build_start_pdfs(const xqc_grid_t *grid,
                         const xqc_player_ctx_t *player,
                         double start_pdf_first[VIDEO_SIZE][XQC_MAX_GRID])
{
    for (int v = 0; v < VIDEO_SIZE; ++v) pdf_zero(start_pdf_first[v], grid->n);

    int curr = player->curr_index;
    if (curr < 0 || curr >= VIDEO_SIZE) return;

    /* current video start is now: delta at 0 with mass 1 */
    start_pdf_first[curr][0] = 1.0 / grid->dt;

    /* residual watch pdf for current video */
    double f_res[XQC_MAX_GRID];
    xqc_video_ctx_t *vc0 = player->videos[curr];
    double tau = (vc0 ? fmax(vc0->wall_ts, 0.0) : 0.0);
    build_kappa_pdf_residual_cond(grid, vc0, tau, f_res);

    /* start_pdf_first[curr+1] = f_res */
    if (curr + 1 < VIDEO_SIZE) {
        memcpy(start_pdf_first[curr + 1], f_res, sizeof(double) * (size_t)grid->n);
    }

    /* for further videos: start_pdf_first[v] = start_pdf_first[v-1] * f_kappa(v-1) */
    for (int v = curr + 2; v < VIDEO_SIZE; ++v) {
        xqc_video_ctx_t *vprev = player->videos[v - 1];
        double f_kappa[XQC_MAX_GRID];
        build_kappa_pdf_uncond(grid, vprev, f_kappa);

        double tmp[XQC_MAX_GRID];
        pdf_convolve(start_pdf_first[v - 1], f_kappa, tmp, grid->n, grid->dt);
        memcpy(start_pdf_first[v], tmp, sizeof(double) * (size_t)grid->n);
    }
}

/* ========================= Public API: Dashlet rebuild request_queue ========================= */
int
xqc_dashlet_rebuild_request_queue(xqc_player_ctx_t *player)
{
    if (!player) return -1;

    xqc_grid_t grid;
    grid_init(&grid, dashlet_lookahead_s(player), XQC_DASHLET_GRID_DT);

    double start_pdf_first[VIDEO_SIZE][XQC_MAX_GRID];
    dashlet_build_start_pdfs(&grid, player, start_pdf_first);

    xqc_chunk_pdf_t *cands = (xqc_chunk_pdf_t*)calloc(XQC_MAX_CAND, sizeof(xqc_chunk_pdf_t));
    if (!cands) return -1;

    int n_cand = dashlet_build_candidates(&grid, player, start_pdf_first, cands, XQC_MAX_CAND);

    rq_clear(&player->request_queue);
    if (n_cand <= 0) {
        free(cands);
        return 0;
    }

    double F = dashlet_lookahead_s(player);
    double thr = dashlet_candidate_threshold(player);
    dashlet_log_candidates(&grid, player, cands, n_cand, F, thr);

    int *order = (int*)calloc((size_t)n_cand, sizeof(int));
    if (!order) {
        free(cands);
        return -1;
    }

    int n_order = dashlet_greedy_buffer_order(&grid, player, cands, n_cand, order, n_cand);

    double T_mbps = estimate_T_mbps(player);
    double L = player->duration;
    if (L <= 1e-9) L = 1.0;
    double targetBitrate_mbps = (F * T_mbps) / (fmax(1.0, (double)n_cand) * L);
    (void)targetBitrate_mbps;

    int pushed = 0;
    for (int k = 0; k < n_order; ++k) {
        xqc_chunk_pdf_t *c = &cands[order[k]];

        xqc_video_ctx_t *vc = player->videos[c->vid];
        if (!vc) continue;
        if (vc->state == XQC_VIDEO_FINISH) continue;

        /* 0-based boundary check */
        if (c->chk < 0 || c->chk >= vc->chunk_count) continue;

        if (xqc_chunk_state_is_downloaded(
                xqc_video_get_chunk_state(vc, c->chk)))
        {
            continue;
        }

        xqc_request_state_t req;
        memset(&req, 0, sizeof(req));
        req.video_index = c->vid;
        req.chunk_index = c->chk;       /* 0-based */
        req.rep_index   = c->is_inflight ? c->rep_index : -1;
        req.is_inflight = c->is_inflight;
        req.request_size = c->is_inflight ? c->request_size : 0;
        req.duration    = player->duration;

        if (rq_push_req(&player->request_queue, req) == 0) {
            pushed++;
        } else {
            break;
        }
    }

    free(order);
    free(cands);
    return pushed;
}

/* ========================= video selection entry ========================= */
int
xqc_preload_select_dashlet(xqc_player_ctx_t* player)
{
    if (!player) return -1;
    int n = xqc_dashlet_rebuild_request_queue(player);
    if (n <= 0) return -1;

    xqc_request_queue_t *q = &player->request_queue;
    if (q->size == 0) return -1;

    xqc_request_queue_dump(&player->request_queue, "Dashlet");
    return n;
}
