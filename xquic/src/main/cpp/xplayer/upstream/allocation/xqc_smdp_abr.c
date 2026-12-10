#include "xqc_smdp_abr.h"
#include "xplayer_ctx.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"

int
xqc_abr_ladder_n(const xqc_player_ctx_t *player)
{
    return (player && player->abr) ? (int)player->abr->bitrate_nums : 0;
}

double
xqc_abr_ladder_mbps_at(const xqc_player_ctx_t *player, int idx)
{
    double kbps = (double)player->abr->bitrates[idx];
    return kbps / 1000.0;
}

double
xqc_abr_ladder_max_mbps(const xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return 1.0;

    return xqc_abr_player_max_media_bitrate_mbps(player, 1.0);
}

double
xqc_abr_video_action_mbps_at(const xqc_player_ctx_t *player,
                             int video_index,
                             int action_index)
{
    return xqc_abr_video_action_bitrate_kbps(
        player, video_index, action_index) / 1000.0;
}

double
xqc_abr_utility(double bitrate_mbps)
{
    return bitrate_mbps;
}

double
xqc_abr_util_at(const xqc_player_ctx_t *player, int idx)
{
    return xqc_abr_utility(xqc_abr_ladder_mbps_at(player, idx));
}

double
xqc_abr_video_util_at(const xqc_player_ctx_t *player,
                      int video_index,
                      int action_index)
{
    return xqc_abr_utility(xqc_abr_video_action_mbps_at(
        player, video_index, action_index));
}

int
xqc_ladder_nearest_index(const xqc_player_ctx_t *player, double mbps)
{
    int n = xqc_abr_ladder_n(player);
    int best = 0;
    double best_d = DBL_MAX;
    for (int i = 0; i < n; ++i) {
        double v = xqc_abr_ladder_mbps_at(player, i);
        double d = mbps - v;
        if (d < 0.0) d = -d;
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}
