#include "xqc_abr_oracle.h"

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
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define ORACLE_EPS 1e-9

typedef struct xqc_oracle_mpc_state_s {
    double buffer_s[VIDEO_SIZE];
    double last_update_s[VIDEO_SIZE];
    double active_until_s[VIDEO_SIZE];
    int    last_rep_index[VIDEO_SIZE];
} xqc_oracle_mpc_state_t;

static const xqc_request_state_t *
oracle_q_peek_nth(const xqc_request_queue_t *q, int n)
{
    if (!q || !q->data || q->capacity == 0) return NULL;
    if (n < 0 || (size_t)n >= q->size) return NULL;

    size_t idx = (q->head + (size_t)n) % q->capacity;
    return &q->data[idx];
}

static double
oracle_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > ORACLE_EPS) || !isfinite(dur)) dur = XPLAYER_DURATION;
    if (!(dur > ORACLE_EPS) || !isfinite(dur)) dur = 1.0;
    return dur;
}

static double
oracle_video_duration_s(const xqc_video_ctx_t *video, double chunk_dur)
{
    if (!video || video->chunk_count <= 0) return 0.0;
    return (double)video->chunk_count * chunk_dur;
}

static double
oracle_leave_ts_s(const xqc_video_ctx_t *video, double chunk_dur)
{
    double video_dur = oracle_video_duration_s(video, chunk_dur);
    if (!(video_dur > 0.0)) return 0.0;

    double leave = video_dur;
    if (video && video->switch_model
        && isfinite(video->switch_model->t_switch)
        && video->switch_model->t_switch >= 0.0)
    {
        leave = video->switch_model->t_switch;
    }

    if (!isfinite(leave) || leave < 0.0) leave = 0.0;
    if (leave > video_dur) leave = video_dur;
    return leave;
}

static double
oracle_video_view_start_s(const xqc_player_ctx_t *player,
                          int video_index)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return 0.0;

    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    if (video_index != curr) return 0.0;

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video) return 0.0;

    double t = video->wall_ts;
    if (!isfinite(t) || t < 0.0) t = 0.0;
    return t;
}

static double
oracle_watch_remaining_s(const xqc_player_ctx_t *player,
                         int video_index,
                         double chunk_dur)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return 0.0;

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video) return 0.0;

    double start = oracle_video_view_start_s(player, video_index);
    double leave = oracle_leave_ts_s(video, chunk_dur);
    double remain = leave - start;
    if (!isfinite(remain) || remain < 0.0) remain = 0.0;
    return remain;
}

static double
oracle_start_delay_s(xqc_player_ctx_t *player,
                     int target_video,
                     double chunk_dur)
{
    if (!player) return 0.0;

    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    if (curr < 0) curr = 0;
    if (target_video <= curr) return 0.0;

    double delay = 0.0;
    for (int v = curr; v < target_video && v < VIDEO_SIZE; ++v) {
        delay += oracle_watch_remaining_s(player, v, chunk_dur);
    }

    if (!isfinite(delay) || delay < 0.0) delay = 0.0;
    return delay;
}

static double
oracle_initial_playable_buffer_s(xqc_player_ctx_t *player,
                                 int video_index,
                                 double chunk_dur)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return 0.0;

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video) return 0.0;

    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    double watch_remain = oracle_watch_remaining_s(player, video_index,
                                                   chunk_dur);
    if (!(watch_remain > 0.0)) return 0.0;

    double buffered = 0.0;
    if (video_index == curr) {
        buffered = video->buffered_time;
    } else {
        double leave = oracle_leave_ts_s(video, chunk_dur);
        buffered = video->video_ts;
        if (buffered > leave) buffered = leave;
    }

    if (!isfinite(buffered) || buffered < 0.0) buffered = 0.0;
    if (buffered > watch_remain) buffered = watch_remain;
    return buffered;
}

static double
oracle_chunk_visible_duration_s(const xqc_player_ctx_t *player,
                                const xqc_request_state_t *req,
                                double chunk_dur)
{
    if (!player || !req || req->video_index < 0
        || req->video_index >= VIDEO_SIZE || req->chunk_index < 0)
    {
        return 0.0;
    }

    xqc_video_ctx_t *video = player->videos[req->video_index];
    if (!video) return 0.0;

    double view_start = oracle_video_view_start_s(player, req->video_index);
    double view_end = oracle_leave_ts_s(video, chunk_dur);

    double chunk_start = (double)req->chunk_index * chunk_dur;
    double chunk_end = chunk_start + chunk_dur;
    double a = chunk_start > view_start ? chunk_start : view_start;
    double b = chunk_end < view_end ? chunk_end : view_end;
    double visible = b - a;
    if (!isfinite(visible) || visible < 0.0) visible = 0.0;
    if (visible > chunk_dur) visible = chunk_dur;
    return visible;
}

static void
oracle_init_state(xqc_player_ctx_t *player,
                  double chunk_dur,
                  xqc_oracle_mpc_state_t *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        state->buffer_s[v] = 0.0;
        state->last_update_s[v] = 0.0;
        state->active_until_s[v] = DBL_MAX / 4.0;
        state->last_rep_index[v] = -1;

        xqc_video_ctx_t *video = player ? player->videos[v] : NULL;
        if (!video) continue;

        double start_delay = oracle_start_delay_s(player, v, chunk_dur);
        double watch_remain = oracle_watch_remaining_s(player, v, chunk_dur);
        double playable = oracle_initial_playable_buffer_s(player, v,
                                                           chunk_dur);

        state->buffer_s[v] = start_delay + playable;
        state->active_until_s[v] = start_delay + watch_remain;
        state->last_rep_index[v] = video->last_rep_index;
    }
}

static double
oracle_apply_download_phase(double dt_s, double *buffer_s)
{
    if (!(dt_s > 0.0)) return 0.0;
    if (!buffer_s) return dt_s;

    double buffer = *buffer_s;
    if (!(buffer > 0.0)) buffer = 0.0;

    double stall = 0.0;
    if (buffer < dt_s) {
        stall = dt_s - buffer;
        buffer = 0.0;
    } else {
        buffer -= dt_s;
    }

    *buffer_s = buffer;
    return stall;
}

static double
oracle_apply_video_phase(xqc_oracle_mpc_state_t *state,
                         int video_index,
                         double phase_end_s)
{
    if (!state || video_index < 0 || video_index >= VIDEO_SIZE) return 0.0;
    if (!isfinite(phase_end_s) || phase_end_s < 0.0) phase_end_s = 0.0;

    double active_until = state->active_until_s[video_index];
    if (isfinite(active_until) && phase_end_s > active_until) {
        phase_end_s = active_until;
    }

    double last = state->last_update_s[video_index];
    if (!isfinite(last) || last < 0.0) last = 0.0;
    if (isfinite(active_until) && last > active_until) last = active_until;

    double dt = phase_end_s - last;
    if (!(dt > 0.0)) {
        state->last_update_s[video_index] = phase_end_s;
        return 0.0;
    }

    double stall = oracle_apply_download_phase(
        dt, &state->buffer_s[video_index]);
    state->last_update_s[video_index] = phase_end_s;
    return stall;
}

static void
oracle_add_buffer(xqc_oracle_mpc_state_t *state,
                  int video_index,
                  double add_s)
{
    if (!state || video_index < 0 || video_index >= VIDEO_SIZE) return;
    if (!(add_s > 0.0) || !isfinite(add_s)) return;

    state->buffer_s[video_index] += add_s;

    double cap = state->active_until_s[video_index]
               - state->last_update_s[video_index];
    if (isfinite(cap) && cap >= 0.0
        && state->buffer_s[video_index] > cap)
    {
        state->buffer_s[video_index] = cap;
    }
}

static void
oracle_apply_chunk_stream_download(const xqc_player_ctx_t *player,
                                   const xqc_request_state_t *st,
                                   xqc_oracle_mpc_state_t *state,
                                   int video_index,
                                   double dur,
                                   double visible_dur,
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
    if (!(dur > ORACLE_EPS)) return;
    if (!(qoe_media_s > ORACLE_EPS)) return;
    if (qoe_media_s > dur) qoe_media_s = dur;
    if (!(bw_mbps > ORACLE_EPS)) bw_mbps = ORACLE_EPS;
    if (!(remaining_mbit > 0.0)) remaining_mbit = 0.0;
    if (!isfinite(visible_dur) || visible_dur < 0.0) visible_dur = 0.0;
    if (visible_dur > dur) visible_dur = dur;

    double start_s = *elapsed_s;
    double dl_time_s = remaining_mbit / bw_mbps;
    if (!isfinite(dl_time_s) || dl_time_s < 0.0) dl_time_s = 0.0;
    double end_s = start_s + dl_time_s;

    double total_bits = br_mbps * dur * 1000000.0;
    double remain_bits = remaining_mbit * 1000000.0;
    if (!(total_bits > remain_bits)) total_bits = remain_bits;
    if (!(total_bits > ORACLE_EPS) || !(visible_dur > ORACLE_EPS)) {
        *elapsed_s = end_s;
        return;
    }

    double done_bits = st->is_inflight ? total_bits - remain_bits : 0.0;
    if (!isfinite(done_bits) || done_bits < 0.0) done_bits = 0.0;
    if (done_bits > total_bits) done_bits = total_bits;

    double downloaded_media_s = xqc_abr_chunk_visible_duration_s(
        done_bits, total_bits, dur);
    double visible = downloaded_media_s;
    if (visible > visible_dur) visible = visible_dur;

    double stall = oracle_apply_video_phase(state, video_index, start_s);
    if (stall_delta_out) *stall_delta_out += stall;

    double active_until = state->active_until_s[video_index];
    double active_end = end_s;
    if (isfinite(active_until) && active_end > active_until) {
        active_end = active_until;
    }
    if (active_end < start_s) active_end = start_s;
    double active_dt = active_end - start_s;
    if (!(active_dt > ORACLE_EPS)) {
        *elapsed_s = end_s;
        return;
    }

    double buffer = state->buffer_s[video_index];
    if (!isfinite(buffer) || buffer < 0.0) buffer = 0.0;

    if (st->chunk_index == 0 && !st->first_frame_ready
        && visible <= ORACLE_EPS && remain_bits > ORACLE_EPS)
    {
        double first_bits = st->first_frame_request_size > 0
            ? done_bits + 8.0 * (double)st->first_frame_request_size
            : xqc_abr_first_frame_bits(total_bits, dur);
        if (first_bits > total_bits) first_bits = total_bits;
        if (first_bits > done_bits + ORACLE_EPS) {
            double first_time = (first_bits - done_bits)
                              / (bw_mbps * 1000000.0);
            if (first_time > active_dt) first_time = active_dt;
            double startup = first_time - buffer;
            if (startup > 0.0 && startup_delta_out) {
                *startup_delta_out += startup;
            }
        }
    }

    double simulated_end_s = start_s;
    while (downloaded_media_s < dur - ORACLE_EPS
           && downloaded_media_s < qoe_media_s - ORACLE_EPS)
    {
        double before_media_s = downloaded_media_s;
        double committed_media_s = 0.0;
        double commit_media_s = xqc_abr_mpc_next_buffer_checkpoint_s(
            downloaded_media_s, dur, &committed_media_s);
        if (!(commit_media_s > downloaded_media_s + ORACLE_EPS)) break;

        double useful_before_s = before_media_s;
        if (useful_before_s > visible_dur) useful_before_s = visible_dur;
        double useful_after_s = commit_media_s;
        if (useful_after_s > visible_dur) useful_after_s = visible_dur;
        double new_useful_s = useful_after_s - useful_before_s;
        double commit_bits = commit_media_s >= dur - ORACLE_EPS
                           ? total_bits
                           : total_bits * commit_media_s / dur;
        if (commit_bits < done_bits) commit_bits = done_bits;
        double commit_time_s = start_s
            + (commit_bits - done_bits) / (bw_mbps * 1000000.0);
        if (commit_media_s >= dur - ORACLE_EPS) commit_time_s = end_s;

        double phase_end_s = commit_time_s;
        if (phase_end_s > active_until) phase_end_s = active_until;
        double commit_stall = oracle_apply_video_phase(
            state, video_index, phase_end_s);
        if (stall_delta_out) *stall_delta_out += commit_stall;

        if (committed_media_s > ORACLE_EPS
            && commit_time_s <= active_until + ORACLE_EPS
            && new_useful_s > ORACLE_EPS)
        {
            oracle_add_buffer(state, video_index, new_useful_s);
        }
        downloaded_media_s = commit_media_s;
        simulated_end_s = commit_time_s;
    }

    *elapsed_s = simulated_end_s;
}

static int
oracle_request_sim_len(const xqc_request_queue_t *q,
                       double chunk_dur,
                       int max_horizon)
{
    return xqc_abr_mpc_queue_sim_len(q, chunk_dur, max_horizon);
}

static int
oracle_request_decision_count(const xqc_request_queue_t *q, int L)
{
    if (!q || L <= 0) return 0;

    int n = 0;
    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *st = oracle_q_peek_nth(q, i);
        if (st && !st->is_inflight) n++;
    }
    return n;
}

static void
oracle_fill_request_queue(const xqc_player_ctx_t *player,
                          xqc_request_queue_t *q,
                          const int *best_seq,
                          int L,
                          const double *bitrates_kbps,
                          int rates_count,
                          double chunk_dur)
{
    if (!q || !q->data || q->capacity == 0) return;
    if (!best_seq || !bitrates_kbps || rates_count <= 0 || L <= 0) return;
    if ((size_t)L > q->size) L = (int)q->size;

    int seq_pos = 0;
    for (int i = 0; i < L; ++i) {
        size_t idx = (q->head + (size_t)i) % q->capacity;
        xqc_request_state_t *st = &q->data[idx];
        if (st->is_inflight) {
            st->duration = chunk_dur;
            continue;
        }

        int qidx = xqc_abr_clamp_rep_index(best_seq[seq_pos++],
                                           rates_count);
        st->duration = chunk_dur;
        st->rep_index = qidx;
        st->request_size =
            xqc_abr_estimate_chunk_bytes(bitrates_kbps[qidx], chunk_dur);
        xqc_abr_prepare_request_first_frame(player, st);
    }
}

static double
oracle_eval_qoe(const int *seq,
                int decision_count,
                const double *bitrates_kbps,
                int rates_count,
                const xqc_player_ctx_t *player,
                const xqc_oracle_mpc_state_t *initial_state,
                const xqc_request_queue_t *request_queue,
                int L,
                double bw_mbps,
                double rebuf_penalty,
                double smooth_penalty,
                double chunk_dur)
{
    if (!seq || !bitrates_kbps || rates_count <= 0 || L <= 0) return 0.0;
    if (!player || !request_queue || !request_queue->data) return 0.0;
    if (!initial_state) return 0.0;
    if (!(bw_mbps > ORACLE_EPS)) bw_mbps = ORACLE_EPS;

    xqc_oracle_mpc_state_t state = *initial_state;
    double elapsed_s = 0.0;
    double stall_s = 0.0;
    double startup_stall_s = 0.0;
    double reward_mbps = 0.0;
    double smooth_mbps = 0.0;
    double evaluated_media_s = 0.0;

    int seq_pos = 0;
    for (int i = 0; i < L; ++i) {
        const xqc_request_state_t *st = oracle_q_peek_nth(request_queue, i);
        if (!st) continue;

        int video_index = st->video_index;
        if (video_index < 0 || video_index >= VIDEO_SIZE) continue;

        double dur = st->duration > ORACLE_EPS ? st->duration : chunk_dur;
        double qoe_media_s = st->is_inflight
            ? dur
            : xqc_abr_mpc_qoe_media_duration_s(evaluated_media_s, dur);
        if (!(qoe_media_s > ORACLE_EPS)) break;
        double visible_dur =
            oracle_chunk_visible_duration_s(player, st, dur);
        double scored_visible_dur = visible_dur;
        if (scored_visible_dur > qoe_media_s) {
            scored_visible_dur = qoe_media_s;
        }
        double visible_frac = dur > ORACLE_EPS
                            ? scored_visible_dur / dur : 0.0;
        if (visible_frac < 0.0) visible_frac = 0.0;
        if (visible_frac > 1.0) visible_frac = 1.0;

        int qidx = 0;
        double size_mbit = 0.0;
        if (st->is_inflight) {
            qidx = xqc_abr_clamp_rep_index(st->rep_index, rates_count);
            size_mbit = (double)st->request_size * 8.0 / 1000000.0;
        } else {
            if (seq_pos >= decision_count) return -DBL_MAX / 4.0;
            qidx = xqc_abr_clamp_rep_index(seq[seq_pos++], rates_count);
            size_mbit = (bitrates_kbps[qidx] / 1000.0) * dur;
        }

        double br_mbps = bitrates_kbps[qidx] / 1000.0;
        double stall_delta = 0.0;
        double startup_delta = 0.0;
        oracle_apply_chunk_stream_download(
            player, st, &state, video_index, dur, scored_visible_dur,
            qoe_media_s, br_mbps, size_mbit, bw_mbps, &elapsed_s,
            &stall_delta, &startup_delta);

        double active_until = state.active_until_s[video_index];
        double reward_frac = elapsed_s <= active_until + ORACLE_EPS
            ? visible_frac : 0.0;
        stall_s += stall_delta;
        startup_stall_s += startup_delta;
        reward_mbps += xqc_abr_bitrate_reward_mbps(
            br_mbps, reward_frac * dur);

        int prev_rep = state.last_rep_index[video_index];
        if (prev_rep >= 0 && prev_rep < rates_count && reward_frac > 0.0) {
            double prev_br_mbps = bitrates_kbps[prev_rep] / 1000.0;
            smooth_mbps += reward_frac * xqc_abr_switch_penalty_mbps(
                br_mbps - prev_br_mbps);
        }
        state.last_rep_index[video_index] = qidx;
        if (!st->is_inflight) evaluated_media_s += qoe_media_s;
    }

    return reward_mbps
           - rebuf_penalty * (stall_s + startup_stall_s)
           - smooth_penalty * smooth_mbps;
}

static int
oracle_argmax_sequence(int L,
                       int decision_count,
                       const double *bitrates_kbps,
                       int rates_count,
                       const xqc_player_ctx_t *player,
                       const xqc_oracle_mpc_state_t *initial_state,
                       const xqc_request_queue_t *request_queue,
                       double bw_mbps,
                       double rebuf_penalty,
                       double smooth_penalty,
                       double chunk_dur,
                       int *best_seq_out,
                       double *best_qoe_out)
{
    int seq_len = decision_count > 0 ? decision_count : 1;
    int *seq = (int *)calloc((size_t)seq_len, sizeof(int));
    int *best_seq = (int *)calloc((size_t)seq_len, sizeof(int));
    if (!seq || !best_seq) {
        free(seq);
        free(best_seq);
        if (best_qoe_out) *best_qoe_out = 0.0;
        return 0;
    }

    double best_qoe = -DBL_MAX;
    long long seq_cnt = 0;
    int done = 0;
    while (!done) {
        seq_cnt++;
        double qoe = oracle_eval_qoe(
            seq, decision_count, bitrates_kbps, rates_count, player,
            initial_state, request_queue, L, bw_mbps, rebuf_penalty,
            smooth_penalty, chunk_dur);
        if (qoe > best_qoe) {
            best_qoe = qoe;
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

    LOGD("OracleMPC", "enumerated=%lld rates=%d L=%d decisions=%d",
         seq_cnt, rates_count, L, decision_count);

    if (best_seq_out && decision_count > 0) {
        memcpy(best_seq_out, best_seq, sizeof(int) * (size_t)decision_count);
    }
    if (best_qoe_out) *best_qoe_out = best_qoe;

    free(seq);
    free(best_seq);
    return 0;
}

int
xqc_abr_select_oracle_mpc(xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 0;

    xqc_abr_ctx_t *abr = player->abr;
    int rates_count = abr->bitrate_nums;
    if (rates_count <= 0) return 0;

    xqc_request_queue_t *q = &player->request_queue;
    if (!q->data || q->size == 0) return 0;

    xqc_abr_prepare_request_queue_first_frame(player, q);

    double chunk_dur = oracle_chunk_duration_s(player);
    int max_horizon = (int)q->size;
    if (max_horizon > HORIZON) max_horizon = HORIZON;
    int horizon = xqc_abr_mpc_horizon_for_duration(
        chunk_dur, max_horizon);
    if (horizon <= 0) return 0;

    xqc_oracle_mpc_state_t state;
    oracle_init_state(player, chunk_dur, &state);

    double raw_bw_mbps = 0.0;
    double bw_mbps = xqc_abr_bw_estimate(
        &abr->bw_estimator, MIN_BW_Mbps,
        0, &raw_bw_mbps, NULL);

    int L = oracle_request_sim_len(q, chunk_dur, horizon);
    if (L <= 0) return 0;
    int decision_count = oracle_request_decision_count(q, L);

    int best_seq[HORIZON];
    memset(best_seq, 0, sizeof(best_seq));

    double rebuf_penalty = xqc_abr_max_bitrate_mbps(
        abr->bitrates, rates_count, 1.0);
    double best_qoe = 0.0;
    xqc_usec_t start = xplayer_now_usec();
    (void)oracle_argmax_sequence(
        L, decision_count, abr->bitrates, rates_count, player, &state, q,
        bw_mbps, rebuf_penalty, SMOOTH_PEN, chunk_dur, best_seq, &best_qoe);

    oracle_fill_request_queue(
        player, q, best_seq, L, abr->bitrates, rates_count, chunk_dur);

    int choice = xqc_abr_clamp_rep_index(
        xqc_abr_request_queue_head_rep_index(q), rates_count);

    const xqc_request_state_t *head = oracle_q_peek_nth(q, 0);
    int hv = head ? head->video_index : -1;
    double hbuf = hv >= 0 && hv < VIDEO_SIZE ? state.buffer_s[hv] : 0.0;
    LOGI("OracleMPC",
         "decision => %d bitrate=%.3fMbps bw=%.3fMbps head_v=%d buffer=%.3fs qoe=%.3f cost=%.3lfms",
         choice, abr->bitrates[choice] / 1000.0, bw_mbps, hv, hbuf,
         best_qoe, ((double)(xplayer_now_usec() - start)) / 1000.0);

    return choice;
}
