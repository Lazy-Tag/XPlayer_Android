#include "xqc_abr_common.h"

#include "xqc_abr_dashlet_mpc.h"
#include "xplayer_config.h"
#include "xplayer_ctx.h"
#include "xplayer_log.h"

/* ========================= ABR select ========================= */

static int
xqc_abr_force_initial_chunk0(xqc_player_ctx_t *player)
{
    if (!player) return 0;

    xqc_request_queue_t *q = &player->request_queue;
    if (!q->data || q->size == 0 || q->capacity == 0) return 0;

    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        xqc_request_state_t *req = &q->data[idx];
        if (req->video_index == 0 && req->chunk_index == 0) {
            req->rep_index = 0;
            LOGI("ABR", "fixed initial chunk: Video=0 Chunk=0 Rep=0");
            return 1;
        }
    }

    return 0;
}

int
xqc_abr_select(xqc_player_ctx_t *player)
{
    if (!player) return 0;

    if (xqc_abr_force_initial_chunk0(player)) {
        return 0;
    }

    xqc_abr_select_pt select = player->config.abr_select;
    if (!select || select == xqc_abr_select) {
        select = xqc_abr_select_mpc;
    }
    return select(player);
}

double
xqc_abr_update(xqc_player_ctx_t *player, double last_tp_mbps)
{
    return xqc_abr_update_weighted(player, last_tp_mbps, 1.0);
}

double
xqc_abr_update_weighted(xqc_player_ctx_t *player,
                        double last_tp_mbps,
                        double sample_weight)
{
    xqc_abr_ctx_t *abr_info = player->abr;

    xqc_abr_bandwidth_update_t update;
    double bw_est = xqc_abr_bw_update_weighted(
        &abr_info->bw_estimator, last_tp_mbps, sample_weight,
        MIN_BW_Mbps, 1, &update);

    if (update.discarded) {
        LOGI("ABR Update",
             "Discarded sample: Predicted=%.2fMbps | Measured=%.2fMbps | "
             "Err=%.3f | RawErr=%.3f | Threshold=%.3f",
             update.predicted_mbps, update.measured_mbps,
             update.relative_error, update.uncapped_relative_error,
             XQC_ABR_MAX_RELATIVE_ERROR);
        return 0.0;
    }

    LOGI("ABR Update",
         "Predicted=%.2fMbps | Measured=%.2fMbps | Err=%.3f | Estimate=%.2fMbps",
         update.predicted_mbps, update.measured_mbps,
         update.relative_error, update.raw_estimate_mbps);

    return bw_est;
}
