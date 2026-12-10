#ifndef XQC_SMDP_ABR_H
#define XQC_SMDP_ABR_H

#include "xqc_smdp_common.h"
#include "xplayer_types.h"

int    xqc_abr_ladder_n(const xqc_player_ctx_t *player);
double xqc_abr_ladder_mbps_at(const xqc_player_ctx_t *player, int idx);
double xqc_abr_ladder_max_mbps(const xqc_player_ctx_t *player);
double xqc_abr_video_action_mbps_at(const xqc_player_ctx_t *player,
                                    int video_index,
                                    int action_index);

double xqc_abr_utility(double bitrate_mbps);
double xqc_abr_util_at(const xqc_player_ctx_t *player, int idx);
double xqc_abr_video_util_at(const xqc_player_ctx_t *player,
                             int video_index,
                             int action_index);

int xqc_ladder_nearest_index(const xqc_player_ctx_t *player, double mbps);

#endif /* XQC_SMDP_ABR_H */
