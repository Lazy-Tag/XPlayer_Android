#include "xqc_abr_dashlet_mpc.h"

#include "xplayer_config.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xplayer_util.h"
#include "xqc_preload.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#define ABR_TRACE_SEQ 0
#define ABR_TRACE_BEST_SEQ 0
#define EPS 1e-9

typedef struct xqc_mpc_video_state_s {
    double buffer_s[VIDEO_SIZE];
    double stall_threshold_s[VIDEO_SIZE];
    double start_delay_s[VIDEO_SIZE];
    int    has_start_dist[VIDEO_SIZE];
    xqc_abr_start_dist_t start_dist[VIDEO_SIZE];
    int    last_rep_index[VIDEO_SIZE];
} xqc_mpc_video_state_t;

#if ABR_TRACE_BEST_SEQ
static void
log_best_sequence_mpc(const int *best_seq,
                      int L,
                      const double *bitrates_kbps,
                      int rates_count,
                      double best_qoe,
                      long long seq_cnt)
{
    if (!best_seq || !bitrates_kbps || rates_count <= 0 || L <= 0) return;

    char seq_buf[256];
    size_t off = 0;
    seq_buf[0] = '\0';

    for (int i = 0; i < L && off < sizeof(seq_buf); ++i) {
        int qidx = xqc_abr_clamp_rep_index(best_seq[i], rates_count);
        int n = snprintf(seq_buf + off, sizeof(seq_buf) - off,
                         "%s%d(%.3fMbps)",
                         i == 0 ? "" : " ",
                         qidx, bitrates_kbps[qidx] / 1000.0);
        if (n < 0) break;
        if ((size_t)n >= sizeof(seq_buf) - off) {
            off = sizeof(seq_buf) - 1;
            seq_buf[off] = '\0';
            break;
        }
        off += (size_t)n;
    }

    LOGI("MPC", "best_seq: [%s] qoe=%.3f enumerated=%lld",
         seq_buf, best_qoe, seq_cnt);
}
#endif

static void
fill_request_queue_by_order(const xqc_player_ctx_t *player,
                            xqc_request_queue_t *q,
                            const int *best_seq,
                            int L,
                            const double *bitrates_kbps,
                            int rates_count,
                            double chunk_duration_s)
{
    if (!q || !q->data || q->capacity == 0) return;
    if (!best_seq || !bitrates_kbps || rates_count <= 0 || L <= 0) return;

    if ((size_t)L > q->size) L = (int)q->size;
    int seq_pos = 0;
    for (int i = 0; i < L; ++i) {
        size_t idx = (q->head + (size_t)i) % q->capacity;
        xqc_request_state_t *st = &q->data[idx];
        if (st->is_inflight) {
            st->duration = chunk_duration_s;
            continue;
        }

        int qidx = xqc_abr_clamp_rep_index(best_seq[seq_pos++], rates_count);

        st->duration = chunk_duration_s;
        st->rep_index = qidx;
        st->request_size = xqc_abr_video_action_chunk_bytes(
            player, st->video_index, st->chunk_index, qidx,
            chunk_duration_s);
        xqc_abr_prepare_request_first_frame(player, st);
    }
}

static const xqc_request_state_t *
q_peek_nth(const xqc_request_queue_t *q, int n)
{
    if (!q || !q->data || q->capacity == 0) return NULL;
    if (n < 0 || (size_t)n >= q->size) return NULL;
    size_t idx = (q->head + (size_t)n) % q->capacity;
    return &q->data[idx];
}

static double
mpc_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > EPS)) dur = XPLAYER_DURATION;
    if (!(dur > EPS)) dur = 1.0;
    return dur;
}

static double
mpc_video_duration_s(const xqc_video_ctx_t *video, double chunk_duration_s)
{
    if (!video || video->chunk_count <= 0) return 0.0;
    return (double)video->chunk_count * chunk_duration_s;
}

static double
mpc_expected_leave_delay_s(const xqc_video_ctx_t *video,
                           double start_ts,
                           double chunk_duration_s)
{
    if (!video) return 0.0;

    double video_dur = mpc_video_duration_s(video, chunk_duration_s);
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
mpc_oracle_leave_delay_s(const xqc_video_ctx_t *video,
                         double start_ts,
                         double chunk_duration_s)
{
    if (!video) return 0.0;

    double video_dur = mpc_video_duration_s(video, chunk_duration_s);
    if (!(video_dur > 0.0)) return 0.0;
    if (start_ts < 0.0) start_ts = 0.0;
    if (start_ts >= video_dur) return 0.0;

    double end_ts = video_dur;
    if (video->switch_model
        && isfinite(video->switch_model->t_switch)
        && video->switch_model->t_switch >= 0.0)
    {
        end_ts = video->switch_model->t_switch;
    }
    if (end_ts > video_dur) end_ts = video_dur;
    if (end_ts <= start_ts) return 0.0;

    return end_ts - start_ts;
}

static int
mpc_use_oracle_start_time(const xqc_player_ctx_t *player)
{
    return player
           && player->config.preload_select == xqc_preload_select_oracle;
}

static double
mpc_expected_start_delay_s(xqc_player_ctx_t *player,
                           int target_video,
                           double chunk_duration_s,
                           int use_oracle)
{
    if (!player) return 0.0;

    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    if (curr < 0) curr = 0;
    if (curr >= VIDEO_SIZE) curr = VIDEO_SIZE - 1;
    if (target_video <= curr) return 0.0;
    if (target_video >= VIDEO_SIZE) target_video = VIDEO_SIZE - 1;

    double delay = 0.0;
    for (int v = curr; v < target_video; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        double start_ts = (v == curr) ? video->wall_ts : 0.0;
        delay += use_oracle
            ? mpc_oracle_leave_delay_s(video, start_ts, chunk_duration_s)
            : mpc_expected_leave_delay_s(video, start_ts, chunk_duration_s);
    }

    if (!isfinite(delay) || delay < 0.0) delay = 0.0;
    return delay;
}

static int
mpc_build_start_dist(xqc_player_ctx_t *player,
                     int target_video,
                     double chunk_duration_s,
                     int use_oracle,
                     xqc_abr_start_dist_t *dist)
{
    if (!player || !dist) return 0;

    double start_delay = mpc_expected_start_delay_s(
        player, target_video, chunk_duration_s, use_oracle);
    if (use_oracle) {
        if (!xqc_abr_start_dist_init_point(
                dist, start_delay, XQC_ABR_START_DIST_DT_S))
        {
            return 0;
        }
        return xqc_abr_start_dist_finalize(dist);
    }

    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    if (curr < 0) curr = 0;
    if (curr >= VIDEO_SIZE) curr = VIDEO_SIZE - 1;
    if (!xqc_abr_start_dist_init_point(
            dist, 0.0, XQC_ABR_START_DIST_DT_S))
    {
        return 0;
    }
    if (target_video <= curr) {
        return xqc_abr_start_dist_finalize(dist);
    }
    if (target_video >= VIDEO_SIZE) target_video = VIDEO_SIZE - 1;

    for (int v = curr; v < target_video; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        double video_dur = mpc_video_duration_s(video, chunk_duration_s);
        double start_ts = (v == curr) ? video->wall_ts : 0.0;
        const xqc_switch_model_t *model =
            video->smdp_switch_model ? video->smdp_switch_model
                                     : video->switch_model;
        if (!xqc_abr_start_dist_append_leave(dist, model, start_ts,
                                             video_dur))
        {
            xqc_abr_start_dist_free(dist);
            return 0;
        }
    }

    return xqc_abr_start_dist_finalize(dist);
}

static double
mpc_request_play_prob(const xqc_player_ctx_t *player,
                      const xqc_request_state_t *req,
                      double chunk_duration_s)
{
    (void)player;
    (void)req;
    (void)chunk_duration_s;
    return 1.0;
}

static void
mpc_init_video_state(xqc_player_ctx_t *player,
                     double chunk_duration_s,
                     xqc_mpc_video_state_t *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));

    int use_oracle = mpc_use_oracle_start_time(player);

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        state->buffer_s[v] = 0.0;
        state->stall_threshold_s[v] = 0.0;
        state->start_delay_s[v] = 0.0;
        state->has_start_dist[v] = 0;
        state->last_rep_index[v] = -1;

        xqc_video_ctx_t *video = player ? player->videos[v] : NULL;
        if (!video) continue;

        double buffer = video->buffered_time;
        if (!isfinite(buffer) || buffer < 0.0) buffer = 0.0;

        state->buffer_s[v] = buffer;
        state->start_delay_s[v] = mpc_expected_start_delay_s(
            player, v, chunk_duration_s, use_oracle);
        state->has_start_dist[v] = mpc_build_start_dist(
            player, v, chunk_duration_s, use_oracle, &state->start_dist[v]);
        state->last_rep_index[v] = video->last_rep_index;
    }
}

static void
mpc_video_state_cleanup(xqc_mpc_video_state_t *state)
{
    if (!state) return;
    for (int v = 0; v < VIDEO_SIZE; ++v) {
        xqc_abr_start_dist_free(&state->start_dist[v]);
    }
}

static int
mpc_request_sim_len(const xqc_request_queue_t *q,
                    double chunk_duration_s,
                    int max_horizon)
{
    return xqc_abr_mpc_queue_sim_len(
        q, chunk_duration_s, max_horizon);
}

static int
mpc_request_decision_count(const xqc_request_queue_t *q, int L)
{
    if (!q || L <= 0) return 0;

    int n = 0;
    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *st = q_peek_nth(q, i);
        if (st && !st->is_inflight) n++;
    }
    return n;
}

static double
mpc_rebuf_delta_for_threshold(xqc_mpc_video_state_t *state,
                              int video_index,
                              double threshold)
{
    if (!state || video_index < 0 || video_index >= VIDEO_SIZE) return 0.0;
    if (!isfinite(threshold) || threshold < 0.0) threshold = 0.0;

    double old_threshold = state->stall_threshold_s[video_index];
    if (!isfinite(old_threshold) || old_threshold < 0.0) old_threshold = 0.0;
    if (threshold <= old_threshold + 1e-12) return 0.0;

    const xqc_abr_start_dist_t *dist = state->has_start_dist[video_index]
        ? &state->start_dist[video_index] : NULL;
    double fallback_start = state->start_delay_s[video_index];
    double old_rebuf = xqc_abr_start_dist_expected_rebuf_s(
        dist, old_threshold, fallback_start);
    double new_rebuf = xqc_abr_start_dist_expected_rebuf_s(
        dist, threshold, fallback_start);

    double delta = new_rebuf - old_rebuf;
    if (!isfinite(delta) || delta < 0.0) delta = 0.0;
    state->stall_threshold_s[video_index] = threshold;
    return delta;
}

static void
mpc_apply_chunk_stream_download(const xqc_player_ctx_t *player,
                                const xqc_request_state_t *st,
                                xqc_mpc_video_state_t *state,
                                int video_index,
                                double dur,
                                double qoe_media_s,
                                double br_mbps,
                                double remaining_mbit,
                                double bw_mbps,
                                double *elapsed_s,
                                double *stall_delta_out,
                                double *startup_delta_out)
{
    (void)player;
    if (!st || !state || !elapsed_s) return;
    if (!(dur > EPS)) return;
    if (!(qoe_media_s > EPS)) return;
    if (qoe_media_s > dur) qoe_media_s = dur;
    if (!(bw_mbps > EPS)) bw_mbps = EPS;
    if (!(remaining_mbit > 0.0)) remaining_mbit = 0.0;

    double start_s = *elapsed_s;
    double dl_time_s = remaining_mbit / bw_mbps;
    if (!isfinite(dl_time_s) || dl_time_s < 0.0) dl_time_s = 0.0;
    double end_s = start_s + dl_time_s;

    double total_bits = br_mbps * dur * 1000000.0;
    double remain_bits = remaining_mbit * 1000000.0;
    if (!(total_bits > remain_bits)) total_bits = remain_bits;
    if (!(total_bits > EPS)) {
        *elapsed_s = end_s;
        return;
    }

    double playable = state->buffer_s[video_index];
    if (!isfinite(playable) || playable < 0.0) playable = 0.0;

    double done_bits = st->is_inflight ? total_bits - remain_bits : 0.0;
    if (!isfinite(done_bits) || done_bits < 0.0) done_bits = 0.0;
    if (done_bits > total_bits) done_bits = total_bits;

    double visible = xqc_abr_chunk_visible_duration_s(
        done_bits, total_bits, dur);
    if (visible > dur) visible = dur;

    int startup_pending = st->chunk_index == 0 && !st->first_frame_ready
                          && visible <= EPS;
    if (startup_pending && remain_bits > EPS) {
        double first_bits = 0.0;
        if (st->first_frame_request_size > 0) {
            first_bits = done_bits + 8.0 * (double)st->first_frame_request_size;
        } else {
            first_bits = xqc_abr_first_frame_bits(total_bits, dur);
        }
        if (first_bits > total_bits) first_bits = total_bits;
        if (first_bits > done_bits + EPS) {
            double first_arrival = start_s
                + (first_bits - done_bits) / (bw_mbps * 1000000.0);
            if (first_arrival > end_s) first_arrival = end_s;
            double startup_threshold = first_arrival - playable;
            double startup_delta = mpc_rebuf_delta_for_threshold(
                state, video_index, startup_threshold);
            if (stall_delta_out) *stall_delta_out += startup_delta;
            if (startup_delta_out) *startup_delta_out += startup_delta;
        }
    }

    double downloaded_media_s = visible;
    double simulated_end_s = start_s;
    while (downloaded_media_s < dur - EPS
           && downloaded_media_s < qoe_media_s - EPS)
    {
        double commit_buffer_s = 0.0;
        double commit_media_s = xqc_abr_mpc_next_buffer_checkpoint_s(
            downloaded_media_s, dur, &commit_buffer_s);
        if (!(commit_media_s > downloaded_media_s + EPS)) break;

        double commit_bits = commit_media_s >= dur - EPS
                           ? total_bits
                           : total_bits * commit_media_s / dur;
        if (commit_bits < done_bits) commit_bits = done_bits;
        double commit_time_s = start_s
            + (commit_bits - done_bits) / (bw_mbps * 1000000.0);
        if (commit_media_s >= dur - EPS) commit_time_s = end_s;

        double threshold = commit_time_s - playable;
        double delta = mpc_rebuf_delta_for_threshold(
            state, video_index, threshold);
        if (stall_delta_out) *stall_delta_out += delta;

        playable += commit_buffer_s;
        downloaded_media_s = commit_media_s;
        simulated_end_s = commit_time_s;
    }

    state->buffer_s[video_index] = playable;
    *elapsed_s = simulated_end_s;
}

static double
eval_mpc_qoe(const int *seq,
             int decision_count,
             const double *bitrates_kbps,
             int rates_count,
             const xqc_player_ctx_t *player,
             const xqc_mpc_video_state_t *initial_state,
             const xqc_request_queue_t *request_queue,
             int L,
             double bw_mbps,
             double rebuf_penalty,
             double smooth_penalty,
             double chunk_duration_s,
             double *sum_br_mbps_out,
             double *stall_s_out,
             double *smooth_mbps_out)
{
    if (!bitrates_kbps || rates_count <= 0 || L <= 0) return 0.0;
    if (!request_queue || !request_queue->data) return 0.0;
    if (!initial_state) return 0.0;
    if (!(bw_mbps > EPS)) bw_mbps = EPS;

    xqc_mpc_video_state_t state = *initial_state;
    double elapsed_s = 0.0;
    double stall = 0.0;
    double rebuf_cost = 0.0;
    double ttff_cost = 0.0;
    double sum_br_mbps = 0.0;
    double smooth_mbps = 0.0;
    double evaluated_media_s = 0.0;

    int seq_pos = 0;
    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *st = q_peek_nth(request_queue, i);
        if (!st) continue;

        int video_index = st->video_index;
        if (video_index < 0 || video_index >= VIDEO_SIZE) continue;

        int qidx = 0;
        double size_mbit = 0.0;
        double dur = st->duration > EPS ? st->duration : chunk_duration_s;
        double qoe_media_s = st->is_inflight
            ? dur
            : xqc_abr_mpc_qoe_media_duration_s(evaluated_media_s, dur);
        if (!(qoe_media_s > EPS)) break;

        if (st->is_inflight) {
            qidx = xqc_abr_clamp_rep_index(st->rep_index, rates_count);
            size_mbit = (double)st->request_size * 8.0 / 1000000.0;
        } else {
            if (!seq || seq_pos >= decision_count) return -DBL_MAX / 4.0;
            qidx = xqc_abr_clamp_rep_index(seq[seq_pos++], rates_count);
            size_mbit = (double)xqc_abr_video_action_chunk_bytes(
                player, video_index, st->chunk_index, qidx, dur)
                * 8.0 / 1000000.0;
        }

        double br_mbps = xqc_abr_video_action_bitrate_kbps(
            player, video_index, qidx) / 1000.0;
        double stall_delta = 0.0;
        double startup_delta = 0.0;
        mpc_apply_chunk_stream_download(
            player, st, &state, video_index, dur, qoe_media_s,
            br_mbps, size_mbit,
            bw_mbps, &elapsed_s, &stall_delta, &startup_delta);

        double p = mpc_request_play_prob(player, st, dur);
        stall += p * stall_delta;
        double video_rebuf_penalty = xqc_abr_video_max_bitrate_mbps(
            player, video_index, rebuf_penalty);
        rebuf_cost += video_rebuf_penalty * p * stall_delta;
        ttff_cost += video_rebuf_penalty * p * startup_delta;
        sum_br_mbps += xqc_abr_bitrate_reward_mbps(
            br_mbps, p * qoe_media_s);

        int prev_rep = state.last_rep_index[video_index];
        int has_prev = prev_rep >= 0 && prev_rep < rates_count;
        if (has_prev) {
            double prev_br_mbps = xqc_abr_video_action_bitrate_kbps(
                player, video_index, prev_rep) / 1000.0;
            smooth_mbps += p * xqc_abr_switch_penalty_mbps(
                br_mbps - prev_br_mbps);
        }
        state.last_rep_index[video_index] = qidx;
        if (!st->is_inflight) evaluated_media_s += qoe_media_s;
    }

    if (sum_br_mbps_out) *sum_br_mbps_out = sum_br_mbps;
    if (stall_s_out) *stall_s_out = stall;
    if (smooth_mbps_out) *smooth_mbps_out = smooth_mbps;

    return sum_br_mbps
           - rebuf_cost - ttff_cost
           - smooth_penalty * smooth_mbps;
}

static int
argmax_sequence_mpc(int L,
                    int decision_count,
                    const double *bitrates_kbps,
                    int rates_count,
                    const xqc_player_ctx_t *player,
                    const xqc_mpc_video_state_t *initial_state,
                    const xqc_request_queue_t *request_queue,
                    double bw_mbps,
                    double rebuf_penalty,
                    double smooth_penalty,
                    double chunk_duration_s,
                    int *best_seq_out,
                    double *best_exp_qoe_out,
                    int log_enabled)
{
    int seq_len = decision_count > 0 ? decision_count : 1;
    int *seq = (int *)calloc((size_t)seq_len, sizeof(int));
    int *best_seq = (int *)calloc((size_t)seq_len, sizeof(int));
    if (!seq || !best_seq) {
        free(seq);
        free(best_seq);
        if (best_seq_out && L > 0) {
            best_seq_out[0] = 0;
        }
        if (best_exp_qoe_out) *best_exp_qoe_out = 0.0;
        return 0;
    }

    double best_qoe = -DBL_MAX;
    long long seq_cnt = 0;
    int done = 0;

    while (!done) {
        seq_cnt++;

        double sb = 0.0, st = 0.0, sm = 0.0;
        double exp_q = eval_mpc_qoe(
            seq, decision_count, bitrates_kbps, rates_count, player,
            initial_state, request_queue, L,
            bw_mbps,
            rebuf_penalty, smooth_penalty, chunk_duration_s,
            &sb, &st, &sm);

#if ABR_TRACE_SEQ
        if (log_enabled) {
            LOGD("MPC", "[SEQ] q=%.6f sumbr=%.3f stall=%.3f smooth=%.3f",
                 exp_q, sb, st, sm);
        }
#endif

        if (exp_q > best_qoe) {
            best_qoe = exp_q;
            if (decision_count > 0) {
                memcpy(best_seq, seq, sizeof(int) * (size_t)decision_count);
            }
        }

        if (decision_count <= 0) {
            done = 1;
            continue;
        }

        int pos = decision_count - 1;
        while (pos >= 0) {
            seq[pos]++;
            if (seq[pos] < rates_count) break;
            seq[pos] = 0;
            pos--;
        }
        if (pos < 0) done = 1;
    }

    if (log_enabled) {
        LOGD("MPC", "[MPC] enumerated=%lld (rates=%d, L=%d, decisions=%d)",
             seq_cnt, rates_count, L, decision_count);
    }

#if ABR_TRACE_BEST_SEQ
    if (log_enabled) {
        log_best_sequence_mpc(
            best_seq, decision_count, bitrates_kbps, rates_count,
            best_qoe, seq_cnt);
    }
#endif

    if (best_seq_out && decision_count > 0) {
        memcpy(best_seq_out, best_seq, sizeof(int) * (size_t)decision_count);
    }
    if (best_exp_qoe_out) *best_exp_qoe_out = best_qoe;

    free(seq);
    free(best_seq);
    return 0;
}

static int
mpc_select_quality(const xqc_player_ctx_t *player,
                   const double *bitrates_kbps,
                   int rates_count,
                   const xqc_mpc_video_state_t *initial_state,
                   const xqc_abr_bandwidth_estimator_t *bw_estimator,
                   int horizon,
                   double rebuf_penalty,
                   double smooth_penalty,
                   double min_bw_est_mbps,
                   double chunk_duration_s,
                   xqc_request_queue_t *request_queue,
                   int use_robust_mpc,
                   int log_enabled)
{
    if (!bitrates_kbps || rates_count <= 0) return 0;
    if (!initial_state) return 0;

    if (log_enabled) {
        LOGD("MPC", "========== mpc_select_quality ==========");
    }
    uint32_t start = log_enabled ? xplayer_now_usec() : 0;

    double raw_bw_mbps = 0.0;
    double robust_err = 0.0;
    double bw_est_mbps = xqc_abr_bw_estimate(
        bw_estimator,
        min_bw_est_mbps,
        use_robust_mpc,
        &raw_bw_mbps, &robust_err);

    if (!request_queue || request_queue->size == 0) {
        if (log_enabled) {
            LOGI("MPC", "Empty request_queue -> choose lowest (0)");
        }
        return 0;
    }

    int max_horizon = horizon;
    if (max_horizon > HORIZON) max_horizon = HORIZON;
    if (max_horizon <= 0) return 0;
    int pending_horizon = xqc_abr_mpc_horizon_for_duration(
        chunk_duration_s, max_horizon);

    int L = mpc_request_sim_len(
        request_queue, chunk_duration_s, pending_horizon);
    if (L <= 0) return 0;
    int decision_count = mpc_request_decision_count(request_queue, L);

    const xqc_request_state_t *head = q_peek_nth(request_queue, 0);
    double head_buffer_s = 0.0;
    double head_start_s = 0.0;
    int head_last_rep = -1;
    if (head && head->video_index >= 0 && head->video_index < VIDEO_SIZE) {
        head_buffer_s = initial_state->buffer_s[head->video_index];
        head_start_s = initial_state->start_delay_s[head->video_index];
        head_last_rep = initial_state->last_rep_index[head->video_index];
    }

    if (log_enabled) {
        LOGD("MPC",
             "inputs: head_v=%d head_last_q=%d horizon=%d sim_len=%d decisions=%d qsize=%zu head_buffer=%.3fs head_start=%.3fs",
             head ? head->video_index : -1, head_last_rep, pending_horizon,
             L, decision_count, request_queue->size,
             head_buffer_s, head_start_s);
        LOGI("MPC",
             "bandwidth: raw=%.3fMbps robust=%.3fMbps max_err=%.3f robust=%d",
             raw_bw_mbps, bw_est_mbps, robust_err, use_robust_mpc ? 1 : 0);
    }

    int best_seq[HORIZON];
    memset(best_seq, 0, sizeof(best_seq));

    double best_exp_qoe = 0.0;
    (void)argmax_sequence_mpc(
        L, decision_count, bitrates_kbps, rates_count, player, initial_state,
        request_queue,
        bw_est_mbps,
        rebuf_penalty, smooth_penalty, chunk_duration_s,
        best_seq, &best_exp_qoe,
        log_enabled);

    fill_request_queue_by_order(
        player, request_queue, best_seq, L,
        bitrates_kbps, rates_count, chunk_duration_s);

    int choice = xqc_abr_clamp_rep_index(
        xqc_abr_request_queue_head_rep_index(request_queue), rates_count);

    if (log_enabled) {
        uint32_t end = xplayer_now_usec();
        LOGI("MPC",
             "MPC decision => %d (bitrate=%.3fMbps) | bw=%.3fMbps | head_buffer=%.3fs | head_start=%.3fs | qoe=%.3f | cost=%.3lfms",
             choice, bitrates_kbps[choice] / 1000.0,
             bw_est_mbps, head_buffer_s, head_start_s, best_exp_qoe,
             (end - start) / 1000.0);
    }

    return choice;
}

int
xqc_abr_select_mpc(xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 0;

    xqc_abr_ctx_t *abr_info = player->abr;
    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;
    if (curr >= VIDEO_SIZE) curr = VIDEO_SIZE - 1;

    xqc_video_ctx_t *video_ctx = player->videos[curr];
    int rates_count = abr_info->bitrate_nums;
    if (rates_count <= 0 && video_ctx) {
        rates_count = video_ctx->rep_count;
    }
    if (rates_count <= 0) return 0;

    int horizon = (int)player->request_queue.size;
    if (horizon > HORIZON) horizon = HORIZON;
    if (horizon <= 0) return 0;

    double rebuf_penalty = xqc_abr_player_max_media_bitrate_mbps(
        player, 1.0);

    xqc_abr_prepare_request_queue_first_frame(player, &player->request_queue);

    double chunk_duration_s = mpc_chunk_duration_s(player);
    xqc_mpc_video_state_t initial_state;
    mpc_init_video_state(player, chunk_duration_s, &initial_state);

    int choice = mpc_select_quality(
        player, abr_info->bitrates, rates_count,
        &initial_state,
        &abr_info->bw_estimator,
        horizon,
        rebuf_penalty, SMOOTH_PEN,
        MIN_BW_Mbps,
        chunk_duration_s,
        &player->request_queue,
        0 /* use_robust_mpc */,
        1 /* log_enabled */);
    mpc_video_state_cleanup(&initial_state);
    return choice;
}
