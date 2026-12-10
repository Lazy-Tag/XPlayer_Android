#include "xquic_socket.h"
#include "xquic_url.h"

/**
 * 解析服务器地址
 * @param cfg
 * @return
 */
int client_parse_server_addr(xqc_cli_net_config_t *cfg, const char *url,
                             xqc_cli_user_data_params_t *user_params) {

    if (xqc_cli_parse_url_authority(url, cfg->host, sizeof(cfg->host),
                                    &cfg->server_port) != 0)
    {
        const char *err_msg = "invalid HTTP(S) URL authority";
        LOGE("%s", err_msg);
        callback_data_to_client_2(user_params, XQC_ERROR, (char *)err_msg, 1);
        return -1;
    }
    char s_port[6] = {0};
    snprintf(s_port, sizeof(s_port), "%u", (unsigned)cfg->server_port);

    /* set hit for hostname resolve */
    struct addrinfo hints = {0};
    memset(&hints, 0, sizeof(struct addrinfo));
    hints.ai_family = AF_UNSPEC;        /* allow IPv4 or IPv6 */
    hints.ai_socktype = SOCK_DGRAM;     /* datagram socket */
    hints.ai_flags = AI_NUMERICSERV;    /* service is always a numeric port */
    hints.ai_protocol = 0;              /* Any protocol */
    hints.ai_canonname = NULL;
    hints.ai_addr = NULL;
    hints.ai_next = NULL;

    /* resolve server's ip from hostname */
    struct addrinfo *result = NULL;
    int rv = getaddrinfo(cfg->host, s_port, &hints, &result);
    if (rv != 0) {
        char err_msg[1024];
        snprintf(err_msg, sizeof(err_msg),
                 "get addr info from hostname:%s, host:%s, port:%u",
                 gai_strerror(rv), cfg->host, (unsigned)cfg->server_port);
        LOGE("%s\n", err_msg);
        callback_data_to_client_2(user_params, XQC_ERROR, err_msg,1);
        return -1;
    }
    memcpy(&cfg->addr, result->ai_addr, result->ai_addrlen);
    cfg->addr_len = result->ai_addrlen;

    /* convert to string */
    if (result->ai_family == AF_INET6) {
        inet_ntop(result->ai_family, &(((struct sockaddr_in6 *) result->ai_addr)->sin6_addr),
                  cfg->server_addr, sizeof(cfg->server_addr));
    } else {
        inet_ntop(result->ai_family, &(((struct sockaddr_in *) result->ai_addr)->sin_addr),
                  cfg->server_addr, sizeof(cfg->server_addr));
    }

    LOGI("client parse server addr server[%s] addr:%s:%d", cfg->host, cfg->server_addr,
         cfg->server_port);
    freeaddrinfo(result);
    return 0;
}

/**
 * 创建socket 链接
 * @param user_path
 * @param cfg
 * @return
 */
int client_create_socket(xqc_cli_user_path_t *user_path, int net_type, xqc_cli_net_config_t *cfg, int path_seq) {
    DEBUG;

    int size = 0;
    int fd = 0;
    int ret;

    struct sockaddr *addr = (struct sockaddr *) &cfg->addr;
    fd = socket(addr->sa_family, SOCK_DGRAM, 0);
    if (fd < 0) {
        LOGE("create socket failed,erron:%d", errno);
        return -1;
    }
    if (fcntl(fd, F_SETFL, O_NONBLOCK) == -1) {
        LOGE("set socket nonblock failed,errno:%d", errno);
        goto err;
    }

    size = 1 * 1024 * 1024;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(int)) < 0) {
        LOGE("setsockopt failed,errno:%d", errno);
        goto err;
    }

    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(int)) < 0) {
        LOGE("setsockopt failed,errno:%d", errno);
        goto err;
    }

    net_handle_t handler = net_type ? cfg->lteHandler : cfg->wifiHandler;
    if (android_setsocknetwork(handler, fd) < 0) {
        LOGE("bind network handler error!");
        goto err;
    }
    if (net_type) {
        cfg->is_lte_used = 1;
    } else {
        cfg->is_wifi_used = 1;
    }

    //connect can use send（not sendto） to improve performance
    if (connect(fd, (struct sockaddr *) addr, cfg->addr_len) < 0) {
        LOGE("connect socket failed, errno: %d\n", errno);
        goto err;
    }

    return fd;

    err:
    close(fd);
    return -1;
}


ssize_t client_write_socket(const unsigned char *buf, size_t size,
                            const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user) {
   return client_write_socket_ex(0, buf, size, peer_addr, peer_addrlen, user);
}

ssize_t client_write_socket_ex(uint64_t path_id, const unsigned char *buf, size_t size,
                            const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user) {
    //DEBUG;
    xqc_cli_user_conn_t *user_conn = (xqc_cli_user_conn_t *) user;
    ssize_t res = 0;

    xqc_cli_user_path_t *user_path = NULL;
    int i;

    for (i = 0; i < user_conn->total_path_cnt; i++) {
        if (user_conn->paths[i].is_active
            && user_conn->paths[i].path_id == path_id)
        {
            user_path = &user_conn->paths[i];
        }
    }

    if (user_path == NULL) {
        for (i = 0; i < user_conn->total_path_cnt; i++) {
            if (user_conn->paths[i].is_active) {
                user_path = &user_conn->paths[i];
                break;
            }
        }
    }
    if (user_path == NULL) {
        LOGE("path %"PRIu64" is not available!", path_id);
        return XQC_SOCKET_ERROR;
    }

    do {
        errno = 0;
        // res = sendto(user_path->fd, buf, size, 0, peer_addr, peer_addrlen);
        res = send(user_path->fd, buf, size, 0);//note：need connect before
        if (res < 0) {
            char err_msg[214];
            sprintf(err_msg, "write socket err %zd %s ,fd:%d, buf:%p, size:%zu, server_add:%s", res,
                    strerror(errno), user_path->fd, buf, size,
                    user_conn->ctx->args->net_cfg.server_addr);
            LOGE("%s", err_msg);
            if (errno == EAGAIN) {
                res = XQC_SOCKET_EAGAIN;
            }
        }
        user_path->last_sock_op_time = xqc_now();
    } while ((res < 0) && (errno == EINTR));
    return res;
}


/**
 * socket读取数据
 * @param user_conn
 */
void client_socket_read_handler(xqc_cli_user_conn_t *user_conn, int fd) {
    ssize_t recv_size = 0;
    ssize_t recv_sum = 0;

    struct sockaddr_storage addr;
    unsigned char packet_buf[XQC_PACKET_TMP_BUF_LEN];
    int i;
    xqc_cli_user_path_t *user_path = NULL;
    for (i = 0; i < user_conn->total_path_cnt; i++) {
        if (user_conn->paths[i].is_active
            && user_conn->paths[i].fd == fd)
        {
            user_path = &user_conn->paths[i];
        }
    }

    if (user_path == NULL) {
        return;
    }

    do {
        socklen_t addr_len = sizeof(addr);
        recv_size = recvfrom(user_path->fd, packet_buf, sizeof(packet_buf), 0, (
                struct sockaddr *) &addr, &addr_len);
        if (recv_size < 0 && errno == EAGAIN) {
            //LOGE("recvfrom error recv_size=%d and errno == EAGAIN",recv_size);
            break;
        }

        if (recv_size <= 0) {
            LOGE("recvfrom error recv_size=%zd", recv_size);
            break;
        }

        user_path->local_addrlen = sizeof(struct sockaddr_in6);
        xqc_int_t ret = getsockname(user_path->fd, (struct sockaddr*)&user_path->local_addr,
                                    &user_path->local_addrlen);
        if (ret != 0) {
            LOGE("get_socket_name error,error:%d", errno);
        }

        recv_sum += recv_size;
        uint64_t recv_time = xqc_now();
        user_path->last_sock_op_time = recv_time;
        ret = xqc_engine_packet_process(user_conn->ctx->engine, packet_buf, recv_size,
                                      (struct sockaddr *)(&user_path->local_addr),
                                      user_path->local_addrlen, (struct sockaddr *)(&addr),
                                      addr_len, (xqc_msec_t)recv_time,
                                      user_conn);
        if (ret != XQC_OK)
        {
            char err_msg[214];
            sprintf(err_msg, "xqc_engine_packet_process error (%d)", ret);
            LOGE("%s", err_msg);
            callback_data_to_client(user_conn, ret, err_msg, strlen(err_msg), NULL,1);
            return;
        }

    } while (recv_size > 0);

    xqc_engine_finish_recv(user_conn->ctx->engine);
}

/**
 * socket 写
 * @param user_conn
 */
void client_socket_write_handler(xqc_cli_user_conn_t *user_conn, int fd) {
    DEBUG;
    // xqc_conn_continue_send(user_conn->ctx->engine, &user_conn->cid);
}
