#ifndef XPLAYER_IDLE_CHECKER_H
#define XPLAYER_IDLE_CHECKER_H

#include "xplayer_types.h"

void xqc_player_idle_begin(xqc_player_ctx_t *xplayer);
void xqc_player_idle_end(xqc_player_ctx_t *xplayer);
double xqc_player_get_idle_time_s(xqc_player_ctx_t *xplayer);
void xqc_player_post_one_pending_chunk(xqc_player_ctx_t *xplayer);

int  xqc_player_start_retry_thread(xqc_player_ctx_t *xplayer);
void xqc_player_stop_retry_thread(xqc_player_ctx_t *xplayer);

#endif /* XPLAYER_IDLE_CHECKER_H */
