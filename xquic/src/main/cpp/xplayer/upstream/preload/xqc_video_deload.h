#ifndef XQC_VIDEO_DELOAD_H
#define XQC_VIDEO_DELOAD_H

#include "xplayer_types.h"

int xqc_deload_rebuild_request_queue(xqc_player_ctx_t *player);
int xqc_deload_pick_video(xqc_player_ctx_t *player,
                          int *video_index,
                          int *chunk_index,
                          double *video_demand,
                          double *sum_demand);
int xqc_preload_select_deload(xqc_player_ctx_t *player);

#endif /* XQC_VIDEO_DELOAD_H */
