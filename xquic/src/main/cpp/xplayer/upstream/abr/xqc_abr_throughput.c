#include "xqc_abr_throughput.h"

#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_request_queue.h"
#include "xqc_preload.h"
#include "xqc_video_ctx.h"

#include <stdatomic.h>

static int
xqc_abr_throughput_uses_weighted_sample(const xqc_player_ctx_t *player)
{
#if XQC_AMPHI_ABR_WEIGHTED_BW_SAMPLE
    (void)player;
    return 1;
#else
    (void)player;
    return 0;
#endif
}

static double
xqc_abr_throughput_robust_bw_mbps(const xqc_player_ctx_t *player,
                                  double *raw_bw_mbps_out,
                                  double *robust_err_out,
                                  int *weighted_out)
{
    if (weighted_out) {
        *weighted_out = xqc_abr_throughput_uses_weighted_sample(player);
    }
    if (raw_bw_mbps_out) *raw_bw_mbps_out = MIN_BW_Mbps;
    if (robust_err_out) *robust_err_out = 0.0;
    if (!player || !player->abr) return MIN_BW_Mbps;

    return xqc_abr_bw_estimate(
        &player->abr->bw_estimator,
        MIN_BW_Mbps,
        1,
        raw_bw_mbps_out,
        robust_err_out);
}

static int
xqc_abr_throughput_select_rep_for_bw(const xqc_player_ctx_t *player,
                                     int video_index,
                                     double bw_mbps)
{
    if (!player || !player->abr) return 0;

    xqc_abr_ctx_t *abr = player->abr;
    int rates_count = abr->bitrate_nums;
    if (rates_count <= 0) {
        int curr = atomic_load_explicit(&player->curr_index,
                                        memory_order_acquire);
        xqc_video_ctx_t *video =
            (curr >= 0 && curr < VIDEO_SIZE) ? player->videos[curr] : NULL;
        if (video) rates_count = video->rep_count;
    }
    if (rates_count <= 0) return 0;
    if (rates_count > MAX_BITRATES) rates_count = MAX_BITRATES;

    int rep = 0;
    for (int i = 1; i < rates_count; ++i) {
        double br_kbps = xqc_abr_video_action_bitrate_kbps(
            player, video_index, i);
        if (!(br_kbps > 0.0)) br_kbps = abr->bitrates[i];
        double br_mbps = br_kbps / 1000.0;
        if (br_mbps <= bw_mbps) {
            rep = i;
        }
    }

    return rep;
}

int
xqc_abr_throughput_select_rep(const xqc_player_ctx_t *player)
{
    double bw_mbps = xqc_abr_throughput_robust_bw_mbps(
        player, NULL, NULL, NULL);
    int curr = player ? atomic_load_explicit(&player->curr_index,
                                              memory_order_acquire) : 0;
    return xqc_abr_throughput_select_rep_for_bw(player, curr, bw_mbps);
}

int
xqc_abr_select_throughput(xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 0;

    xqc_abr_ctx_t *abr = player->abr;
    int rates_count = abr->bitrate_nums;
    if (rates_count <= 0) {
        int curr = atomic_load_explicit(&player->curr_index,
                                        memory_order_acquire);
        xqc_video_ctx_t *video =
            (curr >= 0 && curr < VIDEO_SIZE) ? player->videos[curr] : NULL;
        if (video) rates_count = video->rep_count;
    }
    if (rates_count <= 0) return 0;
    if (rates_count > MAX_BITRATES) rates_count = MAX_BITRATES;

    int weighted = 0;
    double raw_bw_mbps = MIN_BW_Mbps;
    double robust_err = 0.0;
    double bw_mbps = xqc_abr_throughput_robust_bw_mbps(
        player, &raw_bw_mbps, &robust_err, &weighted);
    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    int rep = xqc_abr_throughput_select_rep_for_bw(
        player, curr, bw_mbps);

    double chunk_duration_s = player->duration;
    if (!(chunk_duration_s > 1e-9)) chunk_duration_s = XPLAYER_DURATION;
    if (!(chunk_duration_s > 1e-9)) chunk_duration_s = 1.0;

    xqc_request_queue_t *q = &player->request_queue;
    int assigned = 0;
    if (q->data && q->capacity > 0) {
        for (size_t i = 0; i < q->size; ++i) {
            size_t idx = (q->head + i) % q->capacity;
            xqc_request_state_t *req = &q->data[idx];
            req->duration = chunk_duration_s;
            if (req->is_inflight) continue;

            req->rep_index = xqc_abr_throughput_select_rep_for_bw(
                player, req->video_index, bw_mbps);
            req->request_size = xqc_abr_video_action_chunk_bytes(
                player, req->video_index, req->chunk_index,
                req->rep_index,
                chunk_duration_s);
            if (assigned == 0) rep = req->rep_index;
            assigned++;
        }
    }

    LOGI("ThroughputABR",
         "raw_bw=%.3fMbps robust_bw=%.3fMbps max_err=%.3f "
         "rep=%d bitrate=%.3fMbps assigned=%d weighted=%d",
         raw_bw_mbps, bw_mbps, robust_err, rep,
         xqc_abr_video_action_bitrate_kbps(player, curr, rep) / 1000.0,
         assigned, weighted);
    return rep;
}
