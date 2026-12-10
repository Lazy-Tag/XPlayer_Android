#include "xqc_abr_dashlet_online.h"

#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xplayer_ctx.h"
#include "xplayer_init.h"
#include "xplayer_log.h"
#include "xqc_mpd.h"
#include "xqc_request_queue.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>

#define DASHLET_ABR_EPS 1e-9
#define DASHLET_ABR_GRID_DT 0.05
#define DASHLET_ABR_MAX_GRID 512

typedef struct dashlet_abr_grid_s {
    double dt;
    int    n;
} dashlet_abr_grid_t;

static double
dashlet_abr_chunk_duration_s(const xqc_player_ctx_t *player,
                             const xqc_request_state_t *req)
{
    if (req && req->duration > DASHLET_ABR_EPS) {
        return req->duration;
    }

    if (player && player->duration > DASHLET_ABR_EPS) {
        return player->duration;
    }

    return XPLAYER_DURATION;
}

static void
dashlet_abr_grid_init(dashlet_abr_grid_t *grid, double horizon_s)
{
    if (!grid) return;
    if (horizon_s <= DASHLET_ABR_EPS) horizon_s = DASHLET_ABR_GRID_DT;

    int n = (int)ceil(horizon_s / DASHLET_ABR_GRID_DT) + 1;
    if (n < 2) n = 2;
    if (n > DASHLET_ABR_MAX_GRID) n = DASHLET_ABR_MAX_GRID;

    grid->dt = horizon_s / (double)(n - 1);
    grid->n = n;
}

static void
dashlet_abr_pdf_zero(double *pdf, int n)
{
    if (!pdf || n <= 0) return;
    for (int i = 0; i < n; ++i) pdf[i] = 0.0;
}

static double
dashlet_abr_survival(const xqc_video_ctx_t *video, double t_played)
{
    if (!video || !video->switch_model) return 0.0;
    return clamp01(1.0 - xqc_switch_model_cdf(video->switch_model, t_played));
}

static double
dashlet_abr_pdf_from_cdf(const xqc_video_ctx_t *video, double t, double dt)
{
    if (!video || !video->switch_model) return 0.0;
    double dF = xqc_switch_model_cdf(video->switch_model, t + dt)
              - xqc_switch_model_cdf(video->switch_model, t);
    return dF > 0.0 ? dF / fmax(dt, DASHLET_ABR_EPS) : 0.0;
}

static void
dashlet_abr_build_uncond_swipe_pdf(const dashlet_abr_grid_t *grid,
                                   const xqc_video_ctx_t *video,
                                   double *out_pdf)
{
    dashlet_abr_pdf_zero(out_pdf, grid ? grid->n : 0);
    if (!grid || !video || !video->switch_model || !out_pdf) return;

    double dt = grid->dt;
    double total_len_s = video->switch_model->total_len_s;
    for (int k = 0; k < grid->n; ++k) {
        double t = (double)k * dt;
        if (t >= total_len_s) break;
        out_pdf[k] = dashlet_abr_pdf_from_cdf(video, t, dt);
    }

    double F_end = xqc_switch_model_cdf(video->switch_model,
                                        fmax(0.0, total_len_s - 1e-6));
    double tail = clamp01(1.0 - F_end);
    if (tail > 0.0) {
        int k_tail = (int)floor(fmin(total_len_s,
                                     (double)(grid->n - 1) * dt) / dt);
        if (k_tail < 0) k_tail = 0;
        if (k_tail >= grid->n) k_tail = grid->n - 1;
        out_pdf[k_tail] += tail / dt;
    }
}

static void
dashlet_abr_build_residual_swipe_pdf(const dashlet_abr_grid_t *grid,
                                     const xqc_video_ctx_t *video,
                                     double tau_played,
                                     double *out_pdf)
{
    dashlet_abr_pdf_zero(out_pdf, grid ? grid->n : 0);
    if (!grid || !video || !video->switch_model || !out_pdf) return;

    double S_tau = dashlet_abr_survival(video, tau_played);
    if (S_tau < 1e-12) return;

    double dt = grid->dt;
    double total_len_s = video->switch_model->total_len_s;
    for (int k = 0; k < grid->n; ++k) {
        double t = tau_played + (double)k * dt;
        if (t >= total_len_s) break;
        out_pdf[k] = dashlet_abr_pdf_from_cdf(video, t, dt) / S_tau;
    }

    double F_end = xqc_switch_model_cdf(video->switch_model,
                                        fmax(0.0, total_len_s - 1e-6));
    double tail = clamp01(1.0 - F_end) / S_tau;
    if (tail > 0.0) {
        double u_tail = fmax(0.0, total_len_s - tau_played);
        int k_tail = (int)floor(fmin(u_tail,
                                     (double)(grid->n - 1) * dt) / dt);
        if (k_tail < 0) k_tail = 0;
        if (k_tail >= grid->n) k_tail = grid->n - 1;
        out_pdf[k_tail] += tail / dt;
    }
}

static void
dashlet_abr_pdf_convolve(const dashlet_abr_grid_t *grid,
                         const double *lhs,
                         const double *rhs,
                         double *out_pdf)
{
    if (!grid || !lhs || !rhs || !out_pdf) return;
    dashlet_abr_pdf_zero(out_pdf, grid->n);

    for (int k = 0; k < grid->n; ++k) {
        double s = 0.0;
        for (int i = 0; i <= k; ++i) {
            s += lhs[i] * rhs[k - i];
        }
        out_pdf[k] = s * grid->dt;
    }
}

static void
dashlet_abr_build_start_pdfs(const dashlet_abr_grid_t *grid,
                             const xqc_player_ctx_t *player,
                             double start_pdf[VIDEO_SIZE][DASHLET_ABR_MAX_GRID])
{
    if (!grid || !player) return;
    for (int v = 0; v < VIDEO_SIZE; ++v) {
        dashlet_abr_pdf_zero(start_pdf[v], grid->n);
    }

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0 || curr >= VIDEO_SIZE) return;

    start_pdf[curr][0] = 1.0 / grid->dt;

    double residual[DASHLET_ABR_MAX_GRID];
    xqc_video_ctx_t *curr_video = player->videos[curr];
    double tau = curr_video ? fmax(curr_video->wall_ts, 0.0) : 0.0;
    dashlet_abr_build_residual_swipe_pdf(grid, curr_video, tau, residual);

    if (curr + 1 < VIDEO_SIZE) {
        for (int k = 0; k < grid->n; ++k) {
            start_pdf[curr + 1][k] = residual[k];
        }
    }

    for (int v = curr + 2; v < VIDEO_SIZE; ++v) {
        double prev_swipe[DASHLET_ABR_MAX_GRID];
        double tmp[DASHLET_ABR_MAX_GRID];
        dashlet_abr_build_uncond_swipe_pdf(grid, player->videos[v - 1],
                                           prev_swipe);
        dashlet_abr_pdf_convolve(grid, start_pdf[v - 1], prev_swipe, tmp);
        for (int k = 0; k < grid->n; ++k) {
            start_pdf[v][k] = tmp[k];
        }
    }
}

static double
dashlet_abr_expected_rebuf(const dashlet_abr_grid_t *grid,
                           const double *play_start_pdf,
                           double finish_time_s)
{
    if (!grid || !play_start_pdf) return 0.0;
    finish_time_s = fmax(0.0, finish_time_s);

    double e = 0.0;
    for (int k = 0; k < grid->n; ++k) {
        double t = (double)k * grid->dt;
        if (t > finish_time_s) break;
        e += (finish_time_s - t) * play_start_pdf[k] * grid->dt;
    }
    return e > 0.0 ? e : 0.0;
}

static double
dashlet_abr_min_bitrate_reward(const xqc_player_ctx_t *player)
{
    const xqc_abr_ctx_t *abr = player ? player->abr : NULL;
    if (!abr || abr->bitrate_nums <= 0) return 0.0;

    int n = abr->bitrate_nums;
    if (n > MAX_BITRATES) n = MAX_BITRATES;

    double min_mbps = 0.0;
    for (int i = 0; i < n; ++i) {
        if (abr->bitrates[i] <= 0.0) continue;
        double mbps = abr->bitrates[i] / 1000.0;
        if (min_mbps <= 0.0 || mbps < min_mbps) {
            min_mbps = mbps;
        }
    }
    if (min_mbps <= 0.0) return 0.0;

    double chunk_duration_s = dashlet_abr_chunk_duration_s(player, NULL);
    double norm_duration_s = XQC_NORM_DURATION > 0 ? XQC_NORM_DURATION
                                                   : chunk_duration_s;
    return min_mbps * chunk_duration_s / norm_duration_s;
}

static double
dashlet_abr_danger_threshold(const xqc_player_ctx_t *player)
{
    const xqc_abr_ctx_t *abr = player ? player->abr : NULL;
    double rebuf_penalty = xqc_abr_max_bitrate_mbps(
        abr ? abr->bitrates : NULL,
        abr ? abr->bitrate_nums : 0,
        1.0);

    double min_reward = dashlet_abr_min_bitrate_reward(player);
    if (min_reward > DASHLET_ABR_EPS) {
        return min_reward / rebuf_penalty;
    }
    return 1.0 / rebuf_penalty;
}

static double
dashlet_abr_request_danger_score(
    const dashlet_abr_grid_t *grid,
    const xqc_player_ctx_t *player,
    const xqc_request_state_t *req,
    const double start_pdf[VIDEO_SIZE][DASHLET_ABR_MAX_GRID],
    double danger_s)
{
    if (!grid || !player || !req) return 0.0;
    if (req->video_index < 0 || req->video_index >= VIDEO_SIZE) return 0.0;

    xqc_video_ctx_t *video = player->videos[req->video_index];
    if (!video || !video->switch_model) return 0.0;

    double chunk_duration_s = dashlet_abr_chunk_duration_s(player, req);
    double chunk_start_s = (double)req->chunk_index * chunk_duration_s;
    double pdf[DASHLET_ABR_MAX_GRID];
    dashlet_abr_pdf_zero(pdf, grid->n);

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (req->video_index == curr) {
        double tau = fmax(video->wall_ts, 0.0);
        double S_tau = dashlet_abr_survival(video, tau);
        if (S_tau < 1e-12) return 0.0;

        double reach = 1.0;
        if (chunk_start_s > tau + DASHLET_ABR_EPS) {
            reach = clamp01(dashlet_abr_survival(video, chunk_start_s) / S_tau);
        }

        double t_det = fmax(0.0, chunk_start_s - tau);
        int k = (int)floor(t_det / grid->dt);
        if (k < 0) k = 0;
        if (k >= grid->n) k = grid->n - 1;
        pdf[k] += reach / grid->dt;
    } else {
        double reach = dashlet_abr_survival(video, chunk_start_s);
        for (int k = 0; k < grid->n; ++k) {
            double t = (double)k * grid->dt;
            double x = t - chunk_start_s;
            if (x < 0.0) continue;

            int ix = (int)floor(x / grid->dt);
            if (ix < 0 || ix >= grid->n) continue;
            pdf[k] = start_pdf[req->video_index][ix] * reach;
        }
    }

    return dashlet_abr_expected_rebuf(grid, pdf, danger_s);
}

static int
dashlet_abr_queue_danger_flags(xqc_player_ctx_t *player,
                               const xqc_request_queue_t *q,
                               int *flags,
                               int max_flags)
{
    if (!player || !q || !q->data || !flags || max_flags <= 0) return 0;

    int n = (int)q->size;
    if (n > max_flags) n = max_flags;
    for (int i = 0; i < n; ++i) flags[i] = 0;
    if (n <= 0) return 0;

    double chunk_duration_s = dashlet_abr_chunk_duration_s(player, NULL);
    dashlet_abr_grid_t grid;
    dashlet_abr_grid_init(&grid, (double)HORIZON * chunk_duration_s);

    double start_pdf[VIDEO_SIZE][DASHLET_ABR_MAX_GRID];
    dashlet_abr_build_start_pdfs(&grid, player, start_pdf);

    double threshold = dashlet_abr_danger_threshold(player);
    int danger_cnt = 0;
    for (int i = 0; i < n; ++i) {
        size_t idx = (q->head + (size_t)i) % q->capacity;
        double score = dashlet_abr_request_danger_score(
            &grid, player, &q->data[idx], start_pdf, chunk_duration_s);
        if (score > threshold) {
            flags[i] = 1;
            danger_cnt++;
        }
    }

    return danger_cnt;
}

static size_t
dashlet_abr_chunk_bytes_from_mpd(const xqc_player_ctx_t *player,
                                 int video_index,
                                 int rep_index,
                                 int chunk_index)
{
    if (!player) return 0;
    xqc_mpd_ctx_t *mpd = xqc_player_mpd_for_video(player, video_index);
    if (!mpd || mpd->period_count <= 0 || !mpd->periods) return 0;

    const xqc_mpd_adaptation_set_t *aset =
        xqc_mpd_video_adaptation_set_const(mpd);
    if (!aset) return 0;
    rep_index = xqc_abr_action_to_video_rep(
        player, video_index, rep_index);
    if (rep_index < 0 || rep_index >= aset->representation_count) return 0;

    const xqc_mpd_representation_t *rep = &aset->representations[rep_index];
    if (!rep->ranges.chunks || chunk_index < 0
        || (size_t)chunk_index >= rep->ranges.count)
    {
        return 0;
    }

    size_t start = 0;
    size_t end = 0;
    if (sscanf(rep->ranges.chunks[chunk_index],
               "bytes=%zu-%zu", &start, &end) != 2)
    {
        return 0;
    }

    if (end < start) return 0;
    return end - start + 1;
}

static size_t
dashlet_abr_estimate_chunk_bytes(const xqc_player_ctx_t *player,
                                 const xqc_request_state_t *req,
                                 const double *bitrates_kbps,
                                 int rates_count,
                                 int rep_index)
{
    if (!req || !bitrates_kbps || rates_count <= 0) return 0;

    rep_index = xqc_abr_clamp_rep_index(rep_index, rates_count);

    size_t bytes = dashlet_abr_chunk_bytes_from_mpd(
        player, req->video_index, rep_index, req->chunk_index);
    if (bytes > 0) return bytes;

    double dur = dashlet_abr_chunk_duration_s(player, req);
    return xqc_abr_estimate_chunk_bytes(
        xqc_abr_video_action_bitrate_kbps(
            player, req->video_index, rep_index),
        dur);
}

static double
dashlet_abr_chunk_mbit(const xqc_player_ctx_t *player,
                       const xqc_request_state_t *req,
                       const double *bitrates_kbps,
                       int rates_count,
                       int rep_index)
{
    size_t bytes = dashlet_abr_estimate_chunk_bytes(
        player, req, bitrates_kbps, rates_count, rep_index);
    return (double)bytes * 8.0 / 1000000.0;
}

static int
dashlet_abr_choose_rep(const xqc_player_ctx_t *player,
                       const xqc_request_state_t *req,
                       const double *bitrates_kbps,
                       int rates_count,
                       double target_chunk_mbit,
                       int last_rep_index)
{
    int choice = 0;

    for (int i = 1; i < rates_count; ++i) {
        double chunk_mbit = dashlet_abr_chunk_mbit(
            player, req, bitrates_kbps, rates_count, i);
        if (chunk_mbit < target_chunk_mbit) {
            choice = i;
        }
    }

    /* reference dash_sv keeps the previous quality unless target reaches max. */
    if (last_rep_index >= 0 && choice != rates_count - 1) {
        choice = xqc_abr_clamp_rep_index(last_rep_index, rates_count);
    }

    return xqc_abr_clamp_rep_index(choice, rates_count);
}

static int
dashlet_abr_initial_last_rep(const xqc_player_ctx_t *player, int video_index)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return -1;
    xqc_video_ctx_t *video = player->videos[video_index];
    return video ? video->last_rep_index : -1;
}

static double
dashlet_abr_queue_duration_s(const xqc_player_ctx_t *player,
                             const xqc_request_queue_t *q)
{
    if (!q || !q->data || q->capacity == 0 || q->size == 0) return 0.0;

    double total_s = 0.0;
    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        total_s += dashlet_abr_chunk_duration_s(player, &q->data[idx]);
    }
    return total_s;
}

static void
dashlet_abr_queue_workload(const xqc_request_queue_t *q,
                           int *pending_num,
                           double *inflight_mbit)
{
    if (pending_num) *pending_num = 0;
    if (inflight_mbit) *inflight_mbit = 0.0;
    if (!q || !q->data || q->capacity == 0 || q->size == 0) return;

    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        const xqc_request_state_t *req = &q->data[idx];

        if (req->is_inflight) {
            if (inflight_mbit && req->request_size > 0) {
                *inflight_mbit += (double)req->request_size * 8.0 / 1000000.0;
            }
        } else if (pending_num) {
            (*pending_num)++;
        }
    }
}

int
xqc_abr_select_dashlet(xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 0;

    xqc_abr_ctx_t *abr = player->abr;
    xqc_request_queue_t *q = &player->request_queue;
    if (!q->data || q->capacity == 0 || q->size == 0) return 0;

    int rates_count = abr->bitrate_nums;
    if (rates_count <= 0) {
        int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
        if (curr >= 0 && curr < VIDEO_SIZE && player->videos[curr]) {
            rates_count = player->videos[curr]->rep_count;
        }
    }
    if (rates_count <= 0) return 0;
    if (rates_count > MAX_BITRATES) rates_count = MAX_BITRATES;

    double chunk_duration_s =
        player->duration > DASHLET_ABR_EPS ? player->duration : XPLAYER_DURATION;
    double lookahead_s = (double)HORIZON * chunk_duration_s;
    double bw_mbps = xqc_abr_bw_estimate(
        &abr->bw_estimator,
        MIN_BW_Mbps,
        0 /* no robust discount in reference Dashlet */,
        NULL, NULL);

    int candidate_num = (int)q->size;
    if (candidate_num <= 0) return 0;

    int pending_num = 0;
    double inflight_mbit = 0.0;
    dashlet_abr_queue_workload(q, &pending_num, &inflight_mbit);

    double queue_duration_s = dashlet_abr_queue_duration_s(player, q);
    double budget_s = fmin(lookahead_s, queue_duration_s);
    if (budget_s <= DASHLET_ABR_EPS) budget_s = chunk_duration_s;

    double total_budget_mbit = budget_s * bw_mbps;
    double pending_budget_mbit = fmax(0.0, total_budget_mbit - inflight_mbit);
    double target_chunk_mbit = pending_num > 0
                             ? pending_budget_mbit / (double)pending_num
                             : 0.0;

    int danger_flags[MAX_QUEUE_SIZE] = {0};
    int danger_cnt = dashlet_abr_queue_danger_flags(
        player, q, danger_flags, MAX_QUEUE_SIZE);

    int last_rep[VIDEO_SIZE];
    for (int v = 0; v < VIDEO_SIZE; ++v) {
        last_rep[v] = dashlet_abr_initial_last_rep(player, v);
    }

    int first_assigned = -1;
    int assigned = 0;

    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        xqc_request_state_t *req = &q->data[idx];

        int v = req->video_index;
        if (v < 0 || v >= VIDEO_SIZE) continue;

        req->duration = dashlet_abr_chunk_duration_s(player, req);

        if (req->is_inflight) {
            if (req->rep_index >= 0) {
                last_rep[v] = xqc_abr_clamp_rep_index(req->rep_index,
                                                      rates_count);
            }
            continue;
        }

        double req_target_mbit = target_chunk_mbit;
        if (i < MAX_QUEUE_SIZE && danger_flags[i]) {
            req_target_mbit *= 0.5;
        }

        int rep = dashlet_abr_choose_rep(
            player, req, abr->bitrates, rates_count,
            req_target_mbit, last_rep[v]);

        req->rep_index = rep;
        req->request_size = dashlet_abr_estimate_chunk_bytes(
            player, req, abr->bitrates, rates_count, rep);
        last_rep[v] = rep;

        if (first_assigned < 0) first_assigned = rep;
        assigned++;
    }

    if (player->downloader) {
        double target_mbps = target_chunk_mbit / fmax(chunk_duration_s, DASHLET_ABR_EPS);
        LOGI("DashletABR",
             "bw=%.3fMbps lookahead=%.3fs budget=%.3fs candidates=%d pending=%d inflight=%.3fMbit target=%.3fMbit/%.3fMbps danger=%d assigned=%d",
             bw_mbps, lookahead_s, budget_s, candidate_num,
             pending_num, inflight_mbit, target_chunk_mbit, target_mbps,
             danger_cnt, assigned);
    }

    if (first_assigned >= 0) return first_assigned;
    return xqc_abr_clamp_rep_index(
        xqc_abr_request_queue_head_rep_index(q), rates_count);
}
