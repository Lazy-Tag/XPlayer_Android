#ifndef XQC_DOWNLOADER_H
#define XQC_DOWNLOADER_H

#include <stddef.h>
#include <stdint.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>

#include <unistd.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/socket.h>

#include <event2/event.h>

#include <xquic/xqc_http3.h>

#include "xplayer_types.h"
#include "xqc_args.h"

#define XQC_PLAYER_TOKEN_LEN 8192

/* 取消请求的 error_code（on_complete 里可以识别是“主动中断”） */
#define XQC_DL_ERR_CANCELLED 1

/* XQUIC closed the request/connection before the application completed it. */
#define XQC_DL_ERR_CONNECTION_CLOSED 2

/* 请求头（用于请求时传入） */
typedef struct {
    const char *name;
    const char *value;
} xqc_downloader_header_t;

/* 响应头视图（用于回调中查看） */
typedef struct {
    const char *name;
    const char *value;
} xqc_downloader_header_view_t;

typedef struct {
    const xqc_downloader_header_view_t *headers;
    size_t count;
} xqc_downloader_resp_headers_t;

/* 请求描述：既用于 send() 入参，也用于回调里返回 */
typedef struct {
    const char *method;                      /* e.g. "GET" */
    const char *url;                         /* e.g. "https://host:port/path" */

    const xqc_downloader_header_t *headers;  /* 额外请求头，可以为 NULL */
    size_t headers_count;                    /* headers 数量，0 为无额外头 */

    ssize_t recv_len;                        /* 已接收 body 长度 */
    void   *user_tag;                        /* 用户自定义指针，原样带回 */
    xqc_h3_request_t *h3_request;

    xqc_request_type_t request_type;         /* MPD_FILE/VIDEO_CHUNK 等 */
    int video_index;
    int chunk_index;
    int rep_index;

    uint64_t response_header_rtt_usec;

    int recv_fin;
} xqc_downloader_request_t;

/* 一些简单的统计数据 */
typedef struct {
    uint64_t     recv_body_size;
    uint64_t     out_of_order_count;
    double       elapsed_sec;    /* 整个请求时间（秒） */
    const char  *assembling_delay;
    uint64_t     stream_id;
} xqc_downloader_stats_t;

/* 回调类型 */
typedef void (*xqc_downloader_on_header_pt)(
    xqc_downloader_t *dl,
    const xqc_downloader_request_t *req,
    const xqc_downloader_resp_headers_t *headers,
    void *user_ctx);

typedef void (*xqc_downloader_on_body_pt)(
    xqc_downloader_t *dl,
    xqc_downloader_request_t *req,
    const uint8_t *data, size_t len,
    void *user_ctx,
    uint8_t *fin);

typedef void (*xqc_downloader_on_complete_pt)(
    xqc_downloader_t *dl,
    const xqc_downloader_request_t *req,
    int error_code,                                  /* 0=正常完成，非0=错误/取消 */
    const xqc_downloader_stats_t *stats,             /* 正常完成时可能有统计数据 */
    void *user_ctx);

typedef void (*xqc_downloader_qoe_update_pt)(
    size_t total_bandwidth,
    const uint64_t *path_ids,
    const uint64_t *path_bandwidth_bps,
    size_t path_count,
    void *user_ctx);

typedef void (*xqc_downloader_task_pt)(void *user_ctx);

/* 回调集合 */
typedef struct {
    xqc_downloader_on_header_pt   on_response_header;
    xqc_downloader_on_body_pt     on_response_body;
    xqc_downloader_on_complete_pt on_response_complete;
    xqc_downloader_qoe_update_pt  qoe_update;
} xqc_downloader_callbacks_t;

xqc_downloader_t *
xqc_downloader_create(xqc_player_client_args_t *args,
                      const xqc_downloader_callbacks_t *cbs,
                      void *user_ctx);

int
xqc_downloader_send(xqc_downloader_t *dl,
                    const xqc_downloader_request_t *req,
                    uint64_t *stream_id);

int
xqc_downloader_cancel_video(xqc_downloader_t *dl, int video_index);

int
xqc_downloader_cancel_video_before_chunk(xqc_downloader_t *dl,
                                         int video_index,
                                         int before_chunk);

/* Owner-loop-only variants used by serialized interactive playback events. */
int xqc_downloader_cancel_video_now(xqc_downloader_t *dl, int video_index);
int xqc_downloader_cancel_video_before_chunk_now(xqc_downloader_t *dl,
                                                  int video_index,
                                                  int before_chunk);

int
xqc_downloader_run(xqc_downloader_t *dl);

/* Thread-safe: wake the downloader owner loop and make dispatch return. */
int
xqc_downloader_stop(xqc_downloader_t *dl);

int
xqc_downloader_post(xqc_downloader_t *dl,
                    xqc_downloader_task_pt task,
                    void *user_ctx);

void
xqc_downloader_set_break_on_idle(xqc_downloader_t *dl, int break_on_idle);

void
xqc_downloader_update_qoe(xqc_downloader_t *dl,
                          xqc_conn_qoe_state_t qoe_state);

int
xqc_downloader_update_network(xqc_downloader_t *dl, int network_type,
                              int available, uint64_t network_handle);

void
xqc_downloader_destroy(xqc_downloader_t *dl);

#endif /* XQC_DOWNLOADER_H */
