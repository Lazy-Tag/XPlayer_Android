#include <ctype.h>
#include "xquic_h3_ctrl.h"
#include "xquic_h3_callbacks.h"

/**
 * 发送h3的内容
 * @param user_stream
 * @return
 */
ssize_t client_send_h3_content(xqc_cli_user_stream_t *user_stream) {
    ssize_t ret = 0;
    if (!user_stream->hdr_sent) {
        if (user_stream->start_time == 0) {
            user_stream->start_time = xqc_now();
        }

        int fin = 0;
        if (user_stream->send_body == NULL) {
            fin = 1;
        }

        ret = xqc_h3_request_send_headers(user_stream->h3_request, &user_stream->h3_hdrs, fin);
        if (ret < 0) {
            LOGE("client send h3 headers error size=%zd", ret);
        } else {
            LOGD("client send h3 headers success size=%zd", ret);
            if (user_stream->send_body == NULL) {
                user_stream->hdr_sent = 1;
                LOGW("client send h3 content warn,send body is NULL");
                return ret;
            }
        }

        if (user_stream->send_offset < user_stream->send_body_len) {
            ret = xqc_h3_request_send_body(user_stream->h3_request,
                                           (unsigned char *) user_stream->send_body +
                                           user_stream->send_offset,
                                           user_stream->send_body_len -
                                           user_stream->send_offset,
                                           1);
            if (ret == -XQC_EAGAIN) {
                return 0;
            } else if (ret < 0) {
                LOGW("client send h3 body error size=%zd", ret);
                return -1;
            } else {
                user_stream->send_offset += ret;
                LOGD("client send h3 body success size=%zd", ret);
                if (user_stream->send_offset >= user_stream->send_body_len) {
                    user_stream->hdr_sent = 1;
                }
            }
        }
    }
    return ret;
}

static int
hdr_name_eq(const xqc_http_header_t *h, const char *name)
{
    /* xqc_http_header_t: h->name.iov_base / iov_len */
    size_t nlen = strlen(name);
    if (h->name.iov_len != nlen) return 0;
    return (memcmp(h->name.iov_base, name, nlen) == 0);
}

static const xqc_http_header_t *
req_find_hdr(const xqc_cli_request_t *req, const char *name)
{
    if (req == NULL || req->count <= 0) return NULL;
    for (int i = 0; i < req->count; ++i) {
        if (hdr_name_eq(&req->headers[i], name)) {
            return &req->headers[i];
        }
    }
    return NULL;
}

static int
hdr_parse_int_value(const xqc_http_header_t *h, int *out)
{
    if (h == NULL || out == NULL) return -1;
    if (h->value.iov_base == NULL || h->value.iov_len == 0) return -1;

    /* value 不是以 '\0' 结尾的，所以复制一份 */
    char buf[64];
    size_t len = h->value.iov_len;
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, h->value.iov_base, len);
    buf[len] = '\0';

    /* 去掉前后空白 */
    char *s = buf;
    while (*s && isspace((unsigned char)*s)) s++;

    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);

    if (errno != 0) return -1;
    if (end == s) return -1; /* 没解析出数字 */

    *out = (int)v;
    return 0;
}

/**
 * 发送h3请求
 * @param user_conn
 * @param args
 * @return
 */
ssize_t client_send_h3_requests(xqc_cli_user_conn_t *user_conn,
                                xqc_cli_user_stream_t *user_stream,
                                xqc_cli_request_t *req)
{
    DEBUG;

    xqc_stream_settings_t settings = { .recv_rate_bytes_per_sec = 0 };

    /* 创建请求 */
    user_stream->h3_request = xqc_h3_request_create(user_conn->ctx->engine,
                                                    &user_conn->cid,
                                                    &settings,
                                                    user_stream);
    if (user_stream->h3_request == NULL) {
        LOGE("xqc h3 request create error");
        return -1;
    }

    /* ✅ 1) 从 h3_request 拿 stream_id，并写入 user_conn->stream_ids */
    uint64_t sid = xqc_h3_stream_id(user_stream->h3_request);

    /* ========= 2) 从 req->headers 解析 video/chunk ========= */
    int video_index = -1;
    int chunk_index = -1;
    int rep_index   = -1;

    if (req != NULL) {
        const xqc_http_header_t *hv = req_find_hdr(req, "x-video-index");
        const xqc_http_header_t *hc = req_find_hdr(req, "x-chunk-index");
        const xqc_http_header_t *hr = req_find_hdr(req, "x-rep-index");

        if (hv && hdr_parse_int_value(hv, &video_index) != 0) video_index = -1;
        if (hc && hdr_parse_int_value(hc, &chunk_index) != 0) chunk_index = -1;
        if (hr && hdr_parse_int_value(hr, &rep_index)   != 0) rep_index   = -1;

        if (video_index >= 0 && video_index < VIDEO_SIZE &&
            chunk_index >= 0 && chunk_index < CHUNK_SIZE)
        {
            user_conn->stream_infos[video_index]= (int)sid, 0;
            LOGI("[map] stream_id=%" PRIu64 " => v=%d c=%d rep=%d",
                 sid, video_index, chunk_index, rep_index);
        } else {
            LOGW("[map] stream_id=%" PRIu64 " but missing/invalid x-video-index/x-chunk-index (v=%d c=%d)",
                 sid, video_index, chunk_index);
        }
    } else {
        LOGW("[map] req is NULL, stream_id=%" PRIu64 " not recorded", sid);
    }

    xqc_cli_user_data_params_t *user_params = &(user_conn->ctx->args->user_params);

    if (user_params->header_count > 0 && req != NULL) {

        if (req->count > 0) {
            /* req 自己已经准备好了 headers（注意：不要再包含 x-video-index/x-chunk-index） */
            user_stream->h3_hdrs.headers = req->headers;
            user_stream->h3_hdrs.count   = req->count;

        } else {
            LOGI("=========== request head start =================");
            for (int i = 0; i < user_params->header_count; ++i) {
                req->headers[i].name.iov_base  = (void *) user_params->headers[i].name;
                req->headers[i].name.iov_len   = user_params->headers[i].name_len;

                req->headers[i].value.iov_base = (void *) user_params->headers[i].value;
                req->headers[i].value.iov_len  = user_params->headers[i].value_len;

                req->headers[i].flags          = user_params->headers[i].flags;

                LOGI("--> %s, %s",
                     (char *) req->headers[i].name.iov_base,
                     (char *) req->headers[i].value.iov_base);
            }
            LOGD("============ request head end ================");

            user_stream->h3_hdrs.headers = req->headers;
            user_stream->h3_hdrs.count   = user_params->header_count;
        }

        /* 发送 h3 内容 */
        return client_send_h3_content(user_stream);
    }

    return 0;
}

/**
 * send ping
 * @param user_conn
 * @return
 */
ssize_t client_send_H3_ping(xqc_cli_user_conn_t *user_conn, char *ping_user_data) {
    xqc_h3_conn_send_ping(user_conn->ctx->engine, &user_conn->cid, ping_user_data);
    return 0;
}