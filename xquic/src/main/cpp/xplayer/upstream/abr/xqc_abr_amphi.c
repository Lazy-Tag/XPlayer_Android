#include "xqc_abr_amphi.h"

#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_request_queue.h"
#include "xqc_smdp_state.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

typedef struct xqc_amphi_bw_segment_s {
    double bw_mbps;
    double duration_s;
} xqc_amphi_bw_segment_t;

typedef struct xqc_amphi_qoe_breakdown_s {
    double qoe;
    double bitrate_reward_mbps;
    double switch_penalty;
    double rebuf_penalty;
    double ttff_penalty;
} xqc_amphi_qoe_breakdown_t;

typedef struct xqc_amphi_leave_pmf_s {
    double *pmf;
    int     n;
} xqc_amphi_leave_pmf_t;

typedef struct xqc_amphi_prestart_capacity_dist_s {
    double dt_s;
    double target_bw_mbps;
    int    n;
    double *prob;
    double *prefix_prob;
    double *prefix_time;
} xqc_amphi_prestart_capacity_dist_t;

typedef struct xqc_amphi_video_view_s {
    int valid;
    int chunk_count;
    double wall_ts;
    double buffer_s;
    const xqc_switch_model_t *model;
} xqc_amphi_video_view_t;

typedef struct xqc_amphi_playback_view_s {
    const xqc_player_ctx_t *player;
    int curr_vidx;
    double chunk_dur_s;
    double dist_dt_s;
    int strict_capacity_videos;
    xqc_amphi_video_view_t videos[VIDEO_SIZE];
} xqc_amphi_playback_view_t;

static double
xqc_amphi_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > 1e-9)) dur = XPLAYER_DURATION;
    if (!(dur > 1e-9)) dur = 1.0;
    return dur;
}

static int
xqc_amphi_rates_count_const(const xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 0;

    int rates_count = player->abr->bitrate_nums;
    if (rates_count <= 0) {
        int curr = atomic_load_explicit(&player->curr_index,
                                        memory_order_acquire);
        xqc_video_ctx_t *video =
            (curr >= 0 && curr < VIDEO_SIZE) ? player->videos[curr] : NULL;
        if (video) rates_count = video->rep_count;
    }
    if (rates_count > MAX_BITRATES) rates_count = MAX_BITRATES;
    return rates_count;
}

static int
xqc_amphi_rates_count(xqc_player_ctx_t *player)
{
    return xqc_amphi_rates_count_const(player);
}

static int
xqc_amphi_active_video_limit(const xqc_player_ctx_t *player)
{
    if (!player) return 1;
    if (!atomic_load_explicit(&player->first_chunk_completed,
                              memory_order_acquire))
    {
        return 1;
    }

    return xqc_smdp_clamp_k(player->config.smdp_k);
}

static int
xqc_amphi_collect_shared_videos(const xqc_player_ctx_t *player,
                                int videos[VIDEO_SIZE])
{
    if (!player || !videos) return 0;

    int seen[VIDEO_SIZE] = {0};
    int count = 0;
    int active_limit = xqc_amphi_active_video_limit(player);

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        xqc_video_state_t state =
            atomic_load_explicit(&video->state, memory_order_acquire);
        if (state == XQC_VIDEO_TRANSMITTING
            || (state != XQC_VIDEO_FINISH
                && xqc_video_get_inflight_chunk_index(video) >= 0))
        {
            seen[v] = 1;
            videos[count++] = v;
            if (count >= VIDEO_SIZE) return count;
        }
    }

    const xqc_request_queue_t *q = &player->request_queue;
    if (q->data && q->capacity > 0) {
        for (size_t i = 0; i < q->size && count < active_limit; ++i) {
            size_t idx = (q->head + i) % q->capacity;
            const xqc_request_state_t *req = &q->data[idx];
            int v = req->video_index;
            if (v < 0 || v >= VIDEO_SIZE || seen[v]) continue;
            if (req->is_inflight) continue;

            xqc_video_ctx_t *video = player->videos[v];
            if (!video) continue;
            if (atomic_load_explicit(&video->state, memory_order_acquire)
                == XQC_VIDEO_FINISH)
            {
                continue;
            }

            seen[v] = 1;
            videos[count++] = v;
        }
    }

    return count;
}

static int
xqc_amphi_count_shared_downloads(const xqc_player_ctx_t *player)
{
    if (!player) return 1;

    int videos[VIDEO_SIZE];
    int count = xqc_amphi_collect_shared_videos(player, videos);

    return count > 0 ? count : 1;
}

static double
xqc_amphi_total_bw_estimate_mbps(const xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return MIN_BW_Mbps;

    const xqc_abr_ctx_t *abr = player->abr;
    double raw_bw_mbps = 0.0;
    (void)xqc_abr_bw_estimate(
        &abr->bw_estimator,
        MIN_BW_Mbps,
        0,
        &raw_bw_mbps, NULL);
    return raw_bw_mbps;
}

static double
xqc_amphi_position_ratio_for_video(const xqc_player_ctx_t *player,
                                   int video_index)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) {
        return 0.0;
    }

    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    int pos = video_index - curr;
    if (pos < 0 || pos >= VIDEO_SIZE) return 0.0;
    if (!player->amphi_abr_pos_ratio_valid[pos]) return 0.0;

    double ratio = player->amphi_abr_pos_ratio_avg[pos];
    if (!isfinite(ratio) || ratio <= 0.0) return 0.0;
    if (ratio > 1.0) ratio = 1.0;
    return ratio;
}

static double
xqc_amphi_position_bw_for_video(const xqc_player_ctx_t *player,
                                int video_index,
                                double total_bw_mbps)
{
    double ratio = xqc_amphi_position_ratio_for_video(player, video_index);
    if (!(ratio > 0.0)) return 0.0;
    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;
    return total_bw_mbps * ratio;
}

static double
xqc_amphi_raw_bw_for_video(const xqc_player_ctx_t *player,
                           int video_index)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) {
        return 0.0;
    }

    if (player->amphi_abr_video_bw_valid[video_index]) {
        double bw = player->amphi_abr_video_bw_mbps[video_index];
        if (isfinite(bw) && bw > 0.0) {
            return bw;
        }
    }

    return 0.0;
}

#if XQC_AMPHI_ABR_SMOOTH_LOW_BW
static double
xqc_amphi_smooth_video_bw(double video_bw_mbps,
                          double total_bw_mbps,
                          int k)
{
    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;
    if (!isfinite(video_bw_mbps) || video_bw_mbps < 0.0) {
        video_bw_mbps = 0.0;
    }
    if (video_bw_mbps > total_bw_mbps) video_bw_mbps = total_bw_mbps;
    if (k < 1) k = 1;

    double kk = (double)k;
    double bw = 0.5 * (video_bw_mbps + total_bw_mbps / kk);
    if (!isfinite(bw) || bw <= 0.0) bw = total_bw_mbps / kk;
    if (bw < MIN_BW_Mbps) bw = MIN_BW_Mbps;
    if (bw > total_bw_mbps) bw = total_bw_mbps;
    return bw;
}
#endif

static double
xqc_amphi_base_bw_for_video(xqc_player_ctx_t *player,
                            int video_index,
                            double total_bw_mbps,
                            double fallback_bw_mbps,
                            int smooth,
                            int smooth_k)
{
    double bw = xqc_amphi_raw_bw_for_video(player, video_index);
    int has_estimate = bw > 0.0;
    if (!has_estimate) bw = fallback_bw_mbps;
    if (!(bw > MIN_BW_Mbps)) bw = MIN_BW_Mbps;
    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;
    if (bw > total_bw_mbps) bw = total_bw_mbps;

#if XQC_AMPHI_ABR_SMOOTH_LOW_BW
    if (smooth && has_estimate) {
        bw = xqc_amphi_smooth_video_bw(bw, total_bw_mbps, smooth_k);
    }
#else
    (void)smooth;
    (void)smooth_k;
#endif

    return bw;
}

static double
xqc_amphi_observed_bw_for_video(const xqc_player_ctx_t *player,
                                int video_index,
                                double total_bw_mbps)
{
    double bw = xqc_amphi_position_bw_for_video(
        player, video_index, total_bw_mbps);
    if (!(bw > 0.0) && (!player || player->amphi_abr_pos_ratio_len <= 0)) {
        bw = xqc_amphi_raw_bw_for_video(player, video_index);
    }
    if (!isfinite(bw) || bw <= 0.0) return 0.0;
    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;
    if (bw > total_bw_mbps) bw = total_bw_mbps;
    return bw;
}

static double
xqc_amphi_base_bw_for_window_video(const xqc_player_ctx_t *player,
                                   int video_index,
                                   int allocation_shift,
                                   double total_bw_mbps)
{
    int lookup_video = video_index - allocation_shift;
    return xqc_amphi_observed_bw_for_video(
        player, lookup_video, total_bw_mbps);
}

static int
xqc_amphi_video_has_request_record(const xqc_video_ctx_t *video)
{
    if (!video) return 0;
    if (video->trans_index > 0) return 1;
    if (video->last_rep_index >= 0) return 1;
    if (video->consumed_index >= 0) return 1;
    return xqc_video_get_inflight_chunk_index(video) >= 0;
}

static int
xqc_amphi_previous_rep_for_chunk(const xqc_player_ctx_t *player,
                                 const xqc_video_ctx_t *video,
                                 int video_index,
                                 int chunk_index,
                                 int fallback_rep,
                                 int rates_count)
{
    if (!video || rates_count <= 0) return -1;

    if (chunk_index > 0 && video->bitrates) {
        int prev_chunk = chunk_index - 1;
        int prev_rep = xqc_abr_video_rep_to_action(
            player, video_index, video->bitrates[prev_chunk]);
        xqc_chunk_state_t prev_state =
            xqc_video_get_chunk_state(video, prev_chunk);
        if (prev_rep >= 0 && prev_rep < rates_count
            && (xqc_chunk_state_is_inflight(prev_state)
                || xqc_chunk_state_is_playable(prev_state)
                || xqc_chunk_state_is_downloaded(prev_state)
                || prev_chunk <= video->consumed_index))
        {
            return prev_rep;
        }
    }

    if (fallback_rep >= 0 && fallback_rep < rates_count) {
        return fallback_rep;
    }
    return -1;
}

static double
xqc_amphi_video_duration_s(const xqc_video_ctx_t *video, double chunk_dur)
{
    if (!video || video->chunk_count <= 0) return 0.0;
    return (double)video->chunk_count * chunk_dur;
}

static void
xqc_amphi_prestart_capacity_dist_free(xqc_amphi_prestart_capacity_dist_t *dist)
{
    if (!dist) return;
    free(dist->prob);
    free(dist->prefix_prob);
    free(dist->prefix_time);
    memset(dist, 0, sizeof(*dist));
}

static void
xqc_amphi_leave_pmfs_free(xqc_amphi_leave_pmf_t *pmfs, int n)
{
    if (!pmfs || n <= 0) return;
    for (int i = 0; i < n; ++i) {
        free(pmfs[i].pmf);
        pmfs[i].pmf = NULL;
        pmfs[i].n = 0;
    }
}

static double
xqc_amphi_cond_leave_cdf(const xqc_switch_model_t *model,
                         double start_ts,
                         double cap_s,
                         double u_s)
{
    if (!(u_s > 0.0)) return 0.0;
    if (!(cap_s > 1e-9) || u_s >= cap_s - 1e-12) return 1.0;
    if (!model) return 0.0;

    if (start_ts < 0.0) start_ts = 0.0;
    double base = xqc_switch_model_cdf(model, start_ts);
    double denom = 1.0 - base;
    if (!(denom > 1e-12)) return 1.0;

    double val = (xqc_switch_model_cdf(model, start_ts + u_s) - base) / denom;
    if (!isfinite(val) || val < 0.0) val = 0.0;
    if (val > 1.0) val = 1.0;
    return val;
}

static int
xqc_amphi_build_leave_pmf(const xqc_switch_model_t *model,
                          double start_ts,
                          double cap_s,
                          double dt_s,
                          xqc_amphi_leave_pmf_t *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!(dt_s > 1e-9)) dt_s = XQC_ABR_START_DIST_DT_S;
    if (!isfinite(cap_s) || cap_s < 0.0) cap_s = 0.0;

    if (!(cap_s > 1e-9) || !model) {
        int idx = (cap_s > 1e-9) ? (int)floor(cap_s / dt_s) : 0;
        if (idx < 0) idx = 0;
        out->pmf = (double *)calloc((size_t)idx + 1, sizeof(double));
        if (!out->pmf) return 0;
        out->pmf[idx] = 1.0;
        out->n = idx + 1;
        return 1;
    }

    int bins = (int)ceil(cap_s / dt_s);
    if (bins < 1) bins = 1;
    out->pmf = (double *)calloc((size_t)bins, sizeof(double));
    if (!out->pmf) return 0;
    out->n = bins;

    double prev = 0.0;
    double sum = 0.0;
    for (int i = 0; i < bins; ++i) {
        double hi = (double)(i + 1) * dt_s;
        double cdf = (i == bins - 1 || hi >= cap_s - 1e-12)
                   ? 1.0
                   : xqc_amphi_cond_leave_cdf(model, start_ts, cap_s, hi);
        double mass = cdf - prev;
        if (!isfinite(mass) || mass < 0.0) mass = 0.0;
        out->pmf[i] = mass;
        sum += mass;
        prev = cdf;
    }

    if (!(sum > 1e-12)) {
        memset(out->pmf, 0, sizeof(double) * (size_t)bins);
        out->pmf[bins - 1] = 1.0;
        return 1;
    }

    for (int i = 0; i < bins; ++i) {
        out->pmf[i] /= sum;
    }
    return 1;
}

static int
xqc_amphi_prestart_capacity_dist_from_pmfs(
    const xqc_amphi_leave_pmf_t *pmfs,
    const xqc_amphi_bw_segment_t *segments,
    int segment_count,
    double dt_s,
    xqc_amphi_prestart_capacity_dist_t *dist)
{
    if (!dist || !segments || segment_count <= 0) return 0;
    memset(dist, 0, sizeof(*dist));
    if (!(dt_s > 1e-9)) dt_s = XQC_ABR_START_DIST_DT_S;

    double target_bw = segments[segment_count - 1].bw_mbps;
    if (!(target_bw > MIN_BW_Mbps)) target_bw = MIN_BW_Mbps;

    dist->prob = (double *)calloc(1, sizeof(double));
    if (!dist->prob) return 0;
    dist->prob[0] = 1.0;
    dist->n = 1;
    dist->dt_s = dt_s;
    dist->target_bw_mbps = target_bw;

    for (int i = 0; i < segment_count - 1; ++i) {
        if (!pmfs || pmfs[i].n <= 0 || !pmfs[i].pmf) return 0;

        double ratio = segments[i].bw_mbps / target_bw;
        if (!isfinite(ratio) || ratio < 0.0) ratio = 0.0;
        int max_bin = (int)ceil((double)(pmfs[i].n - 1) * ratio);
        if (max_bin < 0) max_bin = 0;

        int new_n = dist->n + max_bin + 1;
        double *next = (double *)calloc((size_t)new_n, sizeof(double));
        if (!next) return 0;

        for (int old = 0; old < dist->n; ++old) {
            double old_p = dist->prob[old];
            if (!(old_p > 0.0) || !isfinite(old_p)) continue;
            for (int j = 0; j < pmfs[i].n; ++j) {
                double p = pmfs[i].pmf[j];
                if (!(p > 0.0) || !isfinite(p)) continue;
                int add = (int)floor((double)j * ratio + 0.5);
                int idx = old + add;
                if (idx >= new_n) idx = new_n - 1;
                next[idx] += old_p * p;
            }
        }

        free(dist->prob);
        dist->prob = next;
        dist->n = new_n;
    }

    double sum = 0.0;
    for (int i = 0; i < dist->n; ++i) {
        if (!isfinite(dist->prob[i]) || dist->prob[i] < 0.0) {
            dist->prob[i] = 0.0;
        }
        sum += dist->prob[i];
    }
    if (!(sum > 1e-12)) return 0;
    for (int i = 0; i < dist->n; ++i) {
        dist->prob[i] /= sum;
    }

    dist->prefix_prob = (double *)calloc((size_t)dist->n, sizeof(double));
    dist->prefix_time = (double *)calloc((size_t)dist->n, sizeof(double));
    if (!dist->prefix_prob || !dist->prefix_time) return 0;

    double ps = 0.0;
    double ts = 0.0;
    for (int i = 0; i < dist->n; ++i) {
        double p = dist->prob[i];
        double x = (double)i * dt_s;
        ps += p;
        ts += p * x;
        dist->prefix_prob[i] = ps;
        dist->prefix_time[i] = ts;
    }

    return 1;
}

static int
xqc_amphi_clamp_video_index(int video_index)
{
    if (video_index < 0) return 0;
    if (video_index >= VIDEO_SIZE) return VIDEO_SIZE - 1;
    return video_index;
}

static double
xqc_amphi_nonnegative_s(double value)
{
    if (!isfinite(value) || value < 0.0) return 0.0;
    return value;
}

static const xqc_switch_model_t *
xqc_amphi_switch_model_for_video(const xqc_video_ctx_t *video)
{
    if (!video) return NULL;
    return video->smdp_switch_model ? video->smdp_switch_model
                                    : video->switch_model;
}

static int
xqc_amphi_clamp_horizon(int horizon, double chunk_duration_s)
{
    if (horizon < 1) horizon = 1;
    if (horizon > HORIZON) horizon = HORIZON;
    return xqc_abr_mpc_horizon_for_duration(
        chunk_duration_s, horizon);
}

static int
xqc_amphi_playback_view_init_player(xqc_amphi_playback_view_t *view,
                                    const xqc_player_ctx_t *player,
                                    double dist_dt_s,
                                    int strict_capacity_videos)
{
    if (!view || !player) return 0;
    memset(view, 0, sizeof(*view));

    view->player = player;
    view->curr_vidx = xqc_amphi_clamp_video_index(
        atomic_load_explicit(&player->curr_index, memory_order_acquire));
    view->chunk_dur_s = xqc_amphi_chunk_duration_s(player);
    view->dist_dt_s = dist_dt_s > 1e-9 ? dist_dt_s
                                       : XQC_ABR_START_DIST_DT_S;
    view->strict_capacity_videos = strict_capacity_videos;

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        xqc_amphi_video_view_t *vv = &view->videos[v];
        vv->valid = 1;
        vv->chunk_count = video->chunk_count;
        vv->wall_ts = xqc_amphi_nonnegative_s(
            v == view->curr_vidx ? video->wall_ts : 0.0);
        vv->buffer_s = xqc_amphi_nonnegative_s(video->buffered_time);
        vv->model = xqc_amphi_switch_model_for_video(video);
    }

    return 1;
}

static int
xqc_amphi_playback_view_init_smdp(xqc_amphi_playback_view_t *view,
                                  const xqc_player_ctx_t *player,
                                  const xqc_smdp_state_t *s,
                                  double dist_dt_s)
{
    if (!view || !player || !s) return 0;
    memset(view, 0, sizeof(*view));

    view->player = player;
    view->curr_vidx = xqc_amphi_clamp_video_index(s->curr_vidx);
    view->chunk_dur_s = xqc_amphi_chunk_duration_s(player);
    view->dist_dt_s = dist_dt_s > 1e-9 ? dist_dt_s
                                       : XQC_ABR_START_DIST_DT_S;
    view->strict_capacity_videos = 0;

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        xqc_amphi_video_view_t *vv = &view->videos[v];
        vv->valid = 1;
        vv->chunk_count = video->chunk_count;
        vv->wall_ts = xqc_amphi_nonnegative_s(s->wall_ts[v]);
        vv->buffer_s = xqc_amphi_nonnegative_s(s->buffer_s[v]);
        vv->model = xqc_get_switch_model(player, v);
    }

    return 1;
}

static const xqc_amphi_video_view_t *
xqc_amphi_view_video(const xqc_amphi_playback_view_t *view, int video_index)
{
    if (!view || video_index < 0 || video_index >= VIDEO_SIZE) return NULL;
    return view->videos[video_index].valid ? &view->videos[video_index] : NULL;
}

static double
xqc_amphi_view_video_duration_s(const xqc_amphi_playback_view_t *view,
                                int video_index)
{
    const xqc_amphi_video_view_t *vv =
        xqc_amphi_view_video(view, video_index);
    if (!vv || vv->chunk_count <= 0) return 0.0;
    return (double)vv->chunk_count * view->chunk_dur_s;
}

static double
xqc_amphi_view_expected_leave_delay(
    const xqc_amphi_playback_view_t *view,
    int video_index)
{
    const xqc_amphi_video_view_t *vv =
        xqc_amphi_view_video(view, video_index);
    if (!vv) return 0.0;

    double video_dur = xqc_amphi_view_video_duration_s(view, video_index);
    if (!(video_dur > 0.0)) return 0.0;

    double start_ts = xqc_amphi_nonnegative_s(vv->wall_ts);
    if (start_ts >= video_dur) return 0.0;

    if (vv->model && vv->model->total_len_s > start_ts) {
        return xqc_switch_model_expect_interval(vv->model, start_ts,
                                                vv->model->total_len_s);
    }

    return video_dur - start_ts;
}

static double
xqc_amphi_view_expected_start_delay_s(
    const xqc_amphi_playback_view_t *view,
    int target_video)
{
    if (!view) return 0.0;

    int curr = xqc_amphi_clamp_video_index(view->curr_vidx);
    target_video = xqc_amphi_clamp_video_index(target_video);
    if (target_video <= curr) return 0.0;

    double delay = 0.0;
    for (int v = curr; v < target_video; ++v) {
        delay += xqc_amphi_view_expected_leave_delay(view, v);
    }

    return xqc_amphi_nonnegative_s(delay);
}

static int
xqc_amphi_build_start_dist_view(const xqc_amphi_playback_view_t *view,
                                int target_video,
                                xqc_abr_start_dist_t *dist)
{
    if (!view || !dist) return 0;

    int curr = xqc_amphi_clamp_video_index(view->curr_vidx);
    target_video = xqc_amphi_clamp_video_index(target_video);
    if (!xqc_abr_start_dist_init_point(dist, 0.0, view->dist_dt_s)) {
        return 0;
    }
    if (target_video <= curr) {
        return xqc_abr_start_dist_finalize(dist);
    }

    for (int v = curr; v < target_video; ++v) {
        const xqc_amphi_video_view_t *vv = xqc_amphi_view_video(view, v);
        if (!vv) continue;

        double video_dur = xqc_amphi_view_video_duration_s(view, v);
        double start_ts = xqc_amphi_nonnegative_s(vv->wall_ts);
        if (!xqc_abr_start_dist_append_leave(dist, vv->model,
                                             start_ts, video_dur))
        {
            xqc_abr_start_dist_free(dist);
            return 0;
        }
    }

    return xqc_abr_start_dist_finalize(dist);
}

static int
xqc_amphi_build_prestart_capacity_dist_view(
    const xqc_amphi_playback_view_t *view,
    int target_video,
    const xqc_amphi_bw_segment_t *segments,
    int segment_count,
    xqc_amphi_prestart_capacity_dist_t *dist)
{
    if (!view || !segments || !dist || segment_count <= 0) return 0;
    memset(dist, 0, sizeof(*dist));

    int curr = xqc_amphi_clamp_video_index(view->curr_vidx);
    target_video = xqc_amphi_clamp_video_index(target_video);
    if (target_video < curr) target_video = curr;

    int distance = target_video - curr;
    if (distance + 1 != segment_count) return 0;

    xqc_amphi_leave_pmf_t pmfs[VIDEO_SIZE];
    memset(pmfs, 0, sizeof(pmfs));

    int ok = 1;
    for (int i = 0; i < distance; ++i) {
        int v = curr + i;
        const xqc_amphi_video_view_t *vv = xqc_amphi_view_video(view, v);
        if (!vv && view->strict_capacity_videos) {
            ok = 0;
            break;
        }

        double video_dur = vv ? xqc_amphi_view_video_duration_s(view, v) : 0.0;
        double start_ts = vv ? xqc_amphi_nonnegative_s(vv->wall_ts) : 0.0;
        double cap_s = video_dur - start_ts;
        if (cap_s < 0.0) cap_s = 0.0;

        if (!xqc_amphi_build_leave_pmf(vv ? vv->model : NULL,
                                       start_ts, cap_s,
                                       view->dist_dt_s, &pmfs[i]))
        {
            ok = 0;
            break;
        }
    }

    if (ok) {
        ok = xqc_amphi_prestart_capacity_dist_from_pmfs(
            pmfs, segments, segment_count, view->dist_dt_s, dist);
    }

    xqc_amphi_leave_pmfs_free(pmfs, distance);
    if (!ok) {
        xqc_amphi_prestart_capacity_dist_free(dist);
    }
    return ok;
}

static double
xqc_amphi_view_chunk_play_probability(
    const xqc_amphi_playback_view_t *view,
    int video_index,
    int chunk_index)
{
#if !XQC_AMPHI_ABR_USE_PLAY_PROB
    (void)view;
    (void)video_index;
    (void)chunk_index;
    return 1.0;
#else
    if (!view || video_index < 0 || video_index >= VIDEO_SIZE) return 1.0;
    if (chunk_index < 0) return 1.0;

    const xqc_amphi_video_view_t *vv =
        xqc_amphi_view_video(view, video_index);
    if (!vv || !vv->model) return 1.0;

    double chunk_dur = view->chunk_dur_s;
    if (!(chunk_dur > 1e-9)) chunk_dur = 1.0;

    double chunk_start_s = (double)chunk_index * chunk_dur;
    if (chunk_start_s < 0.0) chunk_start_s = 0.0;

    double p = 1.0;
    if (video_index == view->curr_vidx) {
        double ts = xqc_amphi_nonnegative_s(vv->wall_ts);
        p = chunk_start_s <= ts + 1e-12
            ? 1.0
            : xqc_switch_model_cond_survival(vv->model, chunk_start_s, ts);
    } else {
        p = xqc_switch_model_cond_survival(vv->model, chunk_start_s, 0.0);
    }

    if (!isfinite(p) || p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    return p;
#endif
}

static int
xqc_amphi_build_video_mpc_queue_view(
    const xqc_amphi_playback_view_t *view,
    int video_index,
    int start_chunk,
    int horizon,
    xqc_request_queue_t *tmp_q,
    xqc_request_state_t tmp_data[HORIZON])
{
    const xqc_amphi_video_view_t *vv =
        xqc_amphi_view_video(view, video_index);
    if (!view || !view->player || !tmp_q || !tmp_data) return 0;
    if (!vv || start_chunk < 0 || start_chunk >= vv->chunk_count) return 0;
    if (horizon <= 0) return 0;
    if (horizon > HORIZON) horizon = HORIZON;

    memset(tmp_data, 0, sizeof(xqc_request_state_t) * HORIZON);
    memset(tmp_q, 0, sizeof(*tmp_q));
    tmp_q->data = tmp_data;
    tmp_q->capacity = HORIZON;
    tmp_q->head = 0;
    tmp_q->tail = 0;
    tmp_q->size = 0;

    for (int c = start_chunk;
         c < vv->chunk_count && tmp_q->size < (size_t)horizon;
         ++c)
    {
        xqc_request_state_t req;
        memset(&req, 0, sizeof(req));
        req.video_index = video_index;
        req.chunk_index = c;
        req.rep_index = -1;
        req.duration = view->chunk_dur_s;
        req.play_prob = xqc_amphi_view_chunk_play_probability(
            view, video_index, c);
        xqc_abr_prepare_request_first_frame(view->player, &req);
        if (xqc_request_queue_enqueue(tmp_q, &req) != 0) break;
    }

    return (int)tmp_q->size;
}

static double
xqc_amphi_expected_leave_delay(const xqc_video_ctx_t *video,
                               double start_ts,
                               double chunk_dur)
{
    if (!video) return 0.0;

    double video_dur = xqc_amphi_video_duration_s(video, chunk_dur);
    if (!(video_dur > 0.0)) return 0.0;
    if (start_ts < 0.0) start_ts = 0.0;
    if (start_ts >= video_dur) return 0.0;

    const xqc_switch_model_t *model =
        video->smdp_switch_model ? video->smdp_switch_model
                                 : video->switch_model;
    if (model && model->total_len_s > start_ts) {
        return xqc_switch_model_expect_interval(model, start_ts,
                                                model->total_len_s);
    }

    return video_dur - start_ts;
}

static double
xqc_amphi_effective_prefix_bw_mbps(double raw_bw,
                                   double prefix_sum_mbps,
                                   double total_bw_mbps,
                                   double fallback_bw_mbps)
{
#if XQC_AMPHI_ABR_PREFIX_NORMALIZE
    if (prefix_sum_mbps > XQC_EPS && raw_bw > 0.0) {
        return total_bw_mbps * raw_bw / prefix_sum_mbps;
    } else if (prefix_sum_mbps > XQC_EPS) {
        return 0.0;
    }
    return fallback_bw_mbps;
#else
    if (raw_bw > 0.0) {
        return raw_bw;
    } else if (prefix_sum_mbps > XQC_EPS) {
        return 0.0;
    }
    return fallback_bw_mbps;
#endif
}

static void
xqc_amphi_log_position_bw_estimates(int curr,
                                    int target_video,
                                    int allocation_shift,
                                    double total_bw_mbps,
                                    double prefix_sum_mbps,
                                    double fallback_bw_mbps,
                                    const double prefix_bw[VIDEO_SIZE])
{
    if (!prefix_bw || curr < 0 || curr >= VIDEO_SIZE
        || target_video < curr || target_video >= VIDEO_SIZE)
    {
        return;
    }

    char line[1024];
    int off = 0;
    line[0] = '\0';

    for (int v = curr; v <= target_video && off < (int)sizeof(line) - 1; ++v) {
        int pos = v - curr;
        int lookup_video = v - allocation_shift;
        double raw_bw = prefix_bw[v];
        if (!isfinite(raw_bw) || raw_bw < 0.0) raw_bw = 0.0;

        double effective_bw = xqc_amphi_effective_prefix_bw_mbps(
            raw_bw, prefix_sum_mbps, total_bw_mbps, fallback_bw_mbps);
        if (!isfinite(effective_bw) || effective_bw < 0.0) {
            effective_bw = 0.0;
        }

        const char *sep = off == 0 ? "" : " | ";
        int written = 0;
        if (effective_bw > MIN_BW_Mbps) {
            written = snprintf(line + off, sizeof(line) - (size_t)off,
                               "%sP[%d](V[%d]<-V[%d])=%.3fMbps",
                               sep, pos, v, lookup_video, effective_bw);
        } else {
            written = snprintf(line + off, sizeof(line) - (size_t)off,
                               "%sP[%d](V[%d]<-V[%d])=%.3f->%.3fMbps",
                               sep, pos, v, lookup_video,
                               effective_bw, MIN_BW_Mbps);
        }
        if (written < 0) break;
        off += written;
        if (off >= (int)sizeof(line)) {
            off = (int)sizeof(line) - 1;
            line[off] = '\0';
            break;
        }
    }

    if (off > 0) {
        LOGI("AmphiABR",
             "pos_bw curr=%d target=%d shift=%d total=%.3fMbps sum=%.3fMbps %s",
             curr, target_video, allocation_shift, total_bw_mbps,
             prefix_sum_mbps, line);
    }
}

static int
xqc_amphi_build_bw_segments(xqc_player_ctx_t *player,
                            int target_video,
                            double total_bw_mbps,
                            int allocation_shift,
                            xqc_amphi_bw_segment_t *segments,
                            int cap)
{
    if (!player || !segments || cap <= 0) return 0;
    if (target_video < 0 || target_video >= VIDEO_SIZE) return 0;
    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;
    if (curr >= VIDEO_SIZE) curr = VIDEO_SIZE - 1;
    if (target_video < curr) target_video = curr;

    double chunk_dur = xqc_amphi_chunk_duration_s(player);
    int distance = target_video - curr;
    int n = 0;
    int streams = xqc_amphi_count_shared_downloads(player);
    if (streams < 1) streams = 1;
    double fallback_bw_mbps = total_bw_mbps / (double)streams;
    if (!(fallback_bw_mbps > MIN_BW_Mbps)) fallback_bw_mbps = MIN_BW_Mbps;
    int smooth_k = xqc_amphi_active_video_limit(player);
    if (smooth_k < 1) smooth_k = 1;

    double prefix_bw[VIDEO_SIZE] = {0.0};
    double prefix_sum_mbps = 0.0;
    for (int v = curr; v <= target_video; ++v) {
        double bw = xqc_amphi_base_bw_for_window_video(
            player, v, allocation_shift, total_bw_mbps);
        if (!isfinite(bw) || bw < 0.0) bw = 0.0;
        if (bw > total_bw_mbps) bw = total_bw_mbps;
        prefix_bw[v] = bw;
        prefix_sum_mbps += bw;
    }

#if XQC_AMPHI_ABR_SMOOTH_LOW_BW
    double smooth_threshold_mbps = total_bw_mbps / (double)smooth_k;
    if (!(smooth_threshold_mbps > MIN_BW_Mbps)) {
        smooth_threshold_mbps = MIN_BW_Mbps;
    }
    if (prefix_bw[curr] < smooth_threshold_mbps) {
        prefix_sum_mbps = 0.0;
        for (int v = curr; v <= target_video; ++v) {
            prefix_bw[v] = xqc_amphi_smooth_video_bw(
                prefix_bw[v], total_bw_mbps, smooth_k);
            prefix_sum_mbps += prefix_bw[v];
        }
    }
#endif

    for (int i = 0; i <= distance && n < cap; ++i) {
        int duration_video = curr + i;
        int bw_video = target_video - i;
        if (duration_video < 0 || duration_video >= VIDEO_SIZE) break;
        if (bw_video < 0 || bw_video >= VIDEO_SIZE) break;

        double duration_s = DBL_MAX / 4.0;
        if (i < distance) {
            xqc_video_ctx_t *video = player->videos[duration_video];
            double start_ts = (duration_video == curr && video)
                            ? video->wall_ts : 0.0;
            duration_s = xqc_amphi_expected_leave_delay(
                video, start_ts, chunk_dur);
            if (!isfinite(duration_s) || duration_s <= 1e-9) {
                duration_s = chunk_dur;
            }
        }

        segments[n].duration_s = duration_s;
        double raw_bw = prefix_bw[bw_video];
        segments[n].bw_mbps = xqc_amphi_effective_prefix_bw_mbps(
            raw_bw, prefix_sum_mbps, total_bw_mbps, fallback_bw_mbps);
        n++;
    }

    if (n <= 0) {
        segments[0].duration_s = chunk_dur;
        segments[0].bw_mbps = fmax(total_bw_mbps, MIN_BW_Mbps);
        n = 1;
        return n;
    }

    for (int i = 0; i < n; ++i) {
        if (!(segments[i].bw_mbps > MIN_BW_Mbps)) {
            segments[i].bw_mbps = MIN_BW_Mbps;
        }
    }
    xqc_amphi_log_position_bw_estimates(
        curr, target_video, allocation_shift, total_bw_mbps,
        prefix_sum_mbps, fallback_bw_mbps, prefix_bw);
    return n;
}

static const xqc_request_state_t *
xqc_amphi_q_peek_nth(const xqc_request_queue_t *q, int n)
{
    if (!q || !q->data || q->capacity == 0) return NULL;
    if (n < 0 || (size_t)n >= q->size) return NULL;
    size_t idx = (q->head + (size_t)n) % q->capacity;
    return &q->data[idx];
}

static double
xqc_amphi_request_play_prob(const xqc_request_state_t *req)
{
#if !XQC_AMPHI_ABR_USE_PLAY_PROB
    (void)req;
    return 1.0;
#else
    if (!req) return 1.0;

    double p = req->play_prob;
    if (!isfinite(p) || p < 0.0) return 1.0;
    if (p > 1.0) return 1.0;
    return p;
#endif
}

static int
xqc_amphi_mpc_sim_len(const xqc_request_queue_t *q,
                      double chunk_duration_s,
                      int max_horizon)
{
    return xqc_abr_mpc_queue_sim_len(
        q, chunk_duration_s, max_horizon);
}

static int
xqc_amphi_mpc_decision_count(const xqc_request_queue_t *q, int L)
{
    if (!q || L <= 0) return 0;

    int n = 0;
    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *req = xqc_amphi_q_peek_nth(q, i);
        if (req && !req->is_inflight) n++;
    }
    return n;
}

static int
xqc_amphi_bw_segment_at(const xqc_amphi_bw_segment_t *segments,
                        int segment_count,
                        double elapsed_s,
                        double *offset_s)
{
    if (offset_s) *offset_s = 0.0;
    if (!segments || segment_count <= 1) return 0;
    if (!(elapsed_s > 0.0)) return 0;

    double t = elapsed_s;
    for (int i = 0; i < segment_count - 1; ++i) {
        double dur = segments[i].duration_s;
        if (!(dur > 0.0)) dur = 0.0;
        if (t < dur) {
            if (offset_s) *offset_s = t;
            return i;
        }
        t -= dur;
    }

    if (offset_s) *offset_s = t;
    return segment_count - 1;
}

static double
xqc_amphi_download_time_s(double size_mbit,
                          const xqc_amphi_bw_segment_t *segments,
                          int segment_count,
                          double start_elapsed_s)
{
    if (!(size_mbit > 0.0)) return 0.0;
    if (!segments || segment_count <= 0) return 0.0;
    if (!(start_elapsed_s > 0.0)) start_elapsed_s = 0.0;

    double remaining = size_mbit;
    double elapsed = start_elapsed_s;
    double spent = 0.0;
    int guard = 0;

    while (remaining > 1e-9 && guard++ < 128) {
        double offset = 0.0;
        int seg = xqc_amphi_bw_segment_at(
            segments, segment_count, elapsed, &offset);
        if (seg < 0) seg = 0;
        if (seg >= segment_count) seg = segment_count - 1;

        double bw = segments[seg].bw_mbps;
        if (!(bw > MIN_BW_Mbps)) bw = MIN_BW_Mbps;

        double avail_s = DBL_MAX / 4.0;
        if (seg < segment_count - 1) {
            avail_s = segments[seg].duration_s - offset;
            if (!(avail_s > 1e-9)) {
                elapsed += 1e-6;
                spent += 1e-6;
                continue;
            }
        }

        double capacity_mbit = bw * avail_s;
        if (remaining <= capacity_mbit) {
            double dt = remaining / bw;
            spent += dt;
            break;
        }

        remaining -= capacity_mbit;
        elapsed += avail_s;
        spent += avail_s;
    }

    return spent;
}

static double
xqc_amphi_rebuf_delta_for_threshold(double threshold,
                                    const xqc_abr_start_dist_t *start_dist,
                                    double fallback_start_s,
                                    double *stall_threshold_s)
{
    if (!isfinite(threshold) || threshold < 0.0) threshold = 0.0;

    double old_threshold = stall_threshold_s ? *stall_threshold_s : 0.0;
    if (!isfinite(old_threshold) || old_threshold < 0.0) old_threshold = 0.0;
    if (threshold <= old_threshold + 1e-12) return 0.0;

    double old_rebuf = xqc_abr_start_dist_expected_rebuf_s(
        start_dist, old_threshold, fallback_start_s);
    double new_rebuf = xqc_abr_start_dist_expected_rebuf_s(
        start_dist, threshold, fallback_start_s);

    double delta = new_rebuf - old_rebuf;
    if (!isfinite(delta) || delta < 0.0) delta = 0.0;
    if (stall_threshold_s) *stall_threshold_s = threshold;
    return delta;
}

static double
xqc_amphi_prestart_capacity_expected_shortfall_s(
    const xqc_amphi_prestart_capacity_dist_t *dist,
    double threshold_s)
{
    if (!dist || dist->n <= 0 || !dist->prefix_prob || !dist->prefix_time) {
        return 0.0;
    }
    if (!isfinite(threshold_s) || threshold_s <= 0.0) return 0.0;

    double dt_s = dist->dt_s > 1e-9 ? dist->dt_s : XQC_ABR_START_DIST_DT_S;
    int idx = (int)floor(threshold_s / dt_s);
    if (idx < 0) return 0.0;
    if (idx >= dist->n) idx = dist->n - 1;

    double p = dist->prefix_prob[idx];
    double t = dist->prefix_time[idx];
    if (!isfinite(p) || p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    if (!isfinite(t) || t < 0.0) t = 0.0;

    double e = threshold_s * p - t;
    return (isfinite(e) && e > 0.0) ? e : 0.0;
}

static double
xqc_amphi_download_finish_expected_rebuf_s(
    const xqc_amphi_prestart_capacity_dist_t *dist,
    double nominal_finish_s,
    double playable_s)
{
    if (!isfinite(playable_s) || playable_s < 0.0) playable_s = 0.0;

    /*
     * Let S be the target start time and C be the pre-start download capacity
     * converted to target-bandwidth seconds from the same watch-time PMFs.
     * Completion after target start is max(0, nominal_finish_s - C), so S
     * cancels out and expected rebuffer is E[(nominal_finish_s - C - playable)+].
     */
    return xqc_amphi_prestart_capacity_expected_shortfall_s(
        dist, nominal_finish_s - playable_s);
}

static double
xqc_amphi_prestart_capacity_shortfall_delta(
    const xqc_amphi_prestart_capacity_dist_t *dist,
    double threshold_s,
    double *max_threshold_s)
{
    if (!isfinite(threshold_s) || threshold_s <= 0.0) return 0.0;

    double old = max_threshold_s ? *max_threshold_s : 0.0;
    if (!isfinite(old) || old < 0.0) old = 0.0;
    if (threshold_s <= old + 1e-12) return 0.0;

    double next = xqc_amphi_prestart_capacity_expected_shortfall_s(
        dist, threshold_s);
    double prev = xqc_amphi_prestart_capacity_expected_shortfall_s(
        dist, old);
    double delta = next - prev;
    if (!isfinite(delta) || delta < 0.0) delta = 0.0;
    if (max_threshold_s) *max_threshold_s = threshold_s;
    return delta;
}

static double
xqc_amphi_download_finish_rebuf_delta(
    const xqc_amphi_prestart_capacity_dist_t *dist,
    double nominal_finish_s,
    double playable_s,
    double *max_threshold_s)
{
    if (!isfinite(playable_s) || playable_s < 0.0) playable_s = 0.0;

    double threshold_s = nominal_finish_s - playable_s;
    if (!isfinite(threshold_s) || threshold_s <= 0.0) return 0.0;

    double old = max_threshold_s ? *max_threshold_s : 0.0;
    if (!isfinite(old) || old < 0.0) old = 0.0;
    if (threshold_s <= old + 1e-12) return 0.0;

    double next = xqc_amphi_download_finish_expected_rebuf_s(
        dist, nominal_finish_s, playable_s);
    double prev = xqc_amphi_prestart_capacity_expected_shortfall_s(dist, old);
    double delta = next - prev;
    if (!isfinite(delta) || delta < 0.0) delta = 0.0;
    if (max_threshold_s) *max_threshold_s = threshold_s;
    return delta;
}

static void
xqc_amphi_apply_chunk_stream_once(const xqc_request_state_t *req,
                                    double dur,
                                    double qoe_media_s,
                                    double br_mbps,
                                    double remaining_mbit,
                                    const xqc_amphi_bw_segment_t *segments,
                                    int segment_count,
                                    double *elapsed_s,
                                    double *playable_s,
                                    const xqc_abr_start_dist_t *start_dist,
                                    double start_time_s,
                                    double *stall_threshold_s,
                                    double *stall_delta_out,
                                    double *startup_delta_out)
{
    if (!req || !elapsed_s || !playable_s) return;
    if (!(dur > 1e-9)) return;
    if (!(qoe_media_s > 1e-9)) return;
    if (qoe_media_s > dur) qoe_media_s = dur;
    if (!(remaining_mbit > 0.0)) remaining_mbit = 0.0;

    double start_s = *elapsed_s;

    double total_bits = br_mbps * dur * 1000000.0;
    double remain_bits = remaining_mbit * 1000000.0;
    if (!(total_bits > remain_bits)) total_bits = remain_bits;
    if (!(total_bits > 1e-9)) {
        *elapsed_s = start_s;
        return;
    }

    double done_bits = req->is_inflight ? total_bits - remain_bits : 0.0;
    if (!isfinite(done_bits) || done_bits < 0.0) done_bits = 0.0;
    if (done_bits > total_bits) done_bits = total_bits;

    double visible = xqc_abr_chunk_visible_duration_s(
        done_bits, total_bits, dur);
    if (visible > dur) visible = dur;

    if (req->chunk_index == 0 && !req->first_frame_ready
        && visible <= 1e-9 && remain_bits > 1e-9)
    {
        double first_bits = req->first_frame_request_size > 0
            ? done_bits + 8.0 * (double)req->first_frame_request_size
            : xqc_abr_first_frame_bits(total_bits, dur);
        if (first_bits > total_bits) first_bits = total_bits;
        if (first_bits > done_bits + 1e-9) {
            double first_mbit = (first_bits - done_bits) / 1000000.0;
            double first_time = xqc_amphi_download_time_s(
                first_mbit, segments, segment_count, start_s);
            if (!isfinite(first_time) || first_time < 0.0) first_time = 0.0;
            double startup_threshold = start_s + first_time - *playable_s;
            double delta = xqc_amphi_rebuf_delta_for_threshold(
                startup_threshold, start_dist, start_time_s,
                stall_threshold_s);
            if (stall_delta_out) *stall_delta_out += delta;
            if (startup_delta_out) *startup_delta_out += delta;
        }
    }

    double downloaded_media_s = visible;
    double transferred_bits = done_bits;
    double commit_elapsed_s = start_s;
    while (downloaded_media_s < dur - 1e-9
           && downloaded_media_s < qoe_media_s - 1e-9)
    {
        double commit_buffer_s = 0.0;
        double commit_media_s = xqc_abr_mpc_next_buffer_checkpoint_s(
            downloaded_media_s, dur, &commit_buffer_s);
        if (!(commit_media_s > downloaded_media_s + 1e-9)) break;

        double commit_bits = commit_media_s >= dur - 1e-9
                           ? total_bits
                           : total_bits * commit_media_s / dur;
        if (commit_bits < transferred_bits) commit_bits = transferred_bits;
        double commit_mbit = (commit_bits - transferred_bits) / 1000000.0;
        double commit_time_s = xqc_amphi_download_time_s(
            commit_mbit, segments, segment_count, commit_elapsed_s);
        if (!isfinite(commit_time_s) || commit_time_s < 0.0) {
            commit_time_s = 0.0;
        }
        commit_elapsed_s += commit_time_s;

        double threshold_s = commit_elapsed_s - *playable_s;
        double delta = xqc_amphi_rebuf_delta_for_threshold(
            threshold_s, start_dist, start_time_s, stall_threshold_s);
        if (stall_delta_out) *stall_delta_out += delta;

        *playable_s += commit_buffer_s;
        downloaded_media_s = commit_media_s;
        transferred_bits = commit_bits;
    }

    *elapsed_s = commit_elapsed_s;
}

static void
xqc_amphi_apply_chunk_stream_capacity(const xqc_request_state_t *req,
                                        double dur,
                                        double qoe_media_s,
                                        double br_mbps,
                                        double remaining_mbit,
                                        double target_bw_mbps,
                                        double *cumulative_mbit,
                                        double *playable_s,
                                        const xqc_amphi_prestart_capacity_dist_t *dist,
                                        double *max_threshold_s,
                                        double *stall_delta_out,
                                        double *startup_delta_out)
{
    if (!req || !cumulative_mbit || !playable_s || !dist) return;
    if (!(dur > 1e-9)) return;
    if (!(qoe_media_s > 1e-9)) return;
    if (qoe_media_s > dur) qoe_media_s = dur;
    if (!(target_bw_mbps > MIN_BW_Mbps)) target_bw_mbps = MIN_BW_Mbps;
    if (!(remaining_mbit > 0.0)) remaining_mbit = 0.0;

    double total_bits = br_mbps * dur * 1000000.0;
    double remain_bits = remaining_mbit * 1000000.0;
    if (!(total_bits > remain_bits)) total_bits = remain_bits;
    if (!(total_bits > 1e-9)) return;

    double done_bits = req->is_inflight ? total_bits - remain_bits : 0.0;
    if (!isfinite(done_bits) || done_bits < 0.0) done_bits = 0.0;
    if (done_bits > total_bits) done_bits = total_bits;

    double visible = xqc_abr_chunk_visible_duration_s(
        done_bits, total_bits, dur);
    if (visible > dur) visible = dur;

    if (req->chunk_index == 0 && !req->first_frame_ready
        && visible <= 1e-9 && remain_bits > 1e-9)
    {
        double first_bits = req->first_frame_request_size > 0
            ? done_bits + 8.0 * (double)req->first_frame_request_size
            : xqc_abr_first_frame_bits(total_bits, dur);
        if (first_bits > total_bits) first_bits = total_bits;
        if (first_bits > done_bits + 1e-9) {
            double nominal_finish_s =
                (*cumulative_mbit + (first_bits - done_bits) / 1000000.0)
                / target_bw_mbps;
            double delta = xqc_amphi_download_finish_rebuf_delta(
                dist, nominal_finish_s, *playable_s, max_threshold_s);
            if (stall_delta_out) *stall_delta_out += delta;
            if (startup_delta_out) *startup_delta_out += delta;
        }
    }

    double downloaded_media_s = visible;
    double transferred_mbit = 0.0;
    while (downloaded_media_s < dur - 1e-9
           && downloaded_media_s < qoe_media_s - 1e-9)
    {
        double commit_buffer_s = 0.0;
        double commit_media_s = xqc_abr_mpc_next_buffer_checkpoint_s(
            downloaded_media_s, dur, &commit_buffer_s);
        if (!(commit_media_s > downloaded_media_s + 1e-9)) break;

        double commit_bits = commit_media_s >= dur - 1e-9
                           ? total_bits
                           : total_bits * commit_media_s / dur;
        if (commit_bits < done_bits) commit_bits = done_bits;
        double nominal_finish_s =
            (*cumulative_mbit + (commit_bits - done_bits) / 1000000.0)
            / target_bw_mbps;
        double threshold_s = nominal_finish_s - *playable_s;
        double delta = xqc_amphi_prestart_capacity_shortfall_delta(
            dist, threshold_s, max_threshold_s);
        if (stall_delta_out) *stall_delta_out += delta;

        *playable_s += commit_buffer_s;
        downloaded_media_s = commit_media_s;
        transferred_mbit = (commit_bits - done_bits) / 1000000.0;
    }

    *cumulative_mbit += transferred_mbit;
}

static double
xqc_amphi_eval_mpc_qoe_once(const xqc_player_ctx_t *player,
                            const int *seq,
                            int decision_count,
                            int rates_count,
                            int last_quality_idx,
                            const xqc_request_queue_t *q,
                            int L,
                            const xqc_amphi_bw_segment_t *bw_segments,
                            int bw_segment_count,
                            double playable_buffer_s,
                            double start_time_s,
                            const xqc_abr_start_dist_t *start_dist,
                            double rebuf_penalty,
                            double smooth_penalty,
                            double chunk_duration_s,
                            xqc_amphi_qoe_breakdown_t *breakdown)
{
    const double invalid_qoe = -DBL_MAX / 4.0;
    if (breakdown) {
        memset(breakdown, 0, sizeof(*breakdown));
        breakdown->qoe = invalid_qoe;
    }
    if (!seq || rates_count <= 0 || !q || L <= 0) {
        return invalid_qoe;
    }
    if (!bw_segments || bw_segment_count <= 0) return invalid_qoe;
    if (!(playable_buffer_s > 0.0)) playable_buffer_s = 0.0;
    if (!(start_time_s > 0.0)) start_time_s = 0.0;

    const xqc_amphi_bw_segment_t *sim_segments = bw_segments;
    const xqc_abr_start_dist_t *sim_start_dist = start_dist;
    double sim_start_time_s = start_time_s;

    double playable = playable_buffer_s;
    double elapsed_s = 0.0;
    double stall_threshold = 0.0;
    double rebuf_cost = 0.0;
    double ttff_cost = 0.0;
    double sum_br_mbps = 0.0;
    double smooth_mbps = 0.0;
    double evaluated_media_s = 0.0;
    int has_prev = last_quality_idx >= 0 && last_quality_idx < rates_count;
    const xqc_request_state_t *first_req = xqc_amphi_q_peek_nth(q, 0);
    int previous_video = first_req ? first_req->video_index : 0;
    int previous_local_rep = has_prev
        ? xqc_abr_action_to_video_rep(
            player, previous_video, last_quality_idx)
        : -1;
    double prev_br_mbps = has_prev
        ? xqc_abr_video_rep_bitrate_kbps(
            player, previous_video, previous_local_rep) / 1000.0
        : 0.0;

    int seq_pos = 0;
    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *req = xqc_amphi_q_peek_nth(q, i);
        if (!req) continue;
        double dur = req->duration > 1e-9 ? req->duration : chunk_duration_s;
        double qoe_media_s = req->is_inflight
            ? dur
            : xqc_abr_mpc_qoe_media_duration_s(evaluated_media_s, dur);
        if (!(qoe_media_s > 1e-9)) break;
        int local_rep = 0;
        double size_mbit = 0.0;
        if (req->is_inflight) {
            int action = xqc_abr_clamp_rep_index(
                req->rep_index, rates_count);
            local_rep = xqc_abr_action_to_video_rep(
                player, req->video_index, action);
            size_mbit = (double)req->request_size * 8.0 / 1000000.0;
        } else {
            if (seq_pos >= decision_count) return invalid_qoe;
            int reps = xqc_abr_video_rep_count(player, req->video_index);
            if (reps <= 0) return invalid_qoe;
            local_rep = xqc_abr_clamp_rep_index(
                seq[seq_pos++], reps);
            size_mbit = (double)xqc_abr_video_rep_chunk_bytes(
                player, req->video_index, req->chunk_index, local_rep, dur)
                * 8.0 / 1000000.0;
        }

        double br_mbps = xqc_abr_video_rep_bitrate_kbps(
            player, req->video_index, local_rep) / 1000.0;
        double stall_delta = 0.0;
        double startup_delta = 0.0;

        xqc_amphi_apply_chunk_stream_once(
            req, dur, qoe_media_s, br_mbps, size_mbit, sim_segments,
            bw_segment_count, &elapsed_s, &playable, sim_start_dist,
            sim_start_time_s, &stall_threshold, &stall_delta,
            &startup_delta);

        double p = xqc_amphi_request_play_prob(req);
        double video_rebuf_penalty = xqc_abr_video_max_bitrate_mbps(
            player, req->video_index, rebuf_penalty);
        rebuf_cost += video_rebuf_penalty * p * stall_delta;
        ttff_cost += video_rebuf_penalty * p * startup_delta;
        sum_br_mbps += xqc_abr_bitrate_reward_mbps(
            br_mbps, p * qoe_media_s);
        if (has_prev) {
            smooth_mbps += p * xqc_abr_switch_penalty_mbps(
                br_mbps - prev_br_mbps);
        }
        prev_br_mbps = br_mbps;
        has_prev = 1;
        if (!req->is_inflight) evaluated_media_s += qoe_media_s;
    }

    double rebuf_pen = rebuf_cost;
    double ttff_pen = ttff_cost;
    double switch_pen = smooth_penalty * smooth_mbps;
    double qoe = sum_br_mbps - rebuf_pen - ttff_pen - switch_pen;

    if (breakdown) {
        breakdown->qoe = qoe;
        breakdown->bitrate_reward_mbps = sum_br_mbps;
        breakdown->switch_penalty = switch_pen;
        breakdown->rebuf_penalty = rebuf_pen;
        breakdown->ttff_penalty = ttff_pen;
    }

    return qoe;
}

static double
xqc_amphi_eval_mpc_qoe_capacity(const xqc_player_ctx_t *player,
                                const int *seq,
                                int decision_count,
                                int rates_count,
                                int last_quality_idx,
                                const xqc_request_queue_t *q,
                                int L,
                                const xqc_amphi_prestart_capacity_dist_t *dist,
                                double playable_buffer_s,
                                double rebuf_penalty,
                                double smooth_penalty,
                                double chunk_duration_s,
                                xqc_amphi_qoe_breakdown_t *breakdown)
{
    const double invalid_qoe = -DBL_MAX / 4.0;
    if (breakdown) {
        memset(breakdown, 0, sizeof(*breakdown));
        breakdown->qoe = invalid_qoe;
    }
    if (!seq || rates_count <= 0 || !q || L <= 0
        || !dist || dist->n <= 0 || !dist->prefix_prob
        || !dist->prefix_time)
    {
        return invalid_qoe;
    }
    double target_bw = dist->target_bw_mbps;
    if (!(target_bw > MIN_BW_Mbps)) target_bw = MIN_BW_Mbps;

    double playable = playable_buffer_s > 0.0 ? playable_buffer_s : 0.0;
    double cumulative_mbit = 0.0;
    double max_threshold_s = 0.0;
    double rebuf_cost = 0.0;
    double ttff_cost = 0.0;
    double sum_br_mbps = 0.0;
    double smooth_mbps = 0.0;
    double evaluated_media_s = 0.0;
    int has_prev = last_quality_idx >= 0 && last_quality_idx < rates_count;
    const xqc_request_state_t *first_req = xqc_amphi_q_peek_nth(q, 0);
    int previous_video = first_req ? first_req->video_index : 0;
    int previous_local_rep = has_prev
        ? xqc_abr_action_to_video_rep(
            player, previous_video, last_quality_idx)
        : -1;
    double prev_br_mbps = has_prev
        ? xqc_abr_video_rep_bitrate_kbps(
            player, previous_video, previous_local_rep) / 1000.0
        : 0.0;
    int seq_pos = 0;

    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *req = xqc_amphi_q_peek_nth(q, i);
        if (!req) continue;
        double dur = req->duration > 1e-9 ? req->duration
                                          : chunk_duration_s;
        double qoe_media_s = req->is_inflight
            ? dur
            : xqc_abr_mpc_qoe_media_duration_s(evaluated_media_s, dur);
        if (!(qoe_media_s > 1e-9)) break;
        int local_rep = 0;
        double size_mbit = 0.0;
        if (req->is_inflight) {
            int action = xqc_abr_clamp_rep_index(
                req->rep_index, rates_count);
            local_rep = xqc_abr_action_to_video_rep(
                player, req->video_index, action);
            size_mbit = (double)req->request_size * 8.0 / 1000000.0;
        } else {
            if (seq_pos >= decision_count) return invalid_qoe;
            int reps = xqc_abr_video_rep_count(player, req->video_index);
            if (reps <= 0) return invalid_qoe;
            local_rep = xqc_abr_clamp_rep_index(
                seq[seq_pos++], reps);
            size_mbit = (double)xqc_abr_video_rep_chunk_bytes(
                player, req->video_index, req->chunk_index, local_rep, dur)
                * 8.0 / 1000000.0;
        }

        double br_mbps = xqc_abr_video_rep_bitrate_kbps(
            player, req->video_index, local_rep) / 1000.0;
        double stall_delta = 0.0;
        double startup_delta = 0.0;

        xqc_amphi_apply_chunk_stream_capacity(
            req, dur, qoe_media_s, br_mbps, size_mbit, target_bw,
            &cumulative_mbit, &playable, dist, &max_threshold_s,
            &stall_delta, &startup_delta);

        double p = xqc_amphi_request_play_prob(req);
        double video_rebuf_penalty = xqc_abr_video_max_bitrate_mbps(
            player, req->video_index, rebuf_penalty);
        rebuf_cost += video_rebuf_penalty * p * stall_delta;
        ttff_cost += video_rebuf_penalty * p * startup_delta;
        sum_br_mbps += xqc_abr_bitrate_reward_mbps(
            br_mbps, p * qoe_media_s);
        if (has_prev) {
            smooth_mbps += p * xqc_abr_switch_penalty_mbps(
                br_mbps - prev_br_mbps);
        }
        prev_br_mbps = br_mbps;
        has_prev = 1;
        if (!req->is_inflight) evaluated_media_s += qoe_media_s;
    }

    double rebuf_pen = rebuf_cost;
    double ttff_pen = ttff_cost;
    double switch_pen = smooth_penalty * smooth_mbps;
    double qoe = sum_br_mbps - rebuf_pen - ttff_pen - switch_pen;

    if (breakdown) {
        breakdown->qoe = qoe;
        breakdown->bitrate_reward_mbps = sum_br_mbps;
        breakdown->switch_penalty = switch_pen;
        breakdown->rebuf_penalty = rebuf_pen;
        breakdown->ttff_penalty = ttff_pen;
    }

    return qoe;
}

static double
xqc_amphi_eval_mpc_qoe(const xqc_player_ctx_t *player,
                       const int *seq,
                       int decision_count,
                       int rates_count,
                       int last_quality_idx,
                       const xqc_request_queue_t *q,
                       int L,
                       const xqc_amphi_bw_segment_t *bw_segments,
                       int bw_segment_count,
                       const xqc_amphi_prestart_capacity_dist_t *capacity_dist,
                       double playable_buffer_s,
                       double start_time_s,
                       const xqc_abr_start_dist_t *start_dist,
                       double rebuf_penalty,
                       double smooth_penalty,
                       double chunk_duration_s,
                       xqc_amphi_qoe_breakdown_t *breakdown)
{
    if (capacity_dist && capacity_dist->n > 0
        && capacity_dist->prefix_prob && capacity_dist->prefix_time)
    {
        return xqc_amphi_eval_mpc_qoe_capacity(
            player, seq, decision_count, rates_count, last_quality_idx,
            q, L, capacity_dist, playable_buffer_s, rebuf_penalty,
            smooth_penalty, chunk_duration_s, breakdown);
    }

    return xqc_amphi_eval_mpc_qoe_once(
        player, seq, decision_count, rates_count, last_quality_idx,
        q, L, bw_segments, bw_segment_count, playable_buffer_s,
        start_time_s, start_dist, rebuf_penalty, smooth_penalty,
        chunk_duration_s, breakdown);
}

static void
xqc_amphi_fill_mpc_queue(const xqc_player_ctx_t *player,
                         xqc_request_queue_t *q,
                         const int *best_seq,
                         int L,
                         double chunk_duration_s)
{
    if (!q || !q->data || !best_seq || L <= 0) return;

    int seq_pos = 0;
    for (int i = 0; i < L && (size_t)i < q->size; ++i) {
        size_t idx = (q->head + (size_t)i) % q->capacity;
        xqc_request_state_t *req = &q->data[idx];
        if (req->is_inflight) {
            req->duration = chunk_duration_s;
            continue;
        }

        int reps = xqc_abr_video_rep_count(player, req->video_index);
        if (reps <= 0) return;
        int local_rep = xqc_abr_clamp_rep_index(
            best_seq[seq_pos++], reps);
        int action = xqc_abr_video_rep_to_action(
            player, req->video_index, local_rep);
        req->duration = chunk_duration_s;
        req->rep_index = action;
        req->request_size = xqc_abr_video_rep_chunk_bytes(
            player, req->video_index, req->chunk_index, local_rep,
            chunk_duration_s);
        xqc_abr_prepare_request_first_frame(player, req);
    }
}

static void
xqc_amphi_format_mpc_sequence(const xqc_player_ctx_t *player,
                              const xqc_request_queue_t *q,
                              int L,
                              const int *seq,
                              int decision_count,
                              int rates_count,
                              char *seq_buf,
                              size_t seq_buf_size)
{
    if (!seq_buf || seq_buf_size == 0) return;
    seq_buf[0] = '\0';
    if (!q || !seq || rates_count <= 0) return;
    if (L <= 0 || decision_count <= 0) return;

    int off = 0;
    int seq_pos = 0;
    for (int i = 0; i < L && off < (int)seq_buf_size - 1; ++i) {
        const xqc_request_state_t *req = xqc_amphi_q_peek_nth(q, i);
        if (!req) continue;

        if (!req->is_inflight && seq_pos >= decision_count) break;

        int reps = xqc_abr_video_rep_count(player, req->video_index);
        if (reps <= 0) break;
        int action = 0;
        int local_rep = 0;
        if (req->is_inflight) {
            action = xqc_abr_clamp_rep_index(req->rep_index, rates_count);
            local_rep = xqc_abr_action_to_video_rep(
                player, req->video_index, action);
        } else {
            local_rep = xqc_abr_clamp_rep_index(seq[seq_pos++], reps);
            action = xqc_abr_video_rep_to_action(
                player, req->video_index, local_rep);
        }
        double br_mbps = xqc_abr_video_rep_bitrate_kbps(
            player, req->video_index, local_rep) / 1000.0;

        const char *sep = off == 0 ? "" : " ";
        int n = snprintf(seq_buf + off, seq_buf_size - (size_t)off,
                         "%s(v=%d,c=%d)%sa%d/r%d/%.3fMbps",
                         sep, req->video_index, req->chunk_index,
                         req->is_inflight ? "*" : "=", action, local_rep,
                         br_mbps);
        if (n < 0) break;
        off += n;
    }
}

static void
xqc_amphi_log_enum_mpc_qoe(const xqc_player_ctx_t *player,
                           const xqc_request_queue_t *q,
                           int L,
                           const int *seq,
                           int decision_count,
                           int rates_count,
                           const xqc_amphi_qoe_breakdown_t *bd)
{
    if (!bd || !isfinite(bd->qoe)) return;

    char seq_buf[512];
    xqc_amphi_format_mpc_sequence(
        player, q, L, seq, decision_count, rates_count,
        seq_buf, sizeof(seq_buf));

    LOGI("AmphiABR",
         "enum qoe=%.6f reward=%.6f switch_pen=%.6f rebuf_pen=%.6f ttff_pen=%.6f seq=[%s]",
         bd->qoe, bd->bitrate_reward_mbps, bd->switch_penalty,
         bd->rebuf_penalty, bd->ttff_penalty, seq_buf);
}

static void
xqc_amphi_log_best_mpc_sequence(const xqc_player_ctx_t *player,
                                const xqc_request_queue_t *q,
                                int L,
                                const int *best_seq,
                                int decision_count,
                                int rates_count,
                                double best_qoe)
{
    if (!q || !best_seq || rates_count <= 0) return;
    if (L <= 0 || decision_count <= 0) return;

    char seq_buf[512];
    xqc_amphi_format_mpc_sequence(
        player, q, L, best_seq, decision_count, rates_count,
        seq_buf, sizeof(seq_buf));

    LOGI("AmphiABR", "best_qoe=%.6f seq=[%s]", best_qoe, seq_buf);
}

static int
xqc_amphi_select_mpc_quality(const xqc_player_ctx_t *player,
                             int rates_count,
                             int last_quality_idx,
                             const xqc_amphi_bw_segment_t *bw_segments,
                             int bw_segment_count,
                             int horizon,
                             double rebuf_penalty,
                             double smooth_penalty,
                             double playable_buffer_s,
                             double start_time_s,
                             const xqc_abr_start_dist_t *start_dist,
                             const xqc_amphi_prestart_capacity_dist_t *capacity_dist,
                             double chunk_duration_s,
                             xqc_request_queue_t *q,
                             int log_best)
{
    if (rates_count <= 0 || !q || q->size == 0) {
        return 0;
    }
    if (!bw_segments || bw_segment_count <= 0) return 0;

    if (horizon > HORIZON) horizon = HORIZON;
    horizon = xqc_abr_mpc_horizon_for_duration(
        chunk_duration_s, horizon);
    if (horizon <= 0) return 0;

    int L = xqc_amphi_mpc_sim_len(
        q, chunk_duration_s, horizon);
    if (L <= 0) return 0;
    int decision_count = xqc_amphi_mpc_decision_count(q, L);
    if (decision_count <= 0 || decision_count > HORIZON) return 0;

    if (last_quality_idx < 0 || last_quality_idx >= rates_count) {
        last_quality_idx = -1;
    }

    int seq[HORIZON] = {0};
    int best_seq[HORIZON] = {0};
    int rep_counts[HORIZON] = {0};
    if (xqc_abr_request_queue_local_rep_counts(
            player, q, L, rep_counts, HORIZON) != decision_count)
    {
        return 0;
    }
    double best_qoe = -DBL_MAX;
    int done = 0;

    while (!done) {
        xqc_amphi_qoe_breakdown_t bd;
        double qoe = xqc_amphi_eval_mpc_qoe(
            player, seq, decision_count, rates_count,
            last_quality_idx, q, L,
            bw_segments, bw_segment_count,
            capacity_dist,
            playable_buffer_s, start_time_s,
            start_dist,
            rebuf_penalty, smooth_penalty, chunk_duration_s,
            &bd);
        if (log_best && XQC_AMPHI_ABR_LOG_ENUM_QOE) {
            xqc_amphi_log_enum_mpc_qoe(
                player, q, L, seq, decision_count, rates_count, &bd);
        }
        if (qoe > best_qoe) {
            best_qoe = qoe;
            memcpy(best_seq, seq, sizeof(int) * (size_t)decision_count);
        }

        int pos = decision_count - 1;
        while (pos >= 0) {
            seq[pos]++;
            if (seq[pos] < rep_counts[pos]) break;
            seq[pos] = 0;
            pos--;
        }
        if (pos < 0) done = 1;
    }

    xqc_amphi_fill_mpc_queue(
        player, q, best_seq, L, chunk_duration_s);
    if (log_best) {
        xqc_amphi_log_best_mpc_sequence(
            player, q, L, best_seq, decision_count, rates_count, best_qoe);
    }
    return xqc_abr_clamp_rep_index(
        xqc_abr_request_queue_head_rep_index(q), rates_count);
}

static double
xqc_amphi_smdp_fair_bw_mbps(const xqc_player_ctx_t *player,
                            double B_total_bps)
{
    if (!(B_total_bps > 0.0) || !isfinite(B_total_bps)) {
        return MIN_BW_Mbps;
    }

    int streams = xqc_amphi_count_shared_downloads(player);
    if (streams < 1) streams = 1;
    double bw = B_total_bps * XQC_BPS_TO_Mbps / (double)streams;
    if (!isfinite(bw) || bw < MIN_BW_Mbps) bw = MIN_BW_Mbps;
    return bw;
}

static int
xqc_amphi_smdp_previous_rep_for_chunk(const xqc_smdp_state_t *s,
                                      int video_index,
                                      int chunk_index,
                                      int fallback_rep,
                                      int rates_count)
{
    if (!s || rates_count <= 0) return -1;

    if (chunk_index > 0) {
        int prev_chunk = chunk_index - 1;
        int k = xqc_smdp_clamp_k(s->k);
        for (int i = 0; i < k; ++i) {
            const xqc_inflight_t *a = &s->a[i];
            if (a->valid && a->video_index == video_index
                && a->chunk_index == prev_chunk
                && a->rep_index >= 0 && a->rep_index < rates_count)
            {
                return a->rep_index;
            }
        }
    }

    if (fallback_rep >= 0 && fallback_rep < rates_count) {
        return fallback_rep;
    }
    return -1;
}

static int
xqc_amphi_smdp_build_bw_segments(const xqc_amphi_playback_view_t *view,
                                 int target_video,
                                 double B_total_bps,
                                 xqc_amphi_bw_segment_t *segments,
                                 int cap)
{
    if (!view || !view->player || !segments || cap <= 0) {
        return 0;
    }
    if (target_video < 0 || target_video >= VIDEO_SIZE) return 0;
    if (!(B_total_bps > 0.0) || !isfinite(B_total_bps)) {
        B_total_bps = MIN_BW_Mbps * XQC_Mbps_TO_BPS;
    }

    int curr = xqc_amphi_clamp_video_index(view->curr_vidx);
    if (target_video < curr) target_video = curr;

    double chunk_dur = view->chunk_dur_s;
    int distance = target_video - curr;
    int n = 0;
    double total_bw_mbps = B_total_bps * XQC_BPS_TO_Mbps;
    if (!(total_bw_mbps > MIN_BW_Mbps) || !isfinite(total_bw_mbps)) {
        total_bw_mbps = MIN_BW_Mbps;
    }

    double prefix_bw[VIDEO_SIZE] = {0.0};
    double prefix_sum_mbps = 0.0;
    for (int v = curr; v <= target_video; ++v) {
        double bw = xqc_amphi_base_bw_for_window_video(
            view->player, v, 0, total_bw_mbps);
        if (!isfinite(bw) || bw < 0.0) bw = 0.0;
        if (bw > total_bw_mbps) bw = total_bw_mbps;
        prefix_bw[v] = bw;
        prefix_sum_mbps += bw;
    }

#if XQC_AMPHI_ABR_SMOOTH_LOW_BW
    int smooth_k = xqc_amphi_active_video_limit(view->player);
    if (smooth_k < 1) smooth_k = 1;
    double smooth_threshold_mbps = total_bw_mbps / (double)smooth_k;
    if (!(smooth_threshold_mbps > MIN_BW_Mbps)) {
        smooth_threshold_mbps = MIN_BW_Mbps;
    }
    if (prefix_bw[curr] < smooth_threshold_mbps) {
        prefix_sum_mbps = 0.0;
        for (int v = curr; v <= target_video; ++v) {
            prefix_bw[v] = xqc_amphi_smooth_video_bw(
                prefix_bw[v], total_bw_mbps, smooth_k);
            prefix_sum_mbps += prefix_bw[v];
        }
    }
#endif

    double fallback_bw_mbps = xqc_amphi_smdp_fair_bw_mbps(
        view->player, B_total_bps);

    for (int i = 0; i <= distance && n < cap; ++i) {
        int duration_video = curr + i;
        int bw_video = target_video - i;
        if (duration_video < 0 || duration_video >= VIDEO_SIZE) break;
        if (bw_video < 0 || bw_video >= VIDEO_SIZE) break;

        double duration_s = DBL_MAX / 4.0;
        if (i < distance) {
            duration_s = xqc_amphi_view_expected_leave_delay(
                view, duration_video);
            if (!isfinite(duration_s) || duration_s <= 1e-9) {
                duration_s = chunk_dur;
            }
        }

        segments[n].duration_s = duration_s;
        segments[n].bw_mbps = xqc_amphi_effective_prefix_bw_mbps(
            prefix_bw[bw_video], prefix_sum_mbps, total_bw_mbps,
            fallback_bw_mbps);
        n++;
    }

    if (n <= 0) {
        segments[0].duration_s = chunk_dur;
        segments[0].bw_mbps = fallback_bw_mbps;
        n = 1;
    }

    for (int i = 0; i < n; ++i) {
        if (!(segments[i].bw_mbps > MIN_BW_Mbps)) {
            segments[i].bw_mbps = MIN_BW_Mbps;
        }
    }

    return n;
}

static int
xqc_amphi_select_rep_for_view(
    const xqc_amphi_playback_view_t *playback,
    int video_index,
    int chunk_index,
    int rates_count,
    int last_rep,
    const xqc_amphi_bw_segment_t *bw_segments,
    int bw_segment_count,
    int horizon,
    int log_best,
    size_t *request_size_out,
    double *playable_buffer_s_out)
{
    if (request_size_out) *request_size_out = 0;
    if (playable_buffer_s_out) *playable_buffer_s_out = 0.0;

    if (!playback || !playback->player || !playback->player->abr
        || rates_count <= 0 || !bw_segments || bw_segment_count <= 0)
    {
        return -1;
    }

    const xqc_amphi_video_view_t *video =
        xqc_amphi_view_video(playback, video_index);
    if (!video || chunk_index < 0 || chunk_index >= video->chunk_count) {
        return -1;
    }

    /* The caller owns the step cap; the shared clamp also applies the QoE
     * time window before queue construction. */
    horizon = xqc_amphi_clamp_horizon(
        horizon, playback->chunk_dur_s);

    xqc_request_state_t tmp_data[HORIZON];
    xqc_request_queue_t tmp_q;
    int n = xqc_amphi_build_video_mpc_queue_view(
        playback, video_index, chunk_index, horizon, &tmp_q, tmp_data);
    if (n <= 0) return -1;

    double start_delay_s =
        xqc_amphi_view_expected_start_delay_s(playback, video_index);
    double playable_buffer_s = video->buffer_s;
    xqc_abr_start_dist_t start_dist;
    memset(&start_dist, 0, sizeof(start_dist));
    int has_start_dist = xqc_amphi_build_start_dist_view(
        playback, video_index, &start_dist);
    xqc_amphi_prestart_capacity_dist_t capacity_dist;
    memset(&capacity_dist, 0, sizeof(capacity_dist));
    int has_capacity_dist = xqc_amphi_build_prestart_capacity_dist_view(
        playback, video_index, bw_segments, bw_segment_count,
        &capacity_dist);

    double rebuf_penalty = xqc_abr_video_max_bitrate_mbps(
        playback->player, video_index, 1.0);
    int rep = xqc_amphi_select_mpc_quality(
        playback->player,
        rates_count, last_rep,
        bw_segments,
        bw_segment_count,
        horizon,
        rebuf_penalty, SMOOTH_PEN,
        playable_buffer_s,
        start_delay_s,
        has_start_dist ? &start_dist : NULL,
        has_capacity_dist ? &capacity_dist : NULL,
        playback->chunk_dur_s,
        &tmp_q,
        log_best);

    if (request_size_out) {
        *request_size_out = tmp_data[0].request_size;
    }
    if (playable_buffer_s_out) {
        *playable_buffer_s_out = playable_buffer_s;
    }

    xqc_amphi_prestart_capacity_dist_free(&capacity_dist);
    xqc_abr_start_dist_free(&start_dist);
    return xqc_abr_clamp_rep_index(rep, rates_count);
}

int
xqc_abr_amphi_select_rep_smdp(const xqc_player_ctx_t *player,
                              const xqc_smdp_state_t *s,
                              int slot,
                              int video_index,
                              int chunk_index,
                              const double *B_slot_bps,
                              double B_total_bps)
{
    if (!player || !player->abr || !s) return 0;
    if (video_index < 0 || video_index >= VIDEO_SIZE) return 0;

    /* Candidate bandwidths drive SMDP transitions, not its mock ABR.  The
     * latter must see the same position-based estimate as the live ABR. */
    (void)slot;
    (void)B_slot_bps;

    int rates_count = xqc_amphi_rates_count_const(player);
    if (rates_count <= 0) return 0;

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video || chunk_index < 0 || chunk_index >= video->chunk_count) {
        return 0;
    }

    xqc_amphi_playback_view_t playback;
    if (!xqc_amphi_playback_view_init_smdp(
            &playback, player, s, XQC_SMDP_ABR_START_DIST_DT_S))
    {
        return 0;
    }

    xqc_amphi_bw_segment_t bw_segments[VIDEO_SIZE];
    int bw_segment_count = xqc_amphi_smdp_build_bw_segments(
        &playback, video_index, B_total_bps,
        bw_segments, (int)(sizeof(bw_segments) / sizeof(bw_segments[0])));
    if (bw_segment_count <= 0) return 0;

    int last_rep = xqc_amphi_smdp_previous_rep_for_chunk(
        s, video_index, chunk_index, s->last_rep_index[video_index],
        rates_count);

    int rep = xqc_amphi_select_rep_for_view(
        &playback,
        video_index,
        chunk_index,
        rates_count,
        last_rep,
        bw_segments,
        bw_segment_count,
        XQC_SMDP_ABR_HORIZON,
        0,
        NULL,
        NULL);
    return rep >= 0 ? rep : 0;
}

static int
xqc_amphi_assign_mpc_request(xqc_player_ctx_t *player,
                             xqc_request_state_t *real_req,
                             int rates_count,
                             double total_bw_mbps)
{
    /* Keep ABR profiling in the Android player's monotonic clock domain.
     * Only QUIC packet ingress uses the wall-clock domain required by the
     * prebuilt xquic engine. */
    xqc_usec_t start_ts = xplayer_now_usec();
    if (!player || !player->abr || !real_req || rates_count <= 0) return 0;

    int video_index = real_req->video_index;
    if (video_index < 0 || video_index >= VIDEO_SIZE) return 0;

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video) return 0;

    xqc_amphi_playback_view_t playback;
    if (!xqc_amphi_playback_view_init_player(
            &playback, player, XQC_ABR_START_DIST_DT_S, 1))
    {
        return -1;
    }

    /* Position bandwidth is already relative to the current video window:
     * curr -> P0, curr+1 -> P1, curr+2 -> P2. */
    int allocation_shift = 0;
    int horizon = xqc_abr_mpc_horizon_for_duration(
        playback.chunk_dur_s, HORIZON);

    xqc_amphi_bw_segment_t bw_segments[VIDEO_SIZE];
    int bw_segment_count = xqc_amphi_build_bw_segments(
        player, video_index, total_bw_mbps, allocation_shift,
        bw_segments, (int)(sizeof(bw_segments) / sizeof(bw_segments[0])));
    double video_bw_mbps = bw_segment_count > 0
                         ? bw_segments[0].bw_mbps
                         : total_bw_mbps;
    if (!(video_bw_mbps > MIN_BW_Mbps)) video_bw_mbps = MIN_BW_Mbps;
    double share = bw_segment_count > 0 && total_bw_mbps > MIN_BW_Mbps
                 ? bw_segments[0].bw_mbps / total_bw_mbps
                 : 1.0;
    if (!isfinite(share) || share <= 0.0) share = 1.0;
    if (share > 1.0) share = 1.0;

    int last_rep = xqc_amphi_previous_rep_for_chunk(
        player, video, video_index, real_req->chunk_index,
        video->last_rep_index, rates_count);

    size_t request_size = 0;
    double playable_buffer_s = 0.0;
    int rep = xqc_amphi_select_rep_for_view(
        &playback,
        video_index,
        real_req->chunk_index,
        rates_count,
        last_rep,
        bw_segments,
        bw_segment_count,
        horizon,
        1,
        &request_size,
        &playable_buffer_s);
    if (rep < 0) return -1;

    rep = xqc_abr_clamp_rep_index(rep, rates_count);
    int local_rep = xqc_abr_action_to_video_rep(
        player, video_index, rep);
    double dur = playback.chunk_dur_s;
    real_req->rep_index = rep;
    real_req->duration = dur;
    real_req->request_size = request_size > 0
                           ? request_size
                           : xqc_abr_video_rep_chunk_bytes(
                                 player, video_index,
                                 real_req->chunk_index, local_rep, dur);
    double cost_ms = (double)(xplayer_now_usec() - start_ts) / 1000.0;
    LOGI("AmphiABR",
         "mpc v=%d c=%d bw0=%.3fMbps bwN=%.3fMbps total=%.3fMbps share=%.3f shift=%d segs=%d horizon=%d playable=%.3fs rep=%d bitrate=%.3fMbps cost=%.3fms",
         video_index, real_req->chunk_index,
         bw_segment_count > 0 ? bw_segments[0].bw_mbps : video_bw_mbps,
         bw_segment_count > 0 ? bw_segments[bw_segment_count - 1].bw_mbps : video_bw_mbps,
         total_bw_mbps, share, allocation_shift, bw_segment_count,
         horizon, playable_buffer_s,
         rep, xqc_abr_video_rep_bitrate_kbps(
                  player, video_index, local_rep) / 1000.0,
         cost_ms);

    return rep;
}

static int
xqc_amphi_assign_request_if_ready(xqc_player_ctx_t *player,
                                  xqc_request_state_t *req,
                                  int rates_count,
                                  double total_bw_mbps)
{
    if (!player || !req || req->rep_index >= 0 || req->is_inflight) {
        return 0;
    }

    int v = req->video_index;
    if (v < 0 || v >= VIDEO_SIZE) return 0;

    xqc_video_ctx_t *video = player->videos[v];
    if (!video) return 0;

    xqc_video_state_t state =
        atomic_load_explicit(&video->state, memory_order_acquire);
    if (state == XQC_VIDEO_TRANSMITTING) {
        if (!atomic_load_explicit(&player->first_chunk_completed,
                                  memory_order_acquire))
        {
            return 0;
        }
    } else if (state != XQC_VIDEO_PAUSING) {
        return 0;
    }

    int next_pending = xqc_video_next_pending_chunk_index(video);
    if (req->chunk_index != next_pending) return 0;

    return xqc_amphi_assign_mpc_request(
               player, req, rates_count, total_bw_mbps) >= 0;
}

int
xqc_abr_select_amphi(xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 0;

    int rates_count = xqc_amphi_rates_count(player);
    if (rates_count <= 0) return 0;

    double total_bw_mbps = xqc_amphi_total_bw_estimate_mbps(player);
    xqc_request_queue_t *q = &player->request_queue;
    if (!q->data || q->capacity == 0 || q->size == 0) {
        LOGD("AmphiABR", "no request to assign");
        return 0;
    }

    int assigned = 0;
    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        assigned += xqc_amphi_assign_request_if_ready(
            player, &q->data[idx], rates_count, total_bw_mbps);
    }

    if (!assigned) LOGD("AmphiABR", "no request assigned");
    return assigned;
}
