#include "xquic_path.h"

/**
 * socket 事件回调
 * @param main_loop
 * @param io_w
 * @param what
 */
void client_socket_event_callback(struct ev_loop *main_loop, ev_io *io_w, int what) {
    //DEBUG;
    xqc_cli_user_conn_t *user_conn = (xqc_cli_user_conn_t *) io_w->data;
    int fd = io_w->fd;
    if (what & EV_READ) {
        client_socket_read_handler(user_conn, fd);
    } else if (what & EV_WRITE) {
        client_socket_write_handler(user_conn, fd);
    } else {
        LOGE("socket event callback error,unKnow what:%d", what);
    }
}


/**
 * socket 超时后关闭流
 * @param main_loop
 * @param io_t
 * @param what
 */
void client_idle_callback(struct ev_loop *main_loop, ev_timer *io_t, int what) {
    //DEBUG;
    xqc_cli_user_conn_t *user_conn = (xqc_cli_user_conn_t *) io_t->data;

    if (xqc_now() - user_conn->last_sock_read_time >=
        (uint64_t) user_conn->ctx->args->net_cfg.conn_timeout * 1000000) {
        int rc = 0;
        if (user_conn->ctx->args->quic_cfg.alpn_type == ALPN_H3) {
            rc = xqc_h3_conn_close(user_conn->ctx->engine, &user_conn->cid);
        } else {
            rc = xqc_conn_close(user_conn->ctx->engine, &user_conn->cid);
        }

        if (rc != XQC_OK) {
            LOGW("client idle callback,close conn error");
            //return;
        }

        LOGW("connect timeout(%ds), task failed, total task_cnt: %d, req_fin_cnt: %d, req_sent_cnt: %d, req_create_cnt: %d\n",
             user_conn->ctx->args->net_cfg.conn_timeout,
             user_conn->ctx->task_ctx.tasks[user_conn->task->task_idx].req_cnt,
             user_conn->ctx->task_ctx.schedule.schedule_info[user_conn->task->task_idx].req_fin_cnt,
             user_conn->ctx->task_ctx.schedule.schedule_info[user_conn->task->task_idx].req_sent_cnt,
             user_conn->ctx->task_ctx.schedule.schedule_info[user_conn->task->task_idx].req_create_cnt);

        //修改为失败状态
        user_conn->ctx->task_ctx.schedule.schedule_info[user_conn->task->task_idx].status = TASK_STATUS_FAILED;

        /* call back to client */
        char err_msg[214];
        sprintf(err_msg, "connect timeout(%ds)", user_conn->ctx->args->net_cfg.conn_timeout);
        callback_data_to_client(user_conn, XQC_ERROR, err_msg, strlen(err_msg), NULL,1);
    }
}

int client_init_user_path(xqc_cli_user_conn_t *user_conn, int net_type, int path_seq, uint64_t path_id) {
    xqc_cli_ctx_t *ctx = user_conn->ctx;
    xqc_cli_user_path_t *user_path = &user_conn->paths[path_seq];

    /* create the initial path */
    user_path->fd = client_create_socket(user_path, net_type, &ctx->args->net_cfg, path_seq);
    if (user_path->fd < 0) {
        LOGE("xqc_create_socket error\n");
        return -1;
    }

    user_path->rebind_fd = -1;

    /*socket event*/
    user_path->ev_socket.data = user_conn;
    ev_io_init(&user_path->ev_socket, client_socket_event_callback, user_path->fd,
               EV_READ);
    ev_io_start(ctx->eb, &user_path->ev_socket);

    /*xquic timer */
    user_path->ev_timeout.data = user_conn;
    ev_timer_init(&user_path->ev_timeout, client_idle_callback, ctx->args->net_cfg.conn_timeout, 0);
    ev_timer_start(ctx->eb, &user_path->ev_timeout);

    user_conn->active_path_cnt++;
    user_conn->total_path_cnt++;
    user_path->is_active = 1;
    user_path->user_conn = user_conn;
    user_path->path_id = path_id;

    return 0;
}

void client_conn_create_path(const xqc_cid_t *cid, void *conn_user_data) {
    LOGD("ready to create path notify");

    xqc_cli_user_conn_t *user_conn = conn_user_data;
    xqc_cli_ctx_t *ctx = user_conn->ctx;

    uint64_t path_id;
    int ret, backup = 0;
    int active_ifcnt = (ctx->args->net_cfg.wifiHandler > 0) + (ctx->args->net_cfg.lteHandler > 0);

    if (user_conn->active_path_cnt < ctx->args->quic_cfg.init_max_path_id) {
        uint8_t net_type = !ctx->args->net_cfg.wifiHandler || ctx->args->net_cfg.is_wifi_used;
        xqc_path_type_t path_type = net_type? XQC_LINK_CELL : XQC_LINK_WIFI;
        LOGD("path type: %s", (path_type == XQC_LINK_CELL) ? "cell" : "wifi");

        ret = xqc_conn_create_path(ctx->engine, path_type, &(user_conn->cid), &path_id, backup);
        if (ret < 0) {
            LOGE("not support mp, xqc_conn_create_path err = %d\n", ret);
            return;
        }

        ret = client_init_user_path(user_conn, net_type, user_conn->total_path_cnt, path_id);

        if (ret < 0) {
            xqc_conn_close_path(ctx->engine, &(user_conn->cid), path_id);
            return;
        }

        user_conn->path_create_time = xqc_now();
    }
}

void client_path_removed(const xqc_cid_t *scid, uint64_t path_id, void *conn_user_data) {
    xqc_cli_user_conn_t *user_conn = conn_user_data;
    xqc_cli_ctx_t *ctx = user_conn->ctx;
    int i;
    for (i = 0; i < user_conn->total_path_cnt; i++) {
        if (user_conn->paths[i].is_active && user_conn->paths[i].path_id == path_id) {
            user_conn->paths[i].is_active = 0;
            user_conn->active_path_cnt--;
            /* remove event handle */
            ev_io_stop(ctx->eb, &user_conn->paths[i].ev_socket);
            ev_timer_stop(ctx->eb, &user_conn->paths[i].ev_timeout);
            /* close socket */
            close(user_conn->paths[i].fd);
            LOGD("No.%d path removed id = %lu", i, path_id);
        }
    }
}
