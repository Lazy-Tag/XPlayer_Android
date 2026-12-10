#include "xqc_smdp_allocation.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xqc_mpd.h"
#include "xqc_smdp_abr.h"
#include "xqc_smdp_abr_cache.h"
#include "xqc_smdp_opt.h"
#include "xqc_smdp_config.h"
#include "xqc_smdp_state.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>

static void
xqc_smdp_root_clear_slot(xqc_inflight_t *a)
{
    if (!a) return;
    memset(a, 0, sizeof(*a));
    a->video_index = -1;
    a->chunk_index = -1;
    a->rep_index = -1;
}

#if XQC_SMDP_LOG_FULL_IO
static const char *
xqc_smdp_video_state_name(xqc_video_state_t state)
{
    switch (state) {
    case XQC_VIDEO_PAUSING:      return "PAUSING";
    case XQC_VIDEO_TRANSMITTING: return "TRANSMITTING";
    case XQC_VIDEO_FINISH:       return "FINISH";
    default:                     return "UNKNOWN";
    }
}

static const char *
xqc_smdp_chunk_state_name(xqc_chunk_state_t state)
{
    switch (state) {
    case XQC_CHUNK_PENDING:     return "PENDING";
    case XQC_CHUNK_INFLIGHT:    return "INFLIGHT";
    case XQC_CHUNK_INIT_FINISH: return "INIT_FINISH";
    case XQC_CHUNK_DOWNLOADED:  return "DOWNLOADED";
    default:                    return "UNKNOWN";
    }
}

static int
xqc_smdp_should_log_player_video(const xqc_player_ctx_t *player,
                                 const xqc_video_ctx_t *video,
                                 int vid,
                                 int curr,
                                 int k)
{
    if (!player || !video || vid < 0) return 0;

    int limit = xqc_player_download_video_count(player);
    if (vid >= limit) return 0;
    if (vid >= curr && vid <= curr + k) return 1;

    xqc_video_state_t state =
        atomic_load_explicit(&video->state, memory_order_acquire);
    if (state == XQC_VIDEO_TRANSMITTING) return 1;
    return xqc_video_get_inflight_chunk_index(video) >= 0;
}

static void
xqc_smdp_log_player_input(const xqc_player_ctx_t *player,
                          double B_total_bps,
                          int horizon,
                          double effective_delay_s)
{
    if (!player) return;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    int k = xqc_smdp_clamp_k(player->config.smdp_k);
    int limit = xqc_player_download_video_count(player);
    double dur = player->duration;
    if (!(dur > 0.0) || !isfinite(dur)) dur = XPLAYER_DURATION;

    LOGI("SMDP_IO",
         "PLAYER_INPUT B=%.9fMbps horizon=%d delay=%.9fs curr=%d "
         "k=%d duration=%.9fs download_videos=%d first_chunk_done=%d "
         "next_req_seq=%" PRIu64,
         B_total_bps * XQC_BPS_TO_Mbps, horizon, effective_delay_s,
         curr, k, dur, limit,
         atomic_load_explicit(&player->first_chunk_completed,
                              memory_order_acquire),
         atomic_load_explicit(&player->next_request_seq,
                              memory_order_acquire));

    int nr = xqc_abr_ladder_n(player);
    for (int r = 0; r < nr; ++r) {
        LOGI("SMDP_IO", "PLAYER_RATE idx=%d bitrate=%.9fMbps",
             r, xqc_abr_ladder_mbps_at(player, r));
    }

    for (int vid = 0; vid < limit && vid < VIDEO_SIZE; ++vid) {
        xqc_video_ctx_t *video = player->videos[vid];
        if (!xqc_smdp_should_log_player_video(player, video, vid, curr, k)) {
            continue;
        }

        xqc_video_state_t vstate =
            atomic_load_explicit(&video->state, memory_order_acquire);
        double buffer_s = video->video_ts - video->played_ts;
        if (!isfinite(buffer_s) || buffer_s < 0.0) buffer_s = 0.0;
        int next_pending = xqc_video_next_pending_chunk_index(video);
        int first_inflight = xqc_video_get_inflight_chunk_index(video);
        const xqc_switch_model_t *switch_model =
            xqc_get_switch_model(player, vid);
        int switch_id = xqc_switch_model_loaded_id(switch_model);
        const char *switch_file =
            (switch_model && switch_model->loaded_file)
            ? switch_model->loaded_file : "-";

        LOGI("SMDP_IO",
             "PLAYER_VIDEO idx=%d state=%s wall=%.9fs played=%.9fs "
             "video_ts=%.9fs buffer=%.9fs consumed=%d trans=%d "
             "last_rep=%d next_pending=%d first_inflight=%d "
             "chunk_count=%d stream=%" PRIu64 " switch_id=%d "
             "switch_file=%s",
             vid, xqc_smdp_video_state_name(vstate),
             video->wall_ts, video->played_ts, video->video_ts, buffer_s,
             video->consumed_index, video->trans_index,
             video->last_rep_index, next_pending, first_inflight,
             video->chunk_count, video->stream_id, switch_id, switch_file);

        for (int c = 0; c < video->chunk_count; ++c) {
            xqc_chunk_t *chunk = video->chunks ? video->chunks[c] : NULL;
            if (!chunk) continue;

            xqc_chunk_state_t cstate =
                atomic_load_explicit(&chunk->state, memory_order_acquire);
            if (!xqc_chunk_state_is_inflight(cstate)
                && cstate != XQC_CHUNK_DOWNLOADED)
            {
                continue;
            }

            double rep_mbps = chunk->rep
                              ? (double)chunk->rep->bandwidth * XQC_BPS_TO_Mbps
                              : 0.0;
            int rep = chunk->rep ? xqc_ladder_nearest_index(player, rep_mbps) : -1;
            size_t remain = chunk->request_size > chunk->recv_size
                            ? chunk->request_size - chunk->recv_size
                            : 0;
            double done_ratio = chunk->request_size > 0
                                ? (double)chunk->recv_size
                                  / (double)chunk->request_size
                                : 0.0;
            LOGI("SMDP_IO",
                 "PLAYER_CHUNK video=%d chunk=%d state=%s rep=%d bitrate=%.9fMbps "
                 "request=%zu recv=%zu remain=%zu done=%.9f "
                 "request_seq=%" PRIu64 " first_frame_ready=%d "
                 "pipeline=%d",
                 vid, c, xqc_smdp_chunk_state_name(cstate), rep, rep_mbps,
                 chunk->request_size, chunk->recv_size, remain, done_ratio,
                 chunk->request_seq,
                 atomic_load_explicit(&chunk->first_frame_ready,
                                      memory_order_acquire),
                 atomic_load_explicit(&chunk->pipeline_triggered,
                                      memory_order_acquire));
        }
    }
}

static void
xqc_smdp_log_allocation_result(const char *reason,
                               const xqc_smdp_state_t *s,
                               double B_total_bps,
                               const double out_Bi[VIDEO_SIZE],
                               int horizon)
{
    if (!s || !out_Bi) return;

    int k = xqc_smdp_clamp_k(s->k);
    LOGI("SMDP_IO",
         "ALLOC_OUT reason=%s B=%.9fMbps horizon=%d k=%d curr=%d",
         reason ? reason : "unknown", B_total_bps * XQC_BPS_TO_Mbps,
         horizon, k, s->curr_vidx);

    for (int slot = 0; slot < k; ++slot) {
        const xqc_inflight_t *a = &s->a[slot];
        if (!a->valid) continue;
        int vid = a->video_index;
        double ratio = (vid >= 0 && vid < VIDEO_SIZE) ? out_Bi[vid] : 0.0;
        LOGI("SMDP_IO",
             "ALLOC_VIDEO slot=%d video=%d chunk=%d ratio=%.9f bw=%.9fMbps",
             slot, vid, a->chunk_index, ratio,
             ratio * B_total_bps * XQC_BPS_TO_Mbps);
    }
}
#endif

static int
xqc_smdp_root_slot_is_real_inflight(const xqc_player_ctx_t *player,
                                    const xqc_inflight_t *a)
{
    if (!player || !a || !a->valid) return 0;

    int vid = a->video_index;
    if (vid < 0 || vid >= VIDEO_SIZE) return 0;

    xqc_video_ctx_t *vc = player->videos[vid];
    if (!vc) return 0;

    xqc_video_state_t st =
        atomic_load_explicit(&vc->state, memory_order_relaxed);
    if (st == XQC_VIDEO_FINISH) return 0;

    return xqc_video_get_inflight_chunk_index(vc) == a->chunk_index;
}

static void
xqc_smdp_root_clear_non_inflight_slots(const xqc_player_ctx_t *player,
                                       xqc_smdp_state_t *s)
{
    if (!player || !s) return;

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (xqc_smdp_root_slot_is_real_inflight(player, &s->a[i])) {
            continue;
        }
        xqc_smdp_root_clear_slot(&s->a[i]);
    }
}

static int
xqc_smdp_low_buffer_guard_video(const xqc_player_ctx_t *player,
                                const xqc_smdp_state_t *s)
{
#if XQC_LOW_BUFFER_BW_GUARD
    if (!player || !s) return -1;

    int curr = s->curr_vidx;
    if (curr < 0 || curr >= VIDEO_SIZE) return -1;

    double buf = s->buffer_s[curr];
    if (!isfinite(buf) || buf < 0.0) buf = 0.0;
    if (buf >= XQC_LOW_BUFFER_BW_GUARD_THRESHOLD_S) return -1;

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (s->a[i].valid && s->a[i].video_index == curr) {
            return curr;
        }
    }

    return -1;
#else
    (void)player;
    (void)s;
    return -1;
#endif
}

#if XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS
static double
xqc_smdp_root_done_bits(const xqc_inflight_t *a)
{
    if (!a || !(a->total_bits > 0.0)) return 0.0;
    double done = a->total_bits - a->remain_bits;
    if (!isfinite(done) || done < 0.0) done = 0.0;
    if (done > a->total_bits) done = a->total_bits;
    return done;
}

static void
xqc_smdp_root_advance_slot(xqc_smdp_state_t *s,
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

    double done_before = xqc_smdp_root_done_bits(a);
    double done_after = xqc_smdp_root_done_bits(a) + progress_bits;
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
xqc_smdp_root_advance_step(xqc_smdp_state_t *s,
                           double dt_wall,
                           const double B_slot_bps[XQC_FIXED_K])
{
    if (!s || !(dt_wall > 0.0) || !isfinite(dt_wall)) return;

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

        double bi = B_slot_bps ? B_slot_bps[i] : 0.0;
        if (!isfinite(bi) || bi < 0.0) bi = 0.0;

        double old_remain = s->a[i].remain_bits;
        if (!(old_remain > 0.0)) {
            s->a[i].remain_bits = 1.0;
            continue;
        }

        xqc_smdp_root_advance_slot(s, i, dt_wall, bi, cv,
                                   cv_buffer_before);
        double next_remain = s->a[i].remain_bits;
        if (bi > XQC_EPS && next_remain <= XQC_EPS) {
            next_remain = 1.0;
        }
        s->a[i].remain_bits = next_remain;
    }
}

static void
xqc_smdp_root_advance_with_old_allocation(const xqc_player_ctx_t *player,
                                          xqc_smdp_state_t *s,
                                          double B_total_bps,
                                          double effective_delay_s)
{
    if (!player || !s) return;
    if (!(effective_delay_s > 0.0) || !isfinite(effective_delay_s)) return;
    if (!(B_total_bps > 0.0) || !isfinite(B_total_bps)) return;

    int k = xqc_smdp_clamp_k(s->k);
    double B_slot_bps[XQC_FIXED_K] = {0.0};
    double ratio_sum = 0.0;
    int active = 0;

    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;

        int vid = s->a[i].video_index;
        if (vid < 0 || vid >= VIDEO_SIZE) continue;

        double ratio = player->video_bw_allocation[vid];
        if (!isfinite(ratio) || ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;

        B_slot_bps[i] = ratio;
        ratio_sum += ratio;
        active++;
    }

    if (active <= 0) return;

    if (ratio_sum > XQC_EPS) {
        for (int i = 0; i < k; ++i) {
            if (!s->a[i].valid) continue;
            B_slot_bps[i] = B_total_bps * (B_slot_bps[i] / ratio_sum);
        }
    } else {
        double equal = B_total_bps / (double)active;
        for (int i = 0; i < k; ++i) {
            if (s->a[i].valid) B_slot_bps[i] = equal;
        }
    }

    xqc_smdp_root_advance_step(s, effective_delay_s, B_slot_bps);
}
#endif

int
xqc_player_allocate_bandwidth_smdp(xqc_player_ctx_t *player,
                                   double B_total_bps,
                                   double out_Bi[VIDEO_SIZE],
                                   int horizon,
                                   double effective_delay_s)
{
    if (!player || !out_Bi) return -1;
    if (!player->abr) return -1;
    if (xqc_abr_ladder_n(player) <= 0) return -1;

#if XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS
    if (!(effective_delay_s > 0.0) || !isfinite(effective_delay_s)) {
        effective_delay_s = 0.0;
    }
#else
    (void)effective_delay_s;
#endif

    for (int i = 0; i < VIDEO_SIZE; ++i) out_Bi[i] = 0.0;

#if XQC_SMDP_LOG_FULL_IO
    xqc_smdp_log_player_input(player, B_total_bps, horizon,
                              effective_delay_s);
#endif

    xqc_smdp_state_t s;
    xqc_smdp_state_init_from_player(&s, player, B_total_bps);
    xqc_smdp_root_clear_non_inflight_slots(player, &s);
#if XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS
    xqc_smdp_root_advance_with_old_allocation(player, &s, B_total_bps,
                                              effective_delay_s);
#endif

    xqc_usec_t start = xplayer_now_usec();

    int k = xqc_smdp_clamp_k(s.k);
    int tx_vid[XQC_FIXED_K];
    for (int i = 0; i < XQC_FIXED_K; ++i) tx_vid[i] = -1;
    int m = 0;
    for (int i = 0; i < k && m < XQC_FIXED_K; ++i) {
        if (!s.a[i].valid) continue;
        int vid = s.a[i].video_index;
        if (vid < 0 || vid >= VIDEO_SIZE) continue;
        tx_vid[m++] = vid;
    }

    if (m <= 0) {
#if XQC_SMDP_LOG_FULL_IO
        xqc_smdp_log_allocation_result("no_stream", &s, B_total_bps,
                                       out_Bi, horizon);
#endif
        return 0;
    }
    int guard_vid = xqc_smdp_low_buffer_guard_video(player, &s);
    if (guard_vid >= 0) {
        out_Bi[guard_vid] = 1.0;
#if XQC_SMDP_LOG_FULL_IO
        xqc_smdp_log_allocation_result("low_buffer_guard", &s, B_total_bps,
                                       out_Bi, horizon);
#endif
        LOGI("SMDP", "K=%d|V[%d]: %.3fMbps|LowBufferGuard=1|H=%d",
             k, guard_vid, B_total_bps * XQC_BPS_TO_Mbps, horizon);
        return 1;
    }

    if (m == 1) {
        out_Bi[tx_vid[0]] = 1.0;
#if XQC_SMDP_LOG_FULL_IO
        xqc_smdp_log_allocation_result("single_stream", &s, B_total_bps,
                                       out_Bi, horizon);
#endif
        return 1;
    }

    xqc_bb_ctx_t bb = { .best_score = -DBL_MAX };

    xqc_smdp_abr_cache_reset();

    double bestB[XQC_FIXED_K] = {0};
    xqc_value_t bestV = xqc_smdp_opt_value_bb(player, &s, B_total_bps,
                                              horizon, effective_delay_s,
                                              bestB, &bb);

    double sum_ratio = 0.0;
    int wrote = 0;
    for (int slot = 0; slot < k; ++slot) {
        if (!s.a[slot].valid) continue;
        int vid = s.a[slot].video_index;
        if (vid < 0 || vid >= VIDEO_SIZE) continue;
        double ratio = (B_total_bps > XQC_EPS) ? (bestB[slot] / B_total_bps) : 0.0;
        ratio = clamp(ratio, 0.0, 1.0);
        out_Bi[vid] = ratio;
        sum_ratio += ratio;
        wrote++;
    }

    if (wrote <= 0 || sum_ratio <= XQC_EPS) {
        double rr = 1.0 / (double)m;
        for (int i = 0; i < m; ++i) {
            if (tx_vid[i] >= 0 && tx_vid[i] < VIDEO_SIZE) out_Bi[tx_vid[i]] = rr;
        }
        wrote = m;
    } else if (fabs(sum_ratio - 1.0) > 1e-6) {
        for (int i = 0; i < VIDEO_SIZE; ++i) {
            if (out_Bi[i] > 0.0) out_Bi[i] /= sum_ratio;
        }
    }

#if XQC_SMDP_LOG_FULL_IO
    xqc_smdp_log_allocation_result("optimized", &s, B_total_bps,
                                   out_Bi, horizon);
#endif

    char alloc_buf[256];
    size_t off = 0;
    alloc_buf[0] = '\0';
    for (int slot = 0; slot < k && off < sizeof(alloc_buf); ++slot) {
        if (!s.a[slot].valid) continue;
        int vid = s.a[slot].video_index;
        double ratio = (vid >= 0 && vid < VIDEO_SIZE) ? out_Bi[vid] : 0.0;
        int n = snprintf(alloc_buf + off, sizeof(alloc_buf) - off,
                         "%sV[%d]: %.3fMbps", off ? "|" : "",
                         vid, ratio * B_total_bps * XQC_BPS_TO_Mbps);
        if (n < 0) break;
        if ((size_t)n >= sizeof(alloc_buf) - off) {
            off = sizeof(alloc_buf) - 1;
            break;
        }
        off += (size_t)n;
    }

#if XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS
    LOGI("SMDP",
         "K=%d|%s|Score=%.4f|bb=%.4f|cost=%.3lfms|H=%d|Delay=%.3lfms",
         k, alloc_buf, bestV.score, bb.best_score,
         ((double)xplayer_now_usec() - start) / 1e3, horizon,
         effective_delay_s * 1e3);
#else
    LOGI("SMDP", "K=%d|%s|Score=%.4f|bb=%.4f|cost=%.3lfms|H=%d",
         k, alloc_buf, bestV.score, bb.best_score,
         ((double)xplayer_now_usec() - start) / 1e3, horizon);
#endif

    return wrote;
}
