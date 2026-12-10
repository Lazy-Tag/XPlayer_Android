#include "xqc_preload.h"

#include "xplayer_ctx.h"

int
xqc_preload_select(xqc_player_ctx_t *player)
{
    if (!player) return -1;

    xqc_preload_select_pt select = player->config.preload_select;
    if (!select || select == xqc_preload_select) {
        select = xqc_preload_select_dashlet;
    }

    return select(player);
}

int
xqc_video_select(xqc_player_ctx_t *player)
{
    return xqc_preload_select(player);
}
