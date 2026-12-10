#ifndef XQC_PRELOAD_H
#define XQC_PRELOAD_H

#include "xplayer_types.h"

int xqc_preload_select(xqc_player_ctx_t *player);
int xqc_video_select(xqc_player_ctx_t *player);

int xqc_preload_select_dashlet(xqc_player_ctx_t *player);
int xqc_preload_select_deload(xqc_player_ctx_t *player);
int xqc_preload_select_amphi(xqc_player_ctx_t *player);
int xqc_preload_select_oracle(xqc_player_ctx_t *player);
int xqc_preload_select_gamora(xqc_player_ctx_t *player);

#endif /* XQC_PRELOAD_H */
