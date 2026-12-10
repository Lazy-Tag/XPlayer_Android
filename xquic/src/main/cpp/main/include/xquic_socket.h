//
// Created by yqy on 2022/3/23.
//

#include "xquic_common.h"

#ifndef _Hncluded_XQUIC_SOCKET
#define _Hncluded_XQUIC_SOCKET

#ifdef __cplusplus

extern "C"{
#endif

int client_parse_server_addr(xqc_cli_net_config_t *cfg, const char *url,
                             xqc_cli_user_data_params_t *user_params);

int client_create_socket(xqc_cli_user_path_t *user_path, int net_type, xqc_cli_net_config_t *cfg, int path_seq);

ssize_t client_write_socket(const unsigned char *buf, size_t size,
                            const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user);

ssize_t client_write_socket_ex(uint64_t path_id, const unsigned char *buf, size_t size,
                            const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user);

void client_socket_read_handler(xqc_cli_user_conn_t *user_conn, int fd);

void client_socket_write_handler(xqc_cli_user_conn_t *user_conn, int fd);

#ifdef __cplusplus
}
#endif
#endif