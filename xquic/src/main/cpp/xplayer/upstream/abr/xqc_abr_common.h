#ifndef XQC_ABR_COMMON_H
#define XQC_ABR_COMMON_H

#include "xqc_abr_bandwidth_estimator.h"
#include "xplayer_util.h"
#include "xplayer_types.h"

#define MAX_BITRATES 64

typedef struct xqc_abr_ctx_s {
    double bitrates[MAX_BITRATES];

    xqc_abr_bandwidth_estimator_t bw_estimator;

    double avg_chunk_request_sec;
    int    chunk_finish_samples;

    int bitrate_nums;
    int switches;
} xqc_abr_ctx_t;

/* Stable six-action decision space used by all algorithms and the trained
 * Gamora model. Each action is mapped by quality rank to a video's local
 * 1-6-representation media ladder before a request is sent. */
void xqc_abr_init_action_ladder(xqc_abr_ctx_t *abr);

/* 默认调度入口：调用 player->config.abr_select 指向的具体 ABR 实现 */
int xqc_abr_select(xqc_player_ctx_t *player);

/* 更新吞吐窗口；返回 0 表示本次 sample 被跳过 */
double xqc_abr_update(xqc_player_ctx_t *player, double last_tp_mbps);
double xqc_abr_update_weighted(xqc_player_ctx_t *player,
                               double last_tp_mbps,
                               double sample_weight);

#endif /* XQC_ABR_COMMON_H */
