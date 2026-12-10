#ifndef XQC_VIDEO_DEMAND_H
#define XQC_VIDEO_DEMAND_H

#include <stdio.h>

#include "xplayer_types.h"

/* ====== Hyper-params ====== */
#define DEMAND_ALPHA        4.0     /* Sigmoid 斜率 */
#define DEMAND_BETA         0.30    /* Sigmoid 平移 */
#define EFFECT_CHUNK        3.00    /* 靠前Chunk效益放大 */
#define EFFECT_DEFAULT      1.00
#define DEMAND_MIN_TAIL_S   3.0     /* 残余观看时长下限 */
#define DEMAND_MAX_TAIL_S   60.0    /* 残余观看时长上限（防抖） */
#define EPS_SMALL           1e-9

int xqc_dashlet_rebuild_request_queue(xqc_player_ctx_t *player);
int xqc_preload_select_dashlet(xqc_player_ctx_t *player);

#endif /* XQC_VIDEO_DEMAND_H */
