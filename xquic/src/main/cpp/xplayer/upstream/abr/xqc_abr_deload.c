#include "xqc_abr_deload.h"

#include "xqc_abr_dashlet_mpc.h"

int
xqc_abr_select_deload(xqc_player_ctx_t *player)
{
    return xqc_abr_select_mpc(player);
}
