#ifndef XQC_VIDEO_GAMORA_H
#define XQC_VIDEO_GAMORA_H

#include "xplayer_types.h"

int xqc_preload_select_gamora(xqc_player_ctx_t *player);
int xqc_gamora_native_worker_start(xqc_player_ctx_t *player);
void xqc_gamora_native_worker_stop(xqc_player_ctx_t *player);

#endif /* XQC_VIDEO_GAMORA_H */
