#ifndef XPLAYER_CONSUMER_H
#define XPLAYER_CONSUMER_H

#include "xplayer_qoe.h"
#include "xplayer_types.h"

void *xqc_player_consumer_thread(void *arg);
int xqc_player_start_consumer(void *arg);
void xqc_player_request_stop(xqc_player_ctx_t *xplayer);
int xqc_player_join_consumer(xqc_player_ctx_t *xplayer);
int xqc_player_is_stopping(const xqc_player_ctx_t *xplayer);
void xqc_log_qoe(xqc_player_ctx_t *player);

#endif /* XPLAYER_CONSUMER_H */
