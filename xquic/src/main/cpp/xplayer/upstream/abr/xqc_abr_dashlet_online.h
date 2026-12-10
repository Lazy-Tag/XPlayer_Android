#ifndef XQC_ABR_DASHLET_ONLINE_H
#define XQC_ABR_DASHLET_ONLINE_H

#include "xplayer_types.h"

/*
 * Dashlet reference ABR:
 * assign bitrate by target chunk size, matching reference/Dashlet dash_sv().
 */
int xqc_abr_select_dashlet(xqc_player_ctx_t *player);

#endif /* XQC_ABR_DASHLET_ONLINE_H */
