#include "xqc_downloader.h"
#include "xplayer_log.h"
#if !defined(__ANDROID__)
#include <net/if.h>   /* struct ifreq, SO_BINDTODEVICE */
#endif
#include <pthread.h>
#include <stddef.h>
#if defined(__ANDROID__)
#include <android/multinetwork.h>
#endif

/* ======================= 内部结构定义 ======================= */

typedef struct {
    char     scheme[8];   /* "http" / "https" */
    char     host[256];   /* 不含端口 */
    uint16_t port;        /* 例：8443 */
    char     path[1024];  /* 以 / 开头的路径 */
} xqc_dl_url_t;

/* 前向声明 */
typedef struct xqc_dl_stream_s xqc_dl_stream_t;
typedef struct xqc_dl_task_s xqc_dl_task_t;

/* 最多支持多少条 path，根据需要可以调大 */
#define XQC_DL_MAX_PATHS 4
#define XQC_DL_PATH_RATE_SAMPLE_INTERVAL_US 100000u

typedef struct xqc_dl_path_rate_sample_s {
    uint64_t path_id;
    uint64_t received_bytes;
    uint64_t sampled_at_us;
    uint64_t bandwidth_bps;
    int initialized;
} xqc_dl_path_rate_sample_t;

typedef struct xqc_dl_path_s {
    int fd;
    struct event *ev_socket;

    struct sockaddr_storage local_addr;
    socklen_t               local_addrlen;

    uint64_t path_id;
    uint64_t last_sock_op_time;
    int      is_active;
    uint8_t  first_send_logged;
    uint8_t  first_recv_logged;
} xqc_dl_path_t;

struct xqc_downloader_s {
    /* libevent */
    struct event_base *eb;
    struct event      *ev_engine;
    struct event      *ev_wakeup;
    int                wake_pipe[2];

    /* paths */
    xqc_dl_path_t paths[XQC_DL_MAX_PATHS];
    int           total_path_cnt;
    int           active_path_cnt;

    /* 远端地址（所有 path 共享同一个 peer） */
    struct sockaddr_storage peer_addr;
    socklen_t               peer_addrlen;

    /* xquic engine + 连接 */
    xqc_engine_t *engine;
    xqc_h3_conn_t *h3_conn;
    xqc_cid_t     cid;

    /* 基础 URL（来自第一个请求的 URL） */
    xqc_dl_url_t base_url;

    /* 回调与上层上下文 */
    xqc_downloader_callbacks_t cbs;
    void *user_ctx;

    /* 在飞请求数量 */
    int inflight;
    int break_on_idle;
    xqc_dl_stream_t *active_streams;
    xqc_dl_stream_t *all_streams;

    pthread_mutex_t task_lock;
    int             task_lock_inited;
    xqc_dl_task_t  *task_head;
    xqc_dl_task_t  *task_tail;

    /* 连接是否已经关闭 */
    int closed;
    int destroying;
    int terminal_error;
    uint64_t cancel_generation;

    /* 连接参数（包含 net_cfg.iflist 等） */
    xqc_player_client_args_t *args;
    uint64_t network_handles[3];
    uint8_t  network_available[3];

    /* Application-byte receive rate calculated independently for each QUIC
     * path from consecutive connection-stat snapshots. */
    xqc_dl_path_rate_sample_t path_rate_samples[XQC_MAX_PATHS_COUNT];
};

/* 每个请求对应一个 stream 的内部结构 */
struct xqc_dl_stream_s {
    xqc_downloader_t *dl;

    xqc_h3_request_t   *h3_request;
    xqc_http_headers_t  h3_hdrs;
    xqc_http_header_t  *hdr_buf;
    size_t              hdr_cnt;
    char              **extra_hdr_name_dup;
    char              **extra_hdr_value_dup;
    size_t              extra_hdr_dup_count;

    char   *authority_dup;  /* "host:port" 的堆内存副本 */

    int      hdr_sent;
    uint8_t  recv_fin;
    uint64_t start_time; /* xplayer_now_usec() */

    /* 请求描述（和回调里的一致） */
    xqc_downloader_request_t req;

    /* 为 :path 准备的本地副本 */
    char path[1024];

    xqc_dl_stream_t *next_active;
    int              active_linked;
    xqc_dl_stream_t *next_all;
    int              all_linked;
    uint8_t          finishing;
    uint8_t          finished;
    uint8_t          counted_inflight;
    uint8_t          close_requested;
    uint64_t         stream_id;
    uint8_t          stream_id_valid;
    uint64_t         cancel_generation;
};

static int
xqc_dl_stream_id(xqc_dl_stream_t *s, uint64_t *stream_id)
{
    if (!s || !stream_id) {
        return -1;
    }

    if (s->stream_id_valid) {
        *stream_id = s->stream_id;
        return 0;
    }
    if (!s->h3_request) return -1;

    *stream_id = (uint64_t)xqc_h3_stream_id(s->h3_request);
    s->stream_id = *stream_id;
    s->stream_id_valid = 1;
    return 0;
}

static void
xqc_dl_stream_free_header_storage(xqc_dl_stream_t *s)
{
    if (!s) return;

    if (s->extra_hdr_name_dup) {
        for (size_t i = 0; i < s->extra_hdr_dup_count; ++i) {
            free(s->extra_hdr_name_dup[i]);
        }
        free(s->extra_hdr_name_dup);
        s->extra_hdr_name_dup = NULL;
    }
    if (s->extra_hdr_value_dup) {
        for (size_t i = 0; i < s->extra_hdr_dup_count; ++i) {
            free(s->extra_hdr_value_dup[i]);
        }
        free(s->extra_hdr_value_dup);
        s->extra_hdr_value_dup = NULL;
    }
    s->extra_hdr_dup_count = 0;

    if (s->hdr_buf) {
        free(s->hdr_buf);
        s->hdr_buf = NULL;
    }

    if (s->authority_dup) {
        free(s->authority_dup);
        s->authority_dup = NULL;
    }
}

struct xqc_dl_task_s {
    xqc_downloader_task_pt task;
    void                 *user_ctx;
    xqc_downloader_task_pt discard;
    xqc_dl_task_t        *next;
};

typedef struct {
    xqc_downloader_t *dl;
    int video_index;
    int before_chunk;
} xqc_dl_cancel_video_task_t;

static const char *
xqc_dl_network_kind_name(int network_type)
{
    switch (network_type) {
    case 0: return "wifi";
    case 1: return "cellular";
    case 2: return "other";
    default: return "unknown";
    }
}

static const char *
xqc_dl_request_kind_name(xqc_request_type_t request_type)
{
    switch (request_type) {
    case MPD_FILE: return "mpd";
    case VIDEO_INIT: return "init";
    case VIDEO_CHUNK: return "media";
    case AUDIO_INIT: return "audio_init";
    case AUDIO_CHUNK: return "audio_media";
    default: return "unknown";
    }
}

static void
xqc_dl_format_sockaddr(const struct sockaddr *addr, socklen_t addr_len,
                       char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    out[0] = '\0';
    if (!addr || addr_len == 0) {
        snprintf(out, out_len, "unavailable");
        return;
    }

    char host[128];
    char service[16];
    int rc = getnameinfo(addr, addr_len, host, sizeof(host),
                         service, sizeof(service),
                         NI_NUMERICHOST | NI_NUMERICSERV);
    if (rc != 0) {
        snprintf(out, out_len, "unavailable(gai=%d)", rc);
        return;
    }
    if (addr->sa_family == AF_INET6) {
        snprintf(out, out_len, "[%s]:%s", host, service);
    } else {
        snprintf(out, out_len, "%s:%s", host, service);
    }
}

/* ======================= 前向声明（修编译错误） ======================= */

static void xqc_dl_engine_event_cb(int fd, short what, void *arg);
static void xqc_dl_socket_read_cb(int fd, short what, void *arg);
static void xqc_dl_wakeup_cb(int fd, short what, void *arg);
static void xqc_dl_stream_finish(xqc_dl_stream_t *s, int error_code);
static void xqc_dl_stream_finish_internal(xqc_dl_stream_t *s,
                                          int error_code,
                                          int close_request,
                                          int collect_stats);
static void xqc_dl_fail_active_streams(xqc_downloader_t *dl,
                                       int error_code,
                                       int close_requests);
static int xqc_downloader_post_internal(xqc_downloader_t *dl,
                                        xqc_downloader_task_pt task,
                                        void *user_ctx,
                                        xqc_downloader_task_pt discard);

static xqc_usec_t
xqc_dl_packet_recv_time(void)
{
    return xplayer_xquic_now_usec();
}

static int
xqc_dl_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        flags = 0;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void
xqc_dl_free_pending_tasks(xqc_downloader_t *dl)
{
    if (!dl || !dl->task_lock_inited) {
        return;
    }

    pthread_mutex_lock(&dl->task_lock);
    xqc_dl_task_t *task = dl->task_head;
    dl->task_head = NULL;
    dl->task_tail = NULL;
    pthread_mutex_unlock(&dl->task_lock);

    while (task) {
        xqc_dl_task_t *next = task->next;
        if (task->discard) {
            task->discard(task->user_ctx);
        }
        free(task);
        task = next;
    }
}

static void
xqc_dl_cleanup_resources(xqc_downloader_t *dl)
{
    if (!dl) {
        return;
    }

    /* xqc_engine_destroy synchronously destroys outstanding H3 requests and
     * invokes their close callbacks.  The player can already have released
     * its videos/buffers by this point, so teardown callbacks must never be
     * forwarded upward. */
    dl->destroying = 1;
    dl->closed = 1;
    if (dl->engine) {
        xqc_engine_destroy(dl->engine);
        dl->engine = NULL;
    }

    /* Normally close_notify owns physical stream release.  Sweep only
     * abnormal leftovers after the engine can no longer call user_data. */
    while (dl->all_streams) {
        xqc_dl_stream_t *s = dl->all_streams;
        dl->all_streams = s->next_all;
        s->next_all = NULL;
        s->all_linked = 0;
        xqc_dl_stream_free_header_storage(s);
        free(s);
    }
    dl->active_streams = NULL;
    dl->inflight = 0;

    if (dl->ev_engine) {
        event_free(dl->ev_engine);
        dl->ev_engine = NULL;
    }

    if (dl->ev_wakeup) {
        event_del(dl->ev_wakeup);
        event_free(dl->ev_wakeup);
        dl->ev_wakeup = NULL;
    }

    if (dl->wake_pipe[0] >= 0) {
        close(dl->wake_pipe[0]);
        dl->wake_pipe[0] = -1;
    }
    if (dl->wake_pipe[1] >= 0) {
        close(dl->wake_pipe[1]);
        dl->wake_pipe[1] = -1;
    }

    for (int i = 0; i < dl->total_path_cnt; ++i) {
        xqc_dl_path_t *p = &dl->paths[i];
        if (p->ev_socket) {
            event_del(p->ev_socket);
            event_free(p->ev_socket);
            p->ev_socket = NULL;
        }
        if (p->fd >= 0) {
            close(p->fd);
            p->fd = -1;
        }
    }
    dl->total_path_cnt = 0;
    dl->active_path_cnt = 0;

    if (dl->eb) {
        event_base_free(dl->eb);
        dl->eb = NULL;
    }

    xqc_dl_free_pending_tasks(dl);
    if (dl->task_lock_inited) {
        pthread_mutex_destroy(&dl->task_lock);
        dl->task_lock_inited = 0;
    }
}

static void
xqc_dl_stream_link(xqc_downloader_t *dl, xqc_dl_stream_t *s)
{
    if (!dl || !s || s->active_linked) return;

    s->next_active = dl->active_streams;
    s->active_linked = 1;
    dl->active_streams = s;
}

static void
xqc_dl_stream_unlink(xqc_downloader_t *dl, xqc_dl_stream_t *s)
{
    if (!dl || !s || !s->active_linked) return;

    xqc_dl_stream_t **pp = &dl->active_streams;
    while (*pp) {
        if (*pp == s) {
            *pp = s->next_active;
            s->next_active = NULL;
            s->active_linked = 0;
            return;
        }
        pp = &(*pp)->next_active;
    }

    s->next_active = NULL;
    s->active_linked = 0;
}

static void
xqc_dl_stream_all_link(xqc_downloader_t *dl, xqc_dl_stream_t *s)
{
    if (!dl || !s || s->all_linked) return;

    s->next_all = dl->all_streams;
    s->all_linked = 1;
    dl->all_streams = s;
}

static void
xqc_dl_stream_all_unlink(xqc_downloader_t *dl, xqc_dl_stream_t *s)
{
    if (!dl || !s || !s->all_linked) return;

    xqc_dl_stream_t **pp = &dl->all_streams;
    while (*pp) {
        if (*pp == s) {
            *pp = s->next_all;
            s->next_all = NULL;
            s->all_linked = 0;
            return;
        }
        pp = &(*pp)->next_all;
    }

    s->next_all = NULL;
    s->all_linked = 0;
}

static void
xqc_dl_stream_release(xqc_dl_stream_t *s)
{
    if (!s) return;
    xqc_downloader_t *dl = s->dl;
    if (dl) {
        xqc_dl_stream_unlink(dl, s);
        xqc_dl_stream_all_unlink(dl, s);
    }
    xqc_dl_stream_free_header_storage(s);
    s->dl = NULL;
    free(s);
}

static int
xqc_dl_init_wakeup(xqc_downloader_t *dl)
{
    if (!dl || !dl->eb) {
        return -1;
    }

    if (pthread_mutex_init(&dl->task_lock, NULL) != 0) {
        LOGE("DL", "pthread_mutex_init task_lock failed");
        return -1;
    }
    dl->task_lock_inited = 1;

    if (pipe(dl->wake_pipe) < 0) {
        LOGE("DL", "pipe wakeup failed: %s", strerror(errno));
        return -1;
    }

    if (xqc_dl_set_nonblocking(dl->wake_pipe[0]) < 0 ||
        xqc_dl_set_nonblocking(dl->wake_pipe[1]) < 0)
    {
        LOGE("DL", "set wakeup pipe nonblocking failed: %s", strerror(errno));
        return -1;
    }

    dl->ev_wakeup = event_new(dl->eb, dl->wake_pipe[0],
                              EV_READ | EV_PERSIST,
                              xqc_dl_wakeup_cb, dl);
    if (!dl->ev_wakeup) {
        LOGE("DL", "event_new wakeup failed");
        return -1;
    }

    if (event_add(dl->ev_wakeup, NULL) < 0) {
        LOGE("DL", "event_add wakeup failed");
        return -1;
    }

    return 0;
}

/* ======================= 0-RTT 辅助工具函数 ======================= */

static int
xqc_dl_read_file_data(unsigned char *buf, size_t max_len, const char *file)
{
    int fd = open(file, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    ssize_t n = read(fd, buf, max_len);
    close(fd);
    return (int)n;
}

static int
xqc_dl_read_token(unsigned char *token, unsigned token_len)
{
    int fd = open(TOKEN_FILE, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    ssize_t n = read(fd, token, token_len);
    close(fd);
    return (int)n;
}

/* 和 xqc_player_init_0rtt 一样，把 session / tp / token 从文件读进 args->quic_cfg */
static void
xqc_dl_init_0rtt(xqc_player_client_args_t *args)
{
    int ret;

    /* read session ticket */
    ret = xqc_dl_read_file_data(args->quic_cfg.st,
                                MAX_SESSION_TICKET_LEN,
                                SESSION_TICKET_FILE);
    args->quic_cfg.st_len = ret > 0 ? ret : 0;

    /* read transport params */
    ret = xqc_dl_read_file_data(args->quic_cfg.tp,
                                MAX_TRANSPORT_PARAMS_LEN,
                                TRANSPORT_PARAMS_FILE);
    args->quic_cfg.tp_len = ret > 0 ? ret : 0;

    /* read token */
    ret = xqc_dl_read_token(args->quic_cfg.token, XQC_PLAYER_TOKEN_LEN);
    args->quic_cfg.token_len = ret > 0 ? ret : 0;
}

/* 和 xqc_player_init_conn_ssl_config 一样，把 st/tp 填进 conn_ssl_config */
static void
xqc_dl_init_conn_ssl_config(xqc_conn_ssl_config_t *conn_ssl_config,
                            xqc_player_client_args_t *args)
{
    memset(conn_ssl_config, 0, sizeof(*conn_ssl_config));

    if (args->quic_cfg.st_len < 0 || args->quic_cfg.tp_len < 0) {
        conn_ssl_config->session_ticket_data      = NULL;
        conn_ssl_config->transport_parameter_data = NULL;
    } else {
        conn_ssl_config->session_ticket_data      = args->quic_cfg.st;
        conn_ssl_config->session_ticket_len       = args->quic_cfg.st_len;
        conn_ssl_config->transport_parameter_data = args->quic_cfg.tp;
        conn_ssl_config->transport_parameter_data_len = args->quic_cfg.tp_len;
    }
}

/* ======================= 工具函数：解析 URL ======================= */

static int
xqc_dl_parse_url(const char *url, xqc_dl_url_t *out)
{
    if (!url || !out) return -1;
    memset(out, 0, sizeof(*out));

    const char *p = strstr(url, "://");
    if (!p) {
        LOGE("URL", "bad url: reason=missing_scheme");
        return -1;
    }

    size_t scheme_len = (size_t)(p - url);
    if (scheme_len >= sizeof(out->scheme)) {
        LOGE("URL", "scheme too long");
        return -1;
    }
    memcpy(out->scheme, url, scheme_len);
    out->scheme[scheme_len] = '\0';

    const char *host_begin = p + 3; /* skip "://" */
    const char *path_begin = strchr(host_begin, '/');
    const char *host_end   = path_begin ? path_begin : url + strlen(url);

    /* 解析 host:port */
    const char *colon = memchr(host_begin, ':', host_end - host_begin);
    if (colon) {
        size_t host_len = (size_t)(colon - host_begin);
        if (host_len >= sizeof(out->host)) {
            LOGE("URL", "host too long");
            return -1;
        }
        memcpy(out->host, host_begin, host_len);
        out->host[host_len] = '\0';

        char port_str[8] = {0};
        size_t port_len = (size_t)(host_end - colon - 1);
        if (port_len >= sizeof(port_str)) {
            LOGE("URL", "port too long");
            return -1;
        }
        memcpy(port_str, colon + 1, port_len);
        port_str[port_len] = '\0';
        out->port = (uint16_t)atoi(port_str);
    } else {
        size_t host_len = (size_t)(host_end - host_begin);
        if (host_len >= sizeof(out->host)) {
            LOGE("URL", "host too long");
            return -1;
        }
        memcpy(out->host, host_begin, host_len);
        out->host[host_len] = '\0';

        if (strcmp(out->scheme, "https") == 0) {
            out->port = 443;
        } else {
            out->port = 80;
        }
    }

    /* path */
    if (path_begin) {
        size_t path_len = strlen(path_begin);
        if (path_len >= sizeof(out->path)) {
            LOGE("URL", "path too long");
            return -1;
        }
        memcpy(out->path, path_begin, path_len + 1);
    } else {
        strcpy(out->path, "/");
    }

    return 0;
}

/* ======================= UDP socket & libevent （按 iflist 创建 socket） ======================= */

/* 根据 base_url 解析远端地址 + 创建 UDP socket，并根据 path_seq 绑定到指定 iflist */
static int
xqc_dl_create_udp_socket(xqc_downloader_t *dl, int path_seq,
                         struct sockaddr_storage *peer,
                         socklen_t *peerlen)
{
    const xqc_dl_url_t *url = &dl->base_url;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned int)url->port);

    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags    = 0;
    hints.ai_protocol = 0;

    int rv = getaddrinfo(url->host, port_str, &hints, &result);
    if (rv != 0) {
        LOGE("XPlayerNet",
             "event=dns_failed dl=%p path_seq=%d host=%s port=%s gai=%d "
             "detail=%s",
             (void *)dl, path_seq, url->host, port_str, rv,
             gai_strerror(rv));
        return -1;
    }

    int fd = -1;
    int network_slot = path_seq == 1 ? 1 : 0;
    struct addrinfo *rp;
    for (rp = result; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == -1) continue;
        LOGI("XPlayerNet",
             "event=socket_opened dl=%p path_seq=%d fd=%d family=%d "
             "kind=%s",
             (void *)dl, path_seq, fd, rp->ai_family,
             xqc_dl_network_kind_name(network_slot));

#if defined(__ANDROID__)
        if (dl->network_available[network_slot]
            && dl->network_handles[network_slot] != 0) {
            uint64_t handle = dl->network_handles[network_slot];
            int bind_rc = android_setsocknetwork((net_handle_t)handle, fd);
            int bind_errno = bind_rc == 0 ? 0 : errno;
            if (bind_rc == 0) {
                LOGI("XPlayerNet",
                     "event=socket_network_bind stage=create outcome=success "
                     "dl=%p kind=%s handle=0x%016" PRIx64 " path_seq=%d fd=%d "
                     "errno=0",
                     (void *)dl, xqc_dl_network_kind_name(network_slot),
                     handle, path_seq, fd);
            } else {
                LOGW("XPlayerNet",
                     "event=socket_network_bind stage=create outcome=failure "
                     "dl=%p kind=%s handle=0x%016" PRIx64 " path_seq=%d fd=%d "
                     "errno=%d",
                     (void *)dl, xqc_dl_network_kind_name(network_slot),
                     handle, path_seq, fd, bind_errno);
            }
        } else {
            LOGI("XPlayerNet",
                 "event=socket_network_bind stage=create outcome=skipped "
                 "reason=no_available_handle dl=%p kind=%s handle=0x%016" PRIx64
                 " path_seq=%d fd=%d",
                 (void *)dl, xqc_dl_network_kind_name(network_slot),
                 dl->network_handles[network_slot], path_seq, fd);
        }
#endif

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0) flags = 0;
        if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            fd = -1;
            continue;
        }

        int size = 1 * 1024 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));

        /* 根据 iflist 绑定到指定网卡（类似 xqc_player_create_socket） */
        if (dl->args && dl->args->net_cfg.ifcnt > 0 &&
            path_seq < dl->args->net_cfg.ifcnt) {
#if !defined(XQC_SYS_WINDOWS) && !defined(__ANDROID__)
            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name,
                    dl->args->net_cfg.iflist[path_seq],
                    sizeof(ifr.ifr_name) - 1);
#if !defined(__APPLE__)
            LOGI("Socket", "fd:%d bind to nic: %s",
                 fd, dl->args->net_cfg.iflist[path_seq]);
            if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
                           (char *)&ifr, sizeof(ifr)) < 0) {
                LOGE("Socket", "bind to nic error: %d, try sudo/root", errno);
                close(fd);
                fd = -1;
                continue;
            }
#endif
#endif
        }

        memcpy(peer, rp->ai_addr, rp->ai_addrlen);
        *peerlen = rp->ai_addrlen;
        char peer_text[192];
        xqc_dl_format_sockaddr(rp->ai_addr, (socklen_t)rp->ai_addrlen,
                               peer_text, sizeof(peer_text));
        LOGI("XPlayerNet",
             "event=dns_peer_selected dl=%p host=%s path_seq=%d kind=%s "
             "fd=%d peer=%s family=%d",
             (void *)dl, url->host, path_seq,
             xqc_dl_network_kind_name(network_slot), fd, peer_text,
             rp->ai_family);
        break;
    }

    freeaddrinfo(result);

    if (fd < 0) {
        LOGE("XPlayerNet",
             "event=socket_create_failed dl=%p path_seq=%d kind=%s",
             (void *)dl, path_seq,
             xqc_dl_network_kind_name(network_slot));
        return -1;
    }

    return fd;
}

/* 初始化第 0 条 path（对应 path_id=0，使用 iflist[0]） */
static int
xqc_dl_init_first_path(xqc_downloader_t *dl)
{
    memset(dl->paths, 0, sizeof(dl->paths));
    dl->total_path_cnt  = 0;
    dl->active_path_cnt = 0;

    struct sockaddr_storage peer;
    socklen_t peerlen = 0;

    int fd = xqc_dl_create_udp_socket(dl, 0, &peer, &peerlen);
    if (fd < 0) {
        return -1;
    }

    xqc_dl_path_t *p = &dl->paths[0];
    memset(p, 0, sizeof(*p));
    p->fd       = fd;
    p->path_id  = 0;
    p->is_active = 1;
    p->last_sock_op_time = xplayer_now_usec();

    p->local_addrlen = sizeof(p->local_addr);
    int local_rc = getsockname(fd, (struct sockaddr *)&p->local_addr,
                               &p->local_addrlen);
    int local_errno = local_rc == 0 ? 0 : errno;

    p->ev_socket = event_new(dl->eb, fd,
                             EV_READ | EV_PERSIST,
                             xqc_dl_socket_read_cb, dl);
    if (!p->ev_socket) {
        close(fd);
        p->fd = -1;
        p->is_active = 0;
        return -1;
    }
    event_add(p->ev_socket, NULL);

    dl->peer_addr    = peer;
    dl->peer_addrlen = peerlen;

    dl->total_path_cnt  = 1;
    dl->active_path_cnt = 1;

    char local_text[192];
    char peer_text[192];
    xqc_dl_format_sockaddr(local_rc == 0
                               ? (struct sockaddr *)&p->local_addr : NULL,
                           local_rc == 0 ? p->local_addrlen : 0,
                           local_text, sizeof(local_text));
    xqc_dl_format_sockaddr((struct sockaddr *)&peer, peerlen,
                           peer_text, sizeof(peer_text));
    LOGI("XPlayerNet",
         "event=path_created dl=%p kind=wifi handle=0x%016" PRIx64
         " path_seq=0 path_id=%" PRIu64 " fd=%d local=%s peer=%s "
         "getsockname_errno=%d",
         (void *)dl, dl->network_handles[0], p->path_id, p->fd,
         local_text, peer_text, local_errno);

    return 0;
}

/* 后续新建 path 的通用函数（类似 xqc_player_init_user_path），使用 iflist[path_seq] */
static int
xqc_dl_init_path(xqc_downloader_t *dl, int path_seq, uint64_t path_id)
{
    if (path_seq < 0 || path_seq >= XQC_DL_MAX_PATHS) {
        LOGE("Path", "too many paths, path_seq=%d", path_seq);
        return -1;
    }

    struct sockaddr_storage peer_tmp;
    socklen_t peerlen_tmp = 0;

    int fd = xqc_dl_create_udp_socket(dl, path_seq, &peer_tmp, &peerlen_tmp);
    if (fd < 0) {
        LOGE("Path", "create socket for path %" PRIu64 " failed", path_id);
        return -1;
    }

    xqc_dl_path_t *p = &dl->paths[path_seq];
    memset(p, 0, sizeof(*p));

    p->fd       = fd;
    p->path_id  = path_id;
    p->is_active = 1;
    p->last_sock_op_time = xplayer_now_usec();

    p->local_addrlen = sizeof(p->local_addr);
    int local_rc = getsockname(fd, (struct sockaddr *)&p->local_addr,
                               &p->local_addrlen);
    int local_errno = local_rc == 0 ? 0 : errno;

    p->ev_socket = event_new(dl->eb, fd,
                             EV_READ | EV_PERSIST,
                             xqc_dl_socket_read_cb, dl);
    if (!p->ev_socket) {
        close(fd);
        p->fd = -1;
        p->is_active = 0;
        return -1;
    }
    event_add(p->ev_socket, NULL);

    if (path_seq >= dl->total_path_cnt) {
        dl->total_path_cnt = path_seq + 1;
    }
    dl->active_path_cnt++;

    int network_slot = path_seq == 1 ? 1 : 0;
    char local_text[192];
    char peer_text[192];
    xqc_dl_format_sockaddr(local_rc == 0
                               ? (struct sockaddr *)&p->local_addr : NULL,
                           local_rc == 0 ? p->local_addrlen : 0,
                           local_text, sizeof(local_text));
    xqc_dl_format_sockaddr((struct sockaddr *)&peer_tmp, peerlen_tmp,
                           peer_text, sizeof(peer_text));
    LOGI("XPlayerNet",
         "event=path_created dl=%p kind=%s handle=0x%016" PRIx64
         " path_seq=%d path_id=%" PRIu64 " fd=%d local=%s peer=%s "
         "getsockname_errno=%d",
         (void *)dl, xqc_dl_network_kind_name(network_slot),
         dl->network_handles[network_slot], path_seq, path_id, fd,
         local_text, peer_text, local_errno);

    return 0;
}

/* ======================= xquic transport callbacks ======================= */

static void
xqc_dl_set_event_timer(xqc_usec_t wake_after, void *user_data)
{
    xqc_downloader_t *dl = (xqc_downloader_t *)user_data;
    if (!dl || !dl->eb || !dl->ev_engine) return;

    struct timeval tv;
    tv.tv_sec  = (time_t)(wake_after / 1000000);
    tv.tv_usec = (suseconds_t)(wake_after % 1000000);

    evtimer_add(dl->ev_engine, &tv);
}

/* 没有 path_id 的版本，默认走 path 0 */
static ssize_t
xqc_dl_write_socket(const unsigned char *buf, size_t size,
                    const struct sockaddr *peer_addr, socklen_t peer_addrlen,
                    void *conn_user_data);

static xqc_dl_path_t *
xqc_dl_find_active_path(xqc_downloader_t *dl, uint64_t path_id)
{
    if (!dl) return NULL;

    for (int i = 0; i < dl->total_path_cnt; ++i) {
        xqc_dl_path_t *path = &dl->paths[i];
        if (path->is_active && path->path_id == path_id) {
            return path;
        }
    }

    return NULL;
}

static xqc_dl_path_t *
xqc_dl_find_any_active_path(xqc_downloader_t *dl)
{
    if (!dl) return NULL;

    for (int i = 0; i < dl->total_path_cnt; ++i) {
        xqc_dl_path_t *path = &dl->paths[i];
        if (path->is_active) {
            return path;
        }
    }

    return NULL;
}

static void
xqc_dl_log_first_send(xqc_downloader_t *dl, xqc_dl_path_t *path,
                      size_t bytes)
{
    if (!dl || !path || path->first_send_logged) return;
    path->first_send_logged = 1;

    int path_seq = (int)(path - dl->paths);
    int network_slot = path_seq == 1 ? 1 : 0;
    struct sockaddr_storage local_addr;
    socklen_t local_addrlen = sizeof(local_addr);
    memset(&local_addr, 0, sizeof(local_addr));
    int local_rc = getsockname(path->fd, (struct sockaddr *)&local_addr,
                               &local_addrlen);
    int local_errno = local_rc == 0 ? 0 : errno;
    char local_text[192];
    char peer_text[192];
    xqc_dl_format_sockaddr(local_rc == 0
                               ? (struct sockaddr *)&local_addr : NULL,
                           local_rc == 0 ? local_addrlen : 0,
                           local_text, sizeof(local_text));
    xqc_dl_format_sockaddr((struct sockaddr *)&dl->peer_addr,
                           dl->peer_addrlen, peer_text, sizeof(peer_text));
    LOGI("XPlayerNet",
         "event=path_first_send dl=%p kind=%s handle=0x%016" PRIx64
         " path_seq=%d path_id=%" PRIu64 " fd=%d bytes=%zu local=%s "
         "peer=%s getsockname_errno=%d",
         (void *)dl, xqc_dl_network_kind_name(network_slot),
         dl->network_handles[network_slot], path_seq, path->path_id,
         path->fd, bytes, local_text, peer_text, local_errno);
}

static ssize_t
xqc_dl_write_socket_ex(uint64_t path_id, const unsigned char *buf, size_t size,
                       const struct sockaddr *peer_addr, socklen_t peer_addrlen,
                       void *conn_user_data)
{
    (void)peer_addr;
    (void)peer_addrlen;

    xqc_downloader_t *dl = (xqc_downloader_t *)conn_user_data;
    if (!dl) return XQC_SOCKET_ERROR;

    xqc_dl_path_t *path = xqc_dl_find_active_path(dl, path_id);
    if (!path && path_id != 0) {
        path = xqc_dl_find_active_path(dl, 0);
    }
    if (!path) {
        path = xqc_dl_find_any_active_path(dl);
    }
    if (!path) {
        LOGE("Path", "no available path for path_id=%" PRIu64, path_id);
        return XQC_SOCKET_ERROR;
    }

    ssize_t res;
    do {
        errno = 0;
        res = sendto(path->fd, buf, size, 0,
                     (struct sockaddr *)&dl->peer_addr,
                     dl->peer_addrlen);
        if (res < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return XQC_SOCKET_EAGAIN;
            }
            LOGE("Send", "sendto error: %s", strerror(errno));
            return XQC_SOCKET_ERROR;
        }
        path->last_sock_op_time = xplayer_now_usec();
        xqc_dl_log_first_send(dl, path, (size_t)res);
    } while (res < 0 && errno == EINTR);

    return res;
}

static ssize_t
xqc_dl_write_socket(const unsigned char *buf, size_t size,
                    const struct sockaddr *peer_addr, socklen_t peer_addrlen,
                    void *conn_user_data)
{
    /* Prefer path 0, but fall back to any active path if path 0 was removed. */
    return xqc_dl_write_socket_ex(0, buf, size, peer_addr, peer_addrlen,
                                  conn_user_data);
}

/* ======================= 保存 session / tp / token ======================= */

static void
xqc_dl_save_session_cb(const char *data, size_t data_len, void *conn_user_data)
{
    (void)conn_user_data;

    FILE *fp = fopen(SESSION_TICKET_FILE, "wb");
    if (fp == NULL) {
        LOGE("Session", "Open SESSION_TICKET_FILE failed");
        return;
    }

    int write_size = (int)fwrite(data, 1, data_len, fp);
    if ((size_t)write_size != data_len) {
        LOGE("Session", "Save session ticket error");
        fclose(fp);
        return;
    }

    fclose(fp);
}

static void
xqc_dl_save_tp_cb(const char *data, size_t data_len, void *conn_user_data)
{
    (void)conn_user_data;

    FILE *fp = fopen(TRANSPORT_PARAMS_FILE, "wb");
    if (fp == NULL) {
        LOGE("TP", "Open TRANSPORT_PARAMS_FILE failed");
        return;
    }

    int write_size = (int)fwrite(data, 1, data_len, fp);
    if ((size_t)write_size != data_len) {
        LOGE("TP", "Save transport_params error");
        fclose(fp);
        return;
    }

    fclose(fp);
}

static void
xqc_dl_save_token(const unsigned char *token, uint32_t token_len,
                  void *conn_user_data)
{
    (void)conn_user_data;

    int fd = open(TOKEN_FILE, O_TRUNC | O_CREAT | O_WRONLY, 0666);
    if (fd < 0) {
        LOGE("Token", "Open TOKEN_FILE failed, errno=%d", errno);
        return;
    }

    ssize_t n = write(fd, token, token_len);
    if (n < 0 || (uint32_t)n < token_len) {
        LOGE("Token", "Write TOKEN_FILE failed, n=%zd, token_len=%u", n, token_len);
        close(fd);
        return;
    }

    close(fd);
}

static void
xqc_dl_conn_update_cid_notify(xqc_connection_t *conn,
                              const xqc_cid_t *retire_cid,
                              const xqc_cid_t *new_cid,
                              void *user_data)
{
    (void)conn;
    (void)retire_cid;
    xqc_downloader_t *dl = (xqc_downloader_t *)user_data;
    if (dl && new_cid) {
        memcpy(&dl->cid, new_cid, sizeof(*new_cid));
    }
}

/* ready_to_create_path_notify：参考 xplayer 实现 multipath + iflist 限制 */
static void
xqc_dl_ready_to_create_path_notify(const xqc_cid_t *cid, void *conn_user_data)
{
    (void)cid;
    xqc_downloader_t *dl = (xqc_downloader_t *)conn_user_data;
    if (!dl || !dl->engine) return;

    int ifcnt = dl->args ? dl->args->net_cfg.ifcnt : 0;
    uint32_t init_max_path_id = dl->args ? dl->args->quic_cfg.init_max_path_id : XQC_DL_MAX_PATHS;
    LOGI("XPlayerNet",
         "event=path_create_requested dl=%p total_paths=%d active_paths=%d "
         "ifcnt=%d init_max_path_id=%u",
         (void *)dl, dl->total_path_cnt, dl->active_path_cnt, ifcnt,
         init_max_path_id);

    /* 限制 path 数量：不能超过 XQC_DL_MAX_PATHS / ifcnt / init_max_path_id */
    if (dl->total_path_cnt >= XQC_DL_MAX_PATHS) {
        LOGW("Path", "max path cnt reached (XQC_DL_MAX_PATHS)");
        return;
    }
    if (ifcnt > 0 && dl->total_path_cnt >= ifcnt) {
        LOGW("Path", "max path cnt reached by ifcnt=%d", ifcnt);
        return;
    }
    if (dl->total_path_cnt >= (int)init_max_path_id) {
        LOGW("Path", "max path cnt reached by init_max_path_id=%u", init_max_path_id);
        return;
    }

    uint64_t path_id;
    int backup = 0;

    int ret = xqc_conn_create_path(dl->engine,
                                   XQC_LINK_CELL,   /* 和 xplayer 保持一致 */
                                   &dl->cid,
                                   &path_id,
                                   backup);
    if (ret < 0) {
        LOGE("XPlayerNet",
             "event=path_create_failed stage=xquic dl=%p error=%d",
             (void *)dl, ret);
        return;
    }

    /* 新 path 的 path_seq = 当前 total_path_cnt，对应 iflist[path_seq] */
    int path_seq = dl->total_path_cnt;
    if (xqc_dl_init_path(dl, path_seq, path_id) < 0) {
        LOGE("XPlayerNet",
             "event=path_create_failed stage=socket dl=%p path_seq=%d "
             "path_id=%" PRIu64,
             (void *)dl, path_seq, path_id);
        xqc_conn_close_path(dl->engine, &dl->cid, path_id);
        return;
    }

    LOGI("XPlayerNet",
         "event=path_create_applied dl=%p path_seq=%d path_id=%" PRIu64
         " fd=%d kind=%s handle=0x%016" PRIx64,
         (void *)dl, path_seq, path_id, dl->paths[path_seq].fd,
         xqc_dl_network_kind_name(path_seq == 1 ? 1 : 0),
         dl->network_handles[path_seq == 1 ? 1 : 0]);
}

static void
xqc_dl_path_removed_notify(const xqc_cid_t *cid, uint64_t path_id,
                           void *conn_user_data)
{
    (void)cid;
    xqc_downloader_t *dl = (xqc_downloader_t *)conn_user_data;
    if (!dl) return;

    for (int i = 0; i < dl->total_path_cnt; ++i) {
        xqc_dl_path_t *p = &dl->paths[i];
        if (p->is_active && p->path_id == path_id) {
            int network_slot = i == 1 ? 1 : 0;
            int removed_fd = p->fd;
            p->is_active = 0;
            dl->active_path_cnt--;

            if (p->ev_socket) {
                event_del(p->ev_socket);
                event_free(p->ev_socket);
                p->ev_socket = NULL;
            }
            if (p->fd >= 0) {
                close(p->fd);
                p->fd = -1;
            }

            LOGI("XPlayerNet",
                 "event=path_removed dl=%p kind=%s handle=0x%016" PRIx64
                 " path_seq=%d path_id=%" PRIu64 " fd=%d active_paths=%d",
                 (void *)dl, xqc_dl_network_kind_name(network_slot),
                 dl->network_handles[network_slot], i, path_id, removed_fd,
                 dl->active_path_cnt);
            break;
        }
    }
}

/* ======================= H3 连接 & 请求回调 ======================= */

static void
xqc_dl_mark_terminal(xqc_downloader_t *dl, int error_code)
{
    if (!dl) return;
    dl->closed = 1;
    if (!dl->destroying && dl->terminal_error == 0) {
        dl->terminal_error = error_code != 0
            ? error_code : XQC_DL_ERR_CONNECTION_CLOSED;
    }
}

static void
xqc_dl_maybe_break_loop(xqc_downloader_t *dl, int force)
{
    if (!dl || !dl->eb) return;
    if (force || (dl->inflight == 0
                  && (dl->break_on_idle || dl->terminal_error != 0))) {
        (void)event_base_loopbreak(dl->eb);
    }
}

static xqc_int_t
xqc_dl_conn_closing_notify(xqc_connection_t *conn,
                           const xqc_cid_t *cid,
                           xqc_int_t error_code,
                           void *conn_user_data)
{
    (void)conn;
    (void)cid;
    xqc_downloader_t *dl = (xqc_downloader_t *)conn_user_data;
    if (!dl) return XQC_OK;

    xqc_dl_mark_terminal(dl, XQC_DL_ERR_CONNECTION_CLOSED);
    LOGE("XPlayerNet",
         "event=transport_connection_closing dl=%p xquic_error=%d "
         "terminal_error=%d inflight=%d destroying=%d",
         (void *)dl, (int)error_code, dl->terminal_error, dl->inflight,
         dl->destroying);
    xqc_dl_maybe_break_loop(dl, 1);
    return XQC_OK;
}

static void
xqc_dl_h3_conn_handshake_finished(xqc_h3_conn_t *h3_conn, void *user_data)
{
    (void)h3_conn;
    xqc_downloader_t *dl = (xqc_downloader_t *)user_data;
    LOGI("XPlayerNet", "event=handshake_finished dl=%p", (void *)dl);
}

static xqc_dl_path_rate_sample_t *
xqc_dl_path_rate_sample(xqc_downloader_t *dl, uint64_t path_id)
{
    xqc_dl_path_rate_sample_t *empty = NULL;
    for (size_t i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
        xqc_dl_path_rate_sample_t *sample = &dl->path_rate_samples[i];
        if (sample->initialized && sample->path_id == path_id) {
            return sample;
        }
        if (!sample->initialized && !empty) empty = sample;
    }
    return empty;
}

static size_t
xqc_dl_collect_path_bandwidths(xqc_downloader_t *dl,
                               uint64_t path_ids[XQC_MAX_PATHS_COUNT],
                               uint64_t bandwidth_bps[XQC_MAX_PATHS_COUNT])
{
    if (!dl || !dl->engine) return 0;

    xqc_conn_stats_t stats = xqc_conn_get_stats(dl->engine, &dl->cid);
    uint64_t now_us = xplayer_now_usec();
    size_t count = 0;
    for (size_t i = 0; i < XQC_MAX_PATHS_COUNT; ++i) {
        const xqc_path_metrics_t *metrics = &stats.paths_info[i];
        if (metrics->path_id == UINT64_MAX) continue;

        xqc_dl_path_rate_sample_t *sample =
            xqc_dl_path_rate_sample(dl, metrics->path_id);
        if (!sample) continue;

        if (!sample->initialized) {
            sample->path_id = metrics->path_id;
            sample->received_bytes = metrics->path_recv_bytes;
            sample->sampled_at_us = now_us;
            sample->bandwidth_bps = 0;
            sample->initialized = 1;

        } else if (now_us > sample->sampled_at_us
                   && now_us - sample->sampled_at_us
                          >= XQC_DL_PATH_RATE_SAMPLE_INTERVAL_US) {
            uint64_t elapsed_us = now_us - sample->sampled_at_us;
            uint64_t delta_bytes = metrics->path_recv_bytes
                                       >= sample->received_bytes
                                   ? metrics->path_recv_bytes
                                         - sample->received_bytes
                                   : 0;
            long double rate = (long double)delta_bytes * 8000000.0L
                               / (long double)elapsed_us;
            uint64_t instant_bps = rate >= (long double)UINT64_MAX
                                   ? UINT64_MAX : (uint64_t)rate;
            sample->bandwidth_bps = sample->bandwidth_bps == 0
                ? instant_bps
                : sample->bandwidth_bps - (sample->bandwidth_bps >> 2)
                      + (instant_bps >> 2);
            sample->received_bytes = metrics->path_recv_bytes;
            sample->sampled_at_us = now_us;
        }

        path_ids[count] = metrics->path_id;
        bandwidth_bps[count] = sample->bandwidth_bps;
        count++;
    }
    return count;
}

static void
xqc_dl_h3_conn_qoe_update(xqc_h3_conn_t *h3_conn, void *user_data) {
    xqc_downloader_t *dl = (xqc_downloader_t *)user_data;
    if (!h3_conn) {
        return;
    }

    xqc_connection_t *conn = xqc_h3_conn_get_xqc_conn(h3_conn);
    size_t total_bw = conn ? (size_t)xqc_get_bandwidth(conn) : 0;
    if (dl && dl->cbs.qoe_update) {
        uint64_t path_ids[XQC_MAX_PATHS_COUNT] = {0};
        uint64_t path_bandwidth_bps[XQC_MAX_PATHS_COUNT] = {0};
        size_t path_count = xqc_dl_collect_path_bandwidths(
            dl, path_ids, path_bandwidth_bps);
        dl->cbs.qoe_update(total_bw, path_ids, path_bandwidth_bps,
                           path_count, dl->user_ctx);
    }
}

static int
xqc_dl_h3_conn_create_notify(xqc_h3_conn_t *h3_conn,
                             const xqc_cid_t *cid,
                             void *user_data)
{
    xqc_downloader_t *dl = (xqc_downloader_t *)user_data;
    if (dl && cid) {
        memcpy(&dl->cid, cid, sizeof(*cid));
    }
    if (dl) {
        dl->h3_conn = h3_conn;
    }
    LOGI("XPlayerNet", "event=h3_connection_created dl=%p h3_conn=%p",
         (void *)dl, (void *)h3_conn);
    return 0;
}

static int
xqc_dl_h3_conn_close_notify(xqc_h3_conn_t *h3_conn,
                            const xqc_cid_t *cid,
                            void *user_data)
{
    (void)cid;
    xqc_downloader_t *dl = (xqc_downloader_t *)user_data;
    LOGI("XPlayerNet", "event=h3_connection_closed dl=%p h3_conn=%p",
         (void *)dl, (void *)h3_conn);
    if (!dl) {
        return 0;
    }

    if (dl->h3_conn == h3_conn) {
        dl->h3_conn = NULL;
    }
    xqc_dl_mark_terminal(dl, XQC_DL_ERR_CONNECTION_CLOSED);

    /* Request close callbacks normally run before the H3 connection callback.
     * This fallback guarantees that a different callback order cannot strand
     * an application request or keep event_base_dispatch blocked forever. */
    xqc_dl_fail_active_streams(dl, XQC_DL_ERR_CONNECTION_CLOSED, 0);
    xqc_dl_maybe_break_loop(dl, 1);
    return 0;
}

static int
xqc_dl_h3_request_create_notify(xqc_h3_request_t *h3_request, void *user_data)
{
    (void)h3_request;
    (void)user_data;
    return 0;
}

static int
xqc_dl_h3_request_close_notify(xqc_h3_request_t *h3_request, void *user_data)
{
    xqc_dl_stream_t *s = (xqc_dl_stream_t *)user_data;
    if (!s || !s->dl) return 0;
    xqc_downloader_t *dl = s->dl;

    if (s->h3_request == h3_request) s->h3_request = NULL;
    if (s->req.h3_request == h3_request) s->req.h3_request = NULL;

    if (s->finished || s->finishing) {
        xqc_dl_stream_release(s);
        return 0;
    }

    if (dl->destroying) {
        xqc_dl_stream_finish_internal(s, XQC_DL_ERR_CONNECTION_CLOSED, 0, 0);
        xqc_dl_stream_release(s);
        return 0;
    }

    /* xqc_conn_destroy destroys requests before h3_conn_close_notify.  Mark
     * the transport terminal before publishing completion so a callback that
     * immediately tries to schedule more chunks is rejected. */
    xqc_dl_mark_terminal(dl, XQC_DL_ERR_CONNECTION_CLOSED);
    LOGE("XPlayerRequest",
         "event=request_close_unexpected dl=%p stream_id=%" PRIu64
         " inflight=%d",
         (void *)dl, s->stream_id_valid ? s->stream_id : 0, dl->inflight);

    xqc_dl_stream_finish_internal(s, XQC_DL_ERR_CONNECTION_CLOSED, 0, 0);
    /* Never close sibling requests from inside xqc_conn_destroy's request
     * callback: the core iterator may already hold their list nodes as its
     * next cursor.  Complete them logically and let the core deliver each
     * physical close callback (or cleanup sweep after engine_destroy). */
    xqc_dl_fail_active_streams(dl, XQC_DL_ERR_CONNECTION_CLOSED, 0);
    xqc_dl_maybe_break_loop(dl, 1);
    xqc_dl_stream_release(s);
    return 0;
}

/* 发送 header 的小工具函数 */
static int
xqc_dl_h3_request_send(xqc_dl_stream_t *s)
{
    if (!s || s->finishing || s->finished) return -1;
    if (!s->h3_request || s->hdr_sent) return 0;

    if (s->start_time == 0) {
        s->start_time = xplayer_now_usec();
    }

    ssize_t ret = xqc_h3_request_send_headers(s->h3_request, &s->h3_hdrs, 1);
    if (ret < 0) {
        LOGE("H3", "send_headers error: %zd", ret);
        return -1;
    }
    s->hdr_sent = 1;
    return 0;
}

static int
xqc_dl_h3_request_write_notify(xqc_h3_request_t *h3_request, void *user_data)
{
    (void)h3_request;
    xqc_dl_stream_t *s = (xqc_dl_stream_t *)user_data;
    return xqc_dl_h3_request_send(s);
}

/*
 * Complete the application-visible request exactly once.  Streams whose H3
 * request was created remain on all_streams until close_notify physically
 * releases them; this supports both synchronous and asynchronous close.
 */
static void
xqc_dl_stream_finish_internal(xqc_dl_stream_t *s, int error_code,
                              int close_request, int collect_stats)
{
    if (!s || !s->dl) return;
    xqc_downloader_t *dl = s->dl;

    if (s->finishing || s->finished) return;
    s->finishing = 1;

    xqc_downloader_stats_t stats_data;
    xqc_downloader_stats_t *stats_ptr = NULL;
    xqc_request_stats_t request_stats;
    memset(&stats_data, 0, sizeof(stats_data));
    memset(&request_stats, 0, sizeof(request_stats));

    xqc_h3_request_t *request_handle = s->h3_request;
    if (collect_stats && request_handle) {
        request_stats = xqc_h3_request_get_stats(request_handle);
        stats_data.recv_body_size = request_stats.recv_body_size;
        stats_data.out_of_order_count = request_stats.out_of_order_count;
        stats_data.assembling_delay = request_stats.assembling_delay;
        stats_data.stream_id = s->stream_id_valid
            ? s->stream_id : (uint64_t)xqc_h3_stream_id(request_handle);
        if (s->start_time) {
            double elapsed_ms = (double)(xplayer_now_usec() - s->start_time) / 1000.0;
            stats_data.elapsed_sec = elapsed_ms / 1000.0;
        }
        stats_ptr = &stats_data;
    }

    uint64_t completed_stream_id = stats_ptr ? stats_ptr->stream_id
        : (s->stream_id_valid ? s->stream_id : 0);
    xqc_downloader_request_t completed_req = s->req;
    completed_req.h3_request = NULL;
    xqc_downloader_on_complete_pt complete_cb =
        dl->cbs.on_response_complete;
    void *complete_user_ctx = dl->user_ctx;
    int suppress_callback = dl->destroying;

    s->h3_request = NULL;
    s->req.h3_request = NULL;
    s->recv_fin = 1;
    xqc_dl_stream_unlink(dl, s);
    if (s->counted_inflight) {
        s->counted_inflight = 0;
        if (dl->inflight > 0) {
            dl->inflight--;
        } else {
            LOGE("XPlayerRequest",
                 "event=inflight_underflow_prevented dl=%p stream_id=%" PRIu64,
                 (void *)dl, completed_stream_id);
            dl->inflight = 0;
        }
    }
    s->finished = 1;
    s->finishing = 0;

    if (error_code != 0 && error_code != XQC_DL_ERR_CANCELLED) {
        LOGE("XPlayerRequest",
             "event=request_complete outcome=failure dl=%p kind=%s "
             "stream_id=%" PRIu64 " video=%d chunk=%d rep=%d error=%d "
             "recv_len=%zd elapsed_sec=%.6f",
             (void *)dl, xqc_dl_request_kind_name(completed_req.request_type),
             completed_stream_id, completed_req.video_index,
             completed_req.chunk_index, completed_req.rep_index, error_code,
             completed_req.recv_len,
             stats_ptr ? stats_ptr->elapsed_sec : 0.0);
    } else {
        LOGI("XPlayerRequest",
             "event=request_complete outcome=%s dl=%p kind=%s "
             "stream_id=%" PRIu64 " video=%d chunk=%d rep=%d error=%d "
             "recv_len=%zd elapsed_sec=%.6f",
             error_code == XQC_DL_ERR_CANCELLED ? "cancelled" : "success",
             (void *)dl, xqc_dl_request_kind_name(completed_req.request_type),
             completed_stream_id, completed_req.video_index,
             completed_req.chunk_index, completed_req.rep_index, error_code,
             completed_req.recv_len,
             stats_ptr ? stats_ptr->elapsed_sec : 0.0);
    }

    xqc_dl_maybe_break_loop(dl, 0);

    if (close_request && request_handle) {
        /* All s state is terminal before this call.  close may synchronously
         * invoke close_notify and free s, so do not dereference s afterward. */
        s->close_requested = 1;
        xqc_int_t close_ret = xqc_h3_request_close(request_handle);
        if (close_ret != XQC_OK) {
            LOGW("XPlayerRequest",
                 "event=request_close_failed dl=%p stream_id=%" PRIu64
                 " ret=%d",
                 (void *)dl, completed_stream_id, (int)close_ret);
        }
    }

    if (!suppress_callback && complete_cb) {
        complete_cb(dl, &completed_req, error_code, stats_ptr,
                    complete_user_ctx);
    }
}

static void
xqc_dl_stream_finish(xqc_dl_stream_t *s, int error_code)
{
    xqc_dl_stream_finish_internal(s, error_code, 1, 1);
}

static void
xqc_dl_fail_active_streams(xqc_downloader_t *dl, int error_code,
                           int close_requests)
{
    if (!dl) return;
    while (dl->active_streams) {
        xqc_dl_stream_t *s = dl->active_streams;
        xqc_dl_stream_finish_internal(s, error_code, close_requests, 0);
    }
}

static void
xqc_dl_stream_abandon_created_request(xqc_dl_stream_t *s)
{
    if (!s || !s->dl || s->finishing || s->finished) return;
    xqc_h3_request_t *request_handle = s->h3_request;
    s->finishing = 1;
    s->h3_request = NULL;
    s->req.h3_request = NULL;
    s->recv_fin = 1;
    s->finished = 1;
    s->finishing = 0;
    if (request_handle) {
        /* send() returns failure and its caller owns rollback/completion. */
        s->close_requested = 1;
        (void)xqc_h3_request_close(request_handle);
    }
}

/* 读取 header & body */
static int
xqc_dl_h3_request_read_notify(xqc_h3_request_t *h3_request,
                              xqc_request_notify_flag_t flag,
                              void *user_data)
{
    xqc_dl_stream_t *s = (xqc_dl_stream_t *)user_data;
    if (!s || !s->dl || s->finishing || s->finished) return 0;
    xqc_downloader_t *dl = s->dl;

    unsigned char fin = 0;

    /* 先处理 header */
    if (flag & XQC_REQ_NOTIFY_READ_HEADER) {
        xqc_http_headers_t *hdrs = xqc_h3_request_recv_headers(h3_request, &fin);
        if (!hdrs) {
            LOGE("H3", "recv_headers error");
            xqc_dl_stream_finish(s, -1);
            return -1;
        }

        if (s->start_time != 0) {
            uint64_t now = xplayer_now_usec();
            if (now >= s->start_time) {
                s->req.response_header_rtt_usec = now - s->start_time;
            }
        }

        if (dl->cbs.on_response_header) {
            size_t n = hdrs->count;
            xqc_downloader_header_view_t *views =
                (xqc_downloader_header_view_t *)alloca(
                    n * sizeof(xqc_downloader_header_view_t));
            for (size_t i = 0; i < n; ++i) {
                views[i].name  = (const char *)hdrs->headers[i].name.iov_base;
                views[i].value = (const char *)hdrs->headers[i].value.iov_base;
            }

            xqc_downloader_resp_headers_t hv;
            hv.headers = views;
            hv.count   = n;

            dl->cbs.on_response_header(dl, &s->req, &hv, dl->user_ctx);
        }

        if (fin) {
            s->recv_fin = 1;
            xqc_dl_stream_finish(s, 0);
            return 0;
        }
    }

    if (!(flag & XQC_REQ_NOTIFY_READ_BODY)) {
        return 0;
    }

    uint8_t buf[4096];
    ssize_t read;
    ssize_t read_sum = 0;

    do {
        read = xqc_h3_request_recv_body(h3_request, buf, sizeof(buf), &fin);
        if (read == -XQC_EAGAIN) {
            break;
        }
        if (read <= 0) {
            continue;
        }

        read_sum += read;

        s->req.recv_len += read;
        if (dl->cbs.on_response_body) {
            dl->cbs.on_response_body(dl, &s->req, buf, (size_t)read,
                                     dl->user_ctx, &fin);
        }

    } while (read > 0 && !fin);

    if (fin) {
        int finish_error = s->req.recv_fin ? XQC_DL_ERR_CANCELLED : 0;
        s->recv_fin = 1;
        xqc_dl_stream_finish(s, finish_error);
    }

    return 0;
}

/* ======================= engine & socket 事件回调 ======================= */

/* 多 path 版本的 read 回调：仿照 xqc_player_socket_read_handler */
static void
xqc_dl_socket_read_cb(int fd, short what, void *arg)
{
    (void)what;
    xqc_downloader_t *dl = (xqc_downloader_t *)arg;
    if (!dl) return;

    xqc_dl_path_t *path = NULL;
    for (int i = 0; i < dl->total_path_cnt; ++i) {
        if (dl->paths[i].is_active && dl->paths[i].fd == fd) {
            path = &dl->paths[i];
            break;
        }
    }
    if (!path) {
        return;
    }

    uint8_t packet_buf[4096];
    struct sockaddr_storage from;
    socklen_t fromlen = sizeof(from);

    ssize_t recv_size;

    do {
        recv_size = recvfrom(fd, packet_buf, sizeof(packet_buf), 0,
                             (struct sockaddr *)&from, &fromlen);
        if (recv_size < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            LOGE("Recv", "recvfrom error: %s", strerror(errno));
            break;
        }
        if (recv_size == 0) {
            break;
        }

        path->local_addrlen = sizeof(path->local_addr);
        int local_rc = getsockname(fd, (struct sockaddr *)&path->local_addr,
                                   &path->local_addrlen);
        int local_errno = local_rc == 0 ? 0 : errno;

        if (!path->first_recv_logged) {
            path->first_recv_logged = 1;
            int path_seq = (int)(path - dl->paths);
            int network_slot = path_seq == 1 ? 1 : 0;
            char local_text[192];
            char peer_text[192];
            xqc_dl_format_sockaddr(local_rc == 0
                                       ? (struct sockaddr *)&path->local_addr
                                       : NULL,
                                   local_rc == 0 ? path->local_addrlen : 0,
                                   local_text, sizeof(local_text));
            xqc_dl_format_sockaddr((struct sockaddr *)&from, fromlen,
                                   peer_text, sizeof(peer_text));
            LOGI("XPlayerNet",
                 "event=path_first_recv dl=%p kind=%s handle=0x%016" PRIx64
                 " path_seq=%d path_id=%" PRIu64 " fd=%d bytes=%zd "
                 "local=%s peer=%s getsockname_errno=%d",
                 (void *)dl, xqc_dl_network_kind_name(network_slot),
                 dl->network_handles[network_slot], path_seq, path->path_id,
                 fd, recv_size, local_text, peer_text, local_errno);
        }

        path->last_sock_op_time = xplayer_now_usec();
        xqc_usec_t recv_time = xqc_dl_packet_recv_time();
        xqc_int_t process_ret = xqc_engine_packet_process(
            dl->engine, packet_buf, (size_t)recv_size,
            (struct sockaddr *)&path->local_addr, path->local_addrlen,
            (struct sockaddr *)&from, fromlen, recv_time, dl);
        if (process_ret != XQC_OK) {
            int path_seq = (int)(path - dl->paths);
            LOGE("XPlayerNet",
                 "event=packet_process_failed dl=%p ret=%d bytes=%zd "
                 "path_seq=%d path_id=%" PRIu64 " fd=%d recv_time_us=%" PRIu64,
                 (void *)dl, (int)process_ret, recv_size, path_seq,
                 path->path_id, fd, (uint64_t)recv_time);
        }

    } while (recv_size > 0);

    xqc_engine_finish_recv(dl->engine);
}

static void
xqc_dl_engine_event_cb(int fd, short what, void *arg)
{
    (void)fd;
    (void)what;
    xqc_downloader_t *dl = (xqc_downloader_t *)arg;
    if (!dl || !dl->engine) return;
    xqc_engine_main_logic(dl->engine);
}

static void
xqc_dl_wakeup_cb(int fd, short what, void *arg)
{
    (void)what;
    xqc_downloader_t *dl = (xqc_downloader_t *)arg;
    if (!dl) {
        return;
    }

    uint8_t buf[128];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        break;
    }

    pthread_mutex_lock(&dl->task_lock);
    xqc_dl_task_t *tasks = dl->task_head;
    dl->task_head = NULL;
    dl->task_tail = NULL;
    pthread_mutex_unlock(&dl->task_lock);

    while (tasks) {
        xqc_dl_task_t *next = tasks->next;
        if (tasks->task) {
            tasks->task(tasks->user_ctx);
        }
        free(tasks);
        tasks = next;
    }

    if (dl->engine) {
        xqc_engine_main_logic(dl->engine);
    }
}

/* ======================= engine & h3 ctx 初始化 ======================= */

static int
xqc_dl_init_engine(xqc_downloader_t *dl)
{
    xqc_engine_ssl_config_t ssl_conf;
    memset(&ssl_conf, 0, sizeof(ssl_conf));
    ssl_conf.ciphers = XQC_TLS_CIPHERS;
    ssl_conf.groups  = XQC_INTEROP_TLS_GROUPS;

    xqc_engine_callback_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.set_event_timer = xqc_dl_set_event_timer;

    xqc_transport_callbacks_t tcb;
    memset(&tcb, 0, sizeof(tcb));
    tcb.write_socket                = xqc_dl_write_socket;
    tcb.write_socket_ex             = xqc_dl_write_socket_ex;
    tcb.save_token                  = xqc_dl_save_token;
    tcb.save_session_cb             = xqc_dl_save_session_cb;
    tcb.save_tp_cb                  = xqc_dl_save_tp_cb;
    tcb.conn_update_cid_notify      = xqc_dl_conn_update_cid_notify;
    tcb.ready_to_create_path_notify = xqc_dl_ready_to_create_path_notify;
    tcb.path_removed_notify         = xqc_dl_path_removed_notify;
    tcb.conn_closing                = xqc_dl_conn_closing_notify;

    xqc_config_t cfg;
    if (xqc_engine_get_default_config(&cfg, XQC_ENGINE_CLIENT) < 0) {
        LOGE("Engine", "get_default_config failed");
        return -1;
    }
    cfg.cfg_log_level = XQC_LOG_DEBUG;

    dl->engine = xqc_engine_create(XQC_ENGINE_CLIENT,
                                   &cfg,
                                   &ssl_conf,
                                   &cb,
                                   &tcb,
                                   dl);
    if (!dl->engine) {
        LOGE("Engine", "xqc_engine_create failed");
        return -1;
    }

    xqc_h3_callbacks_t h3_cbs;
    memset(&h3_cbs, 0, sizeof(h3_cbs));
    h3_cbs.h3c_cbs.h3_conn_create_notify       = xqc_dl_h3_conn_create_notify;
    h3_cbs.h3c_cbs.h3_conn_close_notify        = xqc_dl_h3_conn_close_notify;
    h3_cbs.h3c_cbs.h3_conn_handshake_finished  = xqc_dl_h3_conn_handshake_finished;
    h3_cbs.h3c_cbs.h3_qoe_update               = xqc_dl_h3_conn_qoe_update;
    h3_cbs.h3r_cbs.h3_request_create_notify    = xqc_dl_h3_request_create_notify;
    h3_cbs.h3r_cbs.h3_request_close_notify     = xqc_dl_h3_request_close_notify;
    h3_cbs.h3r_cbs.h3_request_read_notify      = xqc_dl_h3_request_read_notify;
    h3_cbs.h3r_cbs.h3_request_write_notify     = xqc_dl_h3_request_write_notify;

    int ret = xqc_h3_ctx_init(dl->engine, &h3_cbs);
    if (ret != XQC_OK) {
        LOGE("Engine", "xqc_h3_ctx_init error: %d", ret);
        return -1;
    }

    return 0;
}

/* 初始化连接参数（从 xplayer 抄过来的） */
static void
xqc_player_init_conneciton_settings(xqc_conn_settings_t *settings,
                                    xqc_player_client_args_t *args)
{
    xqc_cong_ctrl_callback_t cong_ctrl = xqc_bbr_cb;
    switch (args->net_cfg.cc) {
    case CC_TYPE_BBR:
        cong_ctrl = xqc_bbr_cb;
        break;

#ifdef XQC_ENABLE_BBR2
    case CC_TYPE_BBR2:
        cong_ctrl = xqc_bbr2_cb;
        break;
#endif

    case CC_TYPE_CUBIC:
        cong_ctrl = xqc_cubic_cb;
        break;
#if defined(XQC_ENABLE_COPA)
    case CC_TYPE_COPA:
        cong_ctrl = xqc_copa_cb;
        break;
#endif
#ifdef XQC_ENABLE_RENO
    case CC_TYPE_RENO:
        cong_ctrl = xqc_reno_cb;
        break;
#endif

    default:
        break;
    }

    xqc_scheduler_callback_t sched = xqc_minrtt_scheduler_cb;
    if (strncmp(args->quic_cfg.mp_sched, "minrtt", strlen("minrtt")) == 0) {
        sched = xqc_minrtt_scheduler_cb;
    }
    if (strncmp(args->quic_cfg.mp_sched, "backup", strlen("backup")) == 0) {
        sched = xqc_backup_scheduler_cb;

    } else {
#ifdef XQC_ENABLE_MP_INTEROP
        sched = xqc_interop_scheduler_cb;
#endif
    }

    if (strncmp(args->quic_cfg.mp_sched, "ecf", strlen("ecf")) == 0) {
        sched = xqc_ecf_scheduler_cb;
    }

    if (strncmp(args->quic_cfg.mp_sched, "chorus", strlen("chorus")) == 0) {
        sched = xqc_chorus_scheduler_cb;
    }

    memset(settings, 0, sizeof(xqc_conn_settings_t));
    settings->pacing_on = args->net_cfg.pacing;
    settings->cong_ctrl_callback = cong_ctrl;
    settings->cc_params.customize_on = 1;
    settings->cc_params.init_cwnd = 96;
    settings->so_sndbuf = 1024 * 1024;
    settings->proto_version = XQC_VERSION_V1;
    settings->spurious_loss_detect_on = 1;
    settings->keyupdate_pkt_threshold = args->quic_cfg.keyupdate_pkt_threshold;
    settings->enable_multipath = args->quic_cfg.multipath;
    settings->mp_ack_on_any_path = args->quic_cfg.mp_ack_on_any_path;
    settings->mp_tack = args->quic_cfg.mp_tack;
    settings->mp_ack_schedule = args->quic_cfg.mp_ack_schedule;
    settings->qoe_ack_minrtt_schedule = args->quic_cfg.qoe_ack_minrtt_schedule;
    settings->mp_scheduler_t = args->quic_cfg.mp_scheduler_t;
    settings->scheduler_callback = sched;
    settings->mp_enable_reinjection = args->quic_cfg.reinjection;
    settings->mp_max_recv_window = args->quic_cfg.mp_recv_window;
    settings->reinj_ctl_callback = xqc_deadline_reinj_ctl_cb;
    settings->standby_path_probe_timeout = 1000;
    settings->mp_ping_on = 1;
    settings->is_interop_mode = args->quic_cfg.is_interop_mode;
    settings->max_pkt_out_size = args->quic_cfg.max_pkt_sz;
    settings->adaptive_ack_frequency = 0;
    settings->init_max_path_id = args->quic_cfg.init_max_path_id;
    settings->ack_frequency = 2;
    settings->mp_extension_freq = 100;
    settings->mp_ack_scheduler_params.k = args->quic_cfg.mp_ack_k;
    settings->mp_ack_scheduler_params.delta = 0;
}

/* 建立 H3 连接 */
static int
xqc_dl_connect(xqc_downloader_t *dl)
{
    xqc_conn_settings_t conn_settings;
    memset(&conn_settings, 0, sizeof(conn_settings));
    xqc_player_init_conneciton_settings(&conn_settings, dl->args);
    conn_settings.proto_version    = XQC_VERSION_V1;

    xqc_conn_ssl_config_t conn_ssl_conf;
    memset(&conn_ssl_conf, 0, sizeof(conn_ssl_conf));
    conn_ssl_conf.session_ticket_data       = NULL;
    conn_ssl_conf.transport_parameter_data  = NULL;

    char host_for_sni[256];
    strncpy(host_for_sni, dl->base_url.host, sizeof(host_for_sni) - 1);
    host_for_sni[sizeof(host_for_sni) - 1] = '\0';

    const xqc_cid_t *cid = xqc_h3_connect(
        dl->engine,
        &conn_settings,
        NULL, 0,             /* token */
        host_for_sni,
        0,                   /* no 0-RTT */
        &conn_ssl_conf,
        (struct sockaddr *)&dl->peer_addr,
        dl->peer_addrlen,
        dl                  /* user_data */
    );
    if (!cid) {
        LOGE("XPlayerNet",
             "event=downloader_fatal stage=h3_connect dl=%p error=null_cid",
             (void *)dl);
        return -1;
    }

    memcpy(&dl->cid, cid, sizeof(*cid));

    /* 手动触发一次 main_logic，让握手包发出去 */
    xqc_engine_main_logic(dl->engine);

    return 0;
}

/* ======================= 公共 API ======================= */

xqc_downloader_t *
xqc_downloader_create(xqc_player_client_args_t *args,
                      const xqc_downloader_callbacks_t *cbs,
                      void *user_ctx)
{
    if (!args || !strlen(args->net_cfg.base_url)) {
        LOGE("XPlayerNet",
             "event=downloader_create_failed reason=missing_base_url");
        return NULL;
    }

    xqc_downloader_t *dl = (xqc_downloader_t *)calloc(1, sizeof(*dl));
    if (!dl) {
        LOGE("DL", "calloc downloader failed");
        return NULL;
    }

    dl->wake_pipe[0] = -1;
    dl->wake_pipe[1] = -1;
    dl->break_on_idle = 1;
    dl->args = args;
    LOGI("XPlayerNet",
         "event=downloader_create dl=%p multipath=%d reinjection=%d "
         "init_max_path_id=%" PRIu64 " scheduler=%s client_cc=%d "
         "mp_ack_k=%.3f",
         (void *)dl, args->quic_cfg.multipath,
         args->quic_cfg.reinjection, args->quic_cfg.init_max_path_id,
         args->quic_cfg.mp_sched, (int)args->net_cfg.cc,
         args->quic_cfg.mp_ack_k);

    /* 用 base_url 解析出 scheme/host/port/path */
    const char *first_url = args->net_cfg.base_url;
    if (xqc_dl_parse_url(first_url, &dl->base_url) < 0) {
        LOGE("DL", "parse base url failed");
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    if (cbs) {
        dl->cbs = *cbs;
    }
    dl->user_ctx = user_ctx;

    dl->eb = event_base_new();
    if (!dl->eb) {
        LOGE("DL", "event_base_new failed");
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    if (xqc_dl_init_wakeup(dl) < 0) {
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    /* 初始化第一个 path（fd + ev_socket + peer_addr），使用 iflist[0] */
    if (xqc_dl_init_first_path(dl) < 0) {
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    dl->ev_engine = evtimer_new(dl->eb, xqc_dl_engine_event_cb, dl);
    if (!dl->ev_engine) {
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    if (xqc_dl_init_engine(dl) < 0) {
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    if (xqc_dl_connect(dl) < 0) {
        xqc_dl_cleanup_resources(dl);
        free(dl);
        return NULL;
    }

    LOGI("XPlayerNet",
         "event=downloader_ready dl=%p scheme=%s host=%s port=%u ifcnt=%d "
         "total_paths=%d active_paths=%d",
         (void *)dl, dl->base_url.scheme, dl->base_url.host,
         (unsigned)dl->base_url.port,
         dl->args ? dl->args->net_cfg.ifcnt : 0,
         dl->total_path_cnt, dl->active_path_cnt);

    return dl;
}

int
xqc_downloader_send(xqc_downloader_t *dl,
                    const xqc_downloader_request_t *req,
                    uint64_t *stream_id)
{
    if (!dl || !req || !req->method || !req->url) {
        LOGE("XPlayerRequest",
             "event=request_rejected dl=%p reason=invalid_argument",
             (void *)dl);
        return -1;
    }
    if (dl->closed || dl->destroying || dl->terminal_error != 0
        || !dl->engine) {
        LOGE("XPlayerRequest",
             "event=request_rejected dl=%p kind=%s video=%d chunk=%d "
             "rep=%d reason=transport_closed terminal_error=%d "
             "destroying=%d",
             (void *)dl, xqc_dl_request_kind_name(req->request_type),
             req->video_index, req->chunk_index, req->rep_index,
             dl->terminal_error, dl->destroying);
        return -1;
    }

    xqc_dl_url_t u;
    if (xqc_dl_parse_url(req->url, &u) < 0) {
        LOGE("XPlayerRequest",
             "event=request_rejected dl=%p kind=%s video=%d chunk=%d "
             "rep=%d reason=invalid_url",
             (void *)dl, xqc_dl_request_kind_name(req->request_type),
             req->video_index, req->chunk_index, req->rep_index);
        return -1;
    }

    /* 简单防御：host:port 要和 base_url 一致 */
    if (strcmp(u.host, dl->base_url.host) != 0 || u.port != dl->base_url.port) {
        LOGE("DL", "send: host/port mismatch with base_url "
                   "(%s:%u) vs (%s:%u)",
             u.host, (unsigned)u.port,
             dl->base_url.host, (unsigned)dl->base_url.port);
        return -1;
    }

    xqc_dl_stream_t *s = (xqc_dl_stream_t *)calloc(1, sizeof(*s));
    if (!s) {
        LOGE("DL", "calloc stream failed");
        return -1;
    }
    s->dl         = dl;
    s->start_time = 0;
    s->hdr_sent   = 0;
    s->recv_fin   = 0;
    s->authority_dup = NULL;
    s->extra_hdr_name_dup = NULL;
    s->extra_hdr_value_dup = NULL;
    s->extra_hdr_dup_count = 0;

    /* 拷贝一份 request 描述（浅拷贝，里面都是指针） */
    s->req = *req;

    /* 记录 path 副本 */
    strncpy(s->path, u.path, sizeof(s->path) - 1);
    s->path[sizeof(s->path) - 1] = '\0';

    size_t extra_count = req->headers ? req->headers_count : 0;
    size_t hdr_cap = 4 + extra_count; /* :method/:scheme/:authority/:path + extra */
    s->hdr_buf = (xqc_http_header_t *)calloc(hdr_cap, sizeof(xqc_http_header_t));
    if (!s->hdr_buf) {
        LOGE("DL", "calloc hdr_buf failed");
        free(s);
        return -1;
    }
    if (extra_count > 0) {
        s->extra_hdr_name_dup =
            (char **)calloc(extra_count, sizeof(char *));
        s->extra_hdr_value_dup =
            (char **)calloc(extra_count, sizeof(char *));
        if (!s->extra_hdr_name_dup || !s->extra_hdr_value_dup) {
            xqc_dl_stream_free_header_storage(s);
            free(s);
            return -1;
        }
        s->extra_hdr_dup_count = extra_count;
    }

    size_t idx = 0;

    /* :method */
    s->hdr_buf[idx].name.iov_base  = (void *)":method";
    s->hdr_buf[idx].name.iov_len   = strlen(":method");
    s->hdr_buf[idx].value.iov_base = (void *)req->method;
    s->hdr_buf[idx].value.iov_len  = strlen(req->method);
    idx++;

    /* :scheme */
    s->hdr_buf[idx].name.iov_base  = (void *)":scheme";
    s->hdr_buf[idx].name.iov_len   = strlen(":scheme");
    s->hdr_buf[idx].value.iov_base = (void *)dl->base_url.scheme;
    s->hdr_buf[idx].value.iov_len  = strlen(dl->base_url.scheme);
    idx++;

    /* :authority  => host:port */
    char authority[300];
    snprintf(authority, sizeof(authority), "%s:%u",
             dl->base_url.host, (unsigned)dl->base_url.port);
    s->authority_dup = strdup(authority);
    if (!s->authority_dup) {
        xqc_dl_stream_free_header_storage(s);
        free(s);
        return -1;
    }
    s->hdr_buf[idx].name.iov_base  = (void *)":authority";
    s->hdr_buf[idx].name.iov_len   = strlen(":authority");
    s->hdr_buf[idx].value.iov_base = (void *)s->authority_dup;
    s->hdr_buf[idx].value.iov_len  = strlen(s->authority_dup);
    idx++;

    /* :path */
    s->hdr_buf[idx].name.iov_base  = (void *)":path";
    s->hdr_buf[idx].name.iov_len   = strlen(":path");
    s->hdr_buf[idx].value.iov_base = (void *)s->path;
    s->hdr_buf[idx].value.iov_len  = strlen(s->path);
    idx++;

    /* 额外请求头 */
    for (size_t i = 0; i < extra_count; ++i) {
        s->extra_hdr_name_dup[i] = strdup(req->headers[i].name);
        s->extra_hdr_value_dup[i] = strdup(req->headers[i].value);
        if (!s->extra_hdr_name_dup[i] || !s->extra_hdr_value_dup[i]) {
            xqc_dl_stream_free_header_storage(s);
            free(s);
            return -1;
        }
        s->hdr_buf[idx].name.iov_base  = (void *)s->extra_hdr_name_dup[i];
        s->hdr_buf[idx].name.iov_len   = strlen(s->extra_hdr_name_dup[i]);
        s->hdr_buf[idx].value.iov_base = (void *)s->extra_hdr_value_dup[i];
        s->hdr_buf[idx].value.iov_len  = strlen(s->extra_hdr_value_dup[i]);
        idx++;
    }

    s->hdr_cnt         = idx;
    s->h3_hdrs.count   = s->hdr_cnt;
    s->h3_hdrs.headers = s->hdr_buf;

    xqc_stream_settings_t st;
    memset(&st, 0, sizeof(st));
    st.recv_rate_bytes_per_sec = 0;

    s->h3_request = xqc_h3_request_create(dl->engine, &dl->cid, &st, s);
    s->req.h3_request = s->h3_request;

    if (!s->h3_request) {
        LOGE("XPlayerRequest",
             "event=request_create_failed dl=%p kind=%s video=%d chunk=%d "
             "rep=%d reason=xquic_create_failed",
             (void *)dl, xqc_dl_request_kind_name(req->request_type),
             req->video_index, req->chunk_index, req->rep_index);
        xqc_dl_stream_free_header_storage(s);
        free(s);
        return -1;
    }

    s->stream_id = (uint64_t)xqc_h3_stream_id(s->h3_request);
    s->stream_id_valid = 1;
    if (stream_id) *stream_id = s->stream_id;
    xqc_dl_stream_all_link(dl, s);

    if (xqc_dl_h3_request_send(s) < 0) {
        LOGE("XPlayerRequest",
             "event=request_create_failed dl=%p kind=%s video=%d chunk=%d "
             "rep=%d reason=send_headers_failed",
             (void *)dl, xqc_dl_request_kind_name(req->request_type),
             req->video_index, req->chunk_index, req->rep_index);
        xqc_dl_stream_abandon_created_request(s);
        return -1;
    }

    xqc_dl_stream_link(dl, s);
    s->counted_inflight = 1;
    dl->inflight++;
    LOGI("XPlayerRequest",
         "event=request_started dl=%p kind=%s stream_id=%" PRIu64
         " video=%d chunk=%d rep=%d extra_header_count=%zu inflight=%d",
         (void *)dl, xqc_dl_request_kind_name(req->request_type),
         s->stream_id, req->video_index, req->chunk_index,
         req->rep_index, extra_count, dl->inflight);
    return 0;
}

static int
xqc_dl_cancel_video_active(xqc_downloader_t *dl, int video_index,
                           int before_chunk)
{
    if (!dl || video_index < 0 || before_chunk < -1) return -1;

    uint64_t generation = ++dl->cancel_generation;
    if (generation == 0) generation = ++dl->cancel_generation;
    for (xqc_dl_stream_t *s = dl->active_streams; s; s = s->next_active) {
        if ((s->req.request_type == VIDEO_CHUNK
             || s->req.request_type == AUDIO_CHUNK)
            && s->req.video_index == video_index
            && (before_chunk < 0 || s->req.chunk_index < before_chunk)
            && s->h3_request != NULL
            && !s->finished)
        {
            s->cancel_generation = generation;
        }
    }

    int cancelled = 0;
    for (;;) {
        xqc_dl_stream_t *match = NULL;
        for (xqc_dl_stream_t *s = dl->active_streams; s;
             s = s->next_active) {
            if (s->cancel_generation == generation) {
                match = s;
                break;
            }
        }
        if (!match) break;

        match->cancel_generation = 0;
        uint64_t sid;
        if (xqc_dl_stream_id(match, &sid) == 0) {
            LOGI("DL", "cancel video request: video=%d chunk=%d stream=%" PRIu64,
                 video_index, match->req.chunk_index, sid);
        } else {
            LOGI("DL", "cancel video request: video=%d chunk=%d stream=unknown",
                 video_index, match->req.chunk_index);
        }
        xqc_dl_stream_finish(match, XQC_DL_ERR_CANCELLED);
        cancelled++;
    }

    if (cancelled > 0 && dl->engine) {
        xqc_engine_main_logic(dl->engine);
    }
    return cancelled;
}

static void
xqc_dl_cancel_video_task(void *user_ctx)
{
    xqc_dl_cancel_video_task_t *ctx =
        (xqc_dl_cancel_video_task_t *)user_ctx;
    if (!ctx) return;
    xqc_downloader_t *dl = ctx->dl;
    int video_index = ctx->video_index;
    int before_chunk = ctx->before_chunk;
    free(ctx);
    (void)xqc_dl_cancel_video_active(dl, video_index, before_chunk);
}

int
xqc_downloader_cancel_video(xqc_downloader_t *dl, int video_index)
{
    if (!dl || video_index < 0) return -1;

    xqc_dl_cancel_video_task_t *ctx =
        (xqc_dl_cancel_video_task_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return -1;

    ctx->dl = dl;
    ctx->video_index = video_index;
    ctx->before_chunk = -1;

    if (xqc_downloader_post_internal(dl, xqc_dl_cancel_video_task, ctx,
                                     free) < 0) {
        free(ctx);
        return -1;
    }

    return 0;
}

int
xqc_downloader_cancel_video_before_chunk(xqc_downloader_t *dl,
                                         int video_index,
                                         int before_chunk)
{
    if (!dl || video_index < 0 || before_chunk < 0) return -1;

    xqc_dl_cancel_video_task_t *ctx =
        (xqc_dl_cancel_video_task_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return -1;

    ctx->dl = dl;
    ctx->video_index = video_index;
    ctx->before_chunk = before_chunk;

    if (xqc_downloader_post_internal(dl, xqc_dl_cancel_video_task, ctx,
                                     free) < 0) {
        free(ctx);
        return -1;
    }

    return 0;
}

int
xqc_downloader_cancel_video_now(xqc_downloader_t *dl, int video_index)
{
    return xqc_dl_cancel_video_active(dl, video_index, -1) < 0 ? -1 : 0;
}

int
xqc_downloader_cancel_video_before_chunk_now(xqc_downloader_t *dl,
                                              int video_index,
                                              int before_chunk)
{
    if (before_chunk < 0) return -1;
    return xqc_dl_cancel_video_active(dl, video_index, before_chunk) < 0
        ? -1 : 0;
}

int
xqc_downloader_run(xqc_downloader_t *dl)
{
    if (!dl || !dl->eb) return -1;
    int event_result = event_base_dispatch(dl->eb);
    if (dl->terminal_error != 0) {
        LOGE("XPlayerNet",
             "event=downloader_run_terminal dl=%p terminal_error=%d "
             "event_result=%d inflight=%d",
             (void *)dl, dl->terminal_error, event_result, dl->inflight);
        return -dl->terminal_error;
    }
    return event_result;
}

static void
xqc_dl_stop_task(void *user_ctx)
{
    xqc_downloader_t *dl = (xqc_downloader_t *)user_ctx;
    if (dl && dl->eb) {
        (void)event_base_loopbreak(dl->eb);
    }
}

int
xqc_downloader_stop(xqc_downloader_t *dl)
{
    if (!dl || !dl->eb) {
        return -1;
    }
    return xqc_downloader_post(dl, xqc_dl_stop_task, dl);
}

static int
xqc_downloader_post_internal(xqc_downloader_t *dl,
                             xqc_downloader_task_pt task,
                             void *user_ctx,
                             xqc_downloader_task_pt discard)
{
    if (!dl || !task || !dl->task_lock_inited || dl->wake_pipe[1] < 0) {
        return -1;
    }

    xqc_dl_task_t *node = (xqc_dl_task_t *)calloc(1, sizeof(*node));
    if (!node) {
        return -1;
    }

    node->task = task;
    node->user_ctx = user_ctx;
    node->discard = discard;

    pthread_mutex_lock(&dl->task_lock);
    if (dl->task_tail) {
        dl->task_tail->next = node;
    } else {
        dl->task_head = node;
    }
    dl->task_tail = node;

    uint8_t wake = 1;
    for (;;) {
        ssize_t n = write(dl->wake_pipe[1], &wake, sizeof(wake));
        if (n == (ssize_t)sizeof(wake)) {
            pthread_mutex_unlock(&dl->task_lock);
            break;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* A prior byte already makes the entire queued batch runnable. */
            pthread_mutex_unlock(&dl->task_lock);
            break;
        }
        /* The owner cannot detach nodes while task_lock is held. Remove only
         * this failed post so the caller may safely reclaim user_ctx. */
        xqc_dl_task_t *previous = NULL;
        for (xqc_dl_task_t *current = dl->task_head; current;
             current = current->next) {
            if (current == node) break;
            previous = current;
        }
        if (previous) {
            previous->next = node->next;
        } else if (dl->task_head == node) {
            dl->task_head = node->next;
        }
        if (dl->task_tail == node) dl->task_tail = previous;
        pthread_mutex_unlock(&dl->task_lock);
        free(node);
        return -1;
    }

    return 0;
}

int
xqc_downloader_post(xqc_downloader_t *dl,
                    xqc_downloader_task_pt task,
                    void *user_ctx)
{
    return xqc_downloader_post_internal(dl, task, user_ctx, NULL);
}

void
xqc_downloader_set_break_on_idle(xqc_downloader_t *dl, int break_on_idle)
{
    if (!dl) {
        return;
    }

    dl->break_on_idle = break_on_idle ? 1 : 0;
}

void
xqc_downloader_update_qoe(xqc_downloader_t *dl,
                          xqc_conn_qoe_state_t qoe_state)
{
    if (!dl || !dl->h3_conn) {
        return;
    }

    uint64_t stream_size = qoe_state.stream_size > XQC_QOE_MAX_STREAM
                           ? XQC_QOE_MAX_STREAM
                           : qoe_state.stream_size;
    LOGD("QoE Allocation",
         "allocation version=%" PRIu64 " streams=%" PRIu64 " buffered=%.3fs",
         qoe_state.allocation_version, stream_size, qoe_state.buffered_time);
    for (uint64_t i = 0; i < stream_size; ++i) {
        LOGD("QoE Allocation", "video=%d chunk=%d ratio=%.3f",
             qoe_state.video_indices[i],
             qoe_state.chunk_indices[i],
             (double)qoe_state.ratios[i] / 1000.0);
    }

    xqc_h3_conn_update_qoe(dl->h3_conn, qoe_state);
}

typedef struct xqc_dl_network_update_s {
    xqc_downloader_t *downloader;
    int network_type;
    int available;
    uint64_t network_handle;
} xqc_dl_network_update_t;

static void
xqc_dl_update_network_task(void *opaque)
{
    xqc_dl_network_update_t *update = (xqc_dl_network_update_t *)opaque;
    if (!update) return;
    xqc_downloader_t *dl = update->downloader;
    int network_type = update->network_type;
    if (dl && network_type >= 0 && network_type < 3) {
        dl->network_available[network_type] = update->available ? 1 : 0;
        dl->network_handles[network_type] =
            update->available ? update->network_handle : 0;
        int path_seq = network_type == 1 ? 1 : 0;
        int path_present = path_seq < dl->total_path_cnt
            && dl->paths[path_seq].fd >= 0;
        uint64_t path_id = path_present ? dl->paths[path_seq].path_id : 0;
        int path_fd = path_present ? dl->paths[path_seq].fd : -1;
        LOGI("XPlayerNet",
             "event=network_update_applied dl=%p kind=%s available=%d "
             "handle=0x%016" PRIx64 " path_seq=%d path_present=%d path_id=%" PRIu64
             " fd=%d",
             (void *)dl, xqc_dl_network_kind_name(network_type),
             update->available, update->network_handle, path_seq,
             path_present, path_id, path_fd);
#if defined(__ANDROID__)
        if (path_present) {
            net_handle_t handle = update->available
                ? (net_handle_t)update->network_handle
                : NETWORK_UNSPECIFIED;
            int bind_rc = android_setsocknetwork(handle, path_fd);
            int bind_errno = bind_rc == 0 ? 0 : errno;
            if (bind_rc == 0) {
                LOGI("XPlayerNet",
                     "event=socket_network_bind stage=update outcome=success "
                     "dl=%p kind=%s available=%d handle=0x%016" PRIx64
                     " path_seq=%d path_id=%" PRIu64 " fd=%d errno=0",
                     (void *)dl, xqc_dl_network_kind_name(network_type),
                     update->available, update->network_handle, path_seq,
                     path_id, path_fd);
            } else {
                LOGW("XPlayerNet",
                     "event=socket_network_bind stage=update outcome=failure "
                     "dl=%p kind=%s available=%d handle=0x%016" PRIx64
                     " path_seq=%d path_id=%" PRIu64 " fd=%d errno=%d",
                     (void *)dl, xqc_dl_network_kind_name(network_type),
                     update->available, update->network_handle, path_seq,
                     path_id, path_fd, bind_errno);
            }
        }
#endif
    }
    free(update);
}

int
xqc_downloader_update_network(xqc_downloader_t *dl, int network_type,
                              int available, uint64_t network_handle)
{
    if (!dl || network_type < 0 || network_type >= 3
        || (available && network_handle == 0)) {
        LOGE("XPlayerNet",
             "event=network_update_rejected dl=%p kind=%s available=%d "
             "handle=0x%016" PRIx64 " reason=invalid_argument",
             (void *)dl, xqc_dl_network_kind_name(network_type), available,
             network_handle);
        return -1;
    }
    LOGI("XPlayerNet",
         "event=network_update_enqueue_requested dl=%p kind=%s available=%d "
         "handle=0x%016" PRIx64,
         (void *)dl, xqc_dl_network_kind_name(network_type), available,
         network_handle);
    xqc_dl_network_update_t *update =
        (xqc_dl_network_update_t *)calloc(1, sizeof(*update));
    if (!update) {
        LOGE("XPlayerNet",
             "event=network_update_enqueue_failed dl=%p kind=%s "
             "available=%d handle=0x%016" PRIx64 " reason=no_memory",
             (void *)dl, xqc_dl_network_kind_name(network_type), available,
             network_handle);
        return -1;
    }
    update->downloader = dl;
    update->network_type = network_type;
    update->available = available ? 1 : 0;
    update->network_handle = network_handle;
    if (xqc_downloader_post_internal(dl, xqc_dl_update_network_task, update,
                                     free) < 0) {
        LOGE("XPlayerNet",
             "event=network_update_enqueue_failed dl=%p kind=%s "
             "available=%d handle=0x%016" PRIx64 " reason=post_failed",
             (void *)dl, xqc_dl_network_kind_name(network_type), available,
             network_handle);
        free(update);
        return -1;
    }
    LOGI("XPlayerNet",
         "event=network_update_enqueued dl=%p kind=%s available=%d "
         "handle=0x%016" PRIx64,
         (void *)dl, xqc_dl_network_kind_name(network_type), available,
         network_handle);
    return 0;
}

void
xqc_downloader_destroy(xqc_downloader_t *dl)
{
    if (!dl) return;

    LOGI("XPlayerNet",
         "event=downloader_destroy dl=%p total_paths=%d active_paths=%d "
         "inflight=%d closed=%d terminal_error=%d",
         (void *)dl, dl->total_path_cnt, dl->active_path_cnt,
         dl->inflight, dl->closed, dl->terminal_error);
    xqc_dl_cleanup_resources(dl);
    free(dl);
}
