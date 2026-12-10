#ifndef TEKIXQUIC_XQUIC_PATH_H
#define TEKIXQUIC_XQUIC_PATH_H

#include "xquic_socket.h"
#include "xquic_common.h"
#include <event.h>

#ifdef __cplusplus

extern "C"{
#endif

int client_init_user_path(xqc_cli_user_conn_t *user_conn, int net_type, int path_seq, uint64_t path_id);

void client_conn_create_path(const xqc_cid_t *cid, void *conn_user_data);

void client_idle_callback(struct ev_loop *main_loop, ev_timer *io_t, int what);

void client_socket_event_callback(struct ev_loop *main_loop, ev_io *io_w, int what);

void client_path_removed(const xqc_cid_t *scid, uint64_t path_id, void *conn_user_data);

#ifdef __cplusplus
}
#endif
#endif //TEKIXQUIC_XQUIC_PATH_H
