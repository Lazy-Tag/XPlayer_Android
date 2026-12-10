/* Exercise downloader clock-domain and H3 close ownership without a network. */
#include "../../upstream/network/xqc_downloader.c"

#include <assert.h>
#include <stddef.h>
#include <sys/time.h>

#define FAKE_REQUEST_COUNT 8

typedef struct {
    xqc_h3_request_t *request;
    xqc_dl_stream_t *stream;
} fake_request_entry_t;

typedef struct {
    int completion_count;
    int last_error;
    int try_reentrant_send;
    int rejected_reentrant_send;
    int reenter_cancel;
    int cancel_reentered;
} completion_state_t;

static max_align_t g_fake_request_storage[FAKE_REQUEST_COUNT];
static fake_request_entry_t g_fake_requests[FAKE_REQUEST_COUNT];
static int g_fake_request_count;
static int g_request_create_count;
static int g_request_close_count;
static int g_request_close_sync;
static int g_send_headers_result = 1;
static int g_loopbreak_count;

static xqc_h3_request_t *
fake_request_at(int index)
{
    assert(index >= 0 && index < FAKE_REQUEST_COUNT);
    return (xqc_h3_request_t *)&g_fake_request_storage[index];
}

static void
fake_register_request(xqc_h3_request_t *request, xqc_dl_stream_t *stream)
{
    assert(g_fake_request_count < FAKE_REQUEST_COUNT);
    g_fake_requests[g_fake_request_count].request = request;
    g_fake_requests[g_fake_request_count].stream = stream;
    g_fake_request_count++;
}

static xqc_dl_stream_t *
fake_find_stream(xqc_h3_request_t *request)
{
    for (int i = 0; i < g_fake_request_count; ++i) {
        if (g_fake_requests[i].request == request) {
            return g_fake_requests[i].stream;
        }
    }
    return NULL;
}

static void
fake_reset(void)
{
    memset(g_fake_requests, 0, sizeof(g_fake_requests));
    g_fake_request_count = 0;
    g_request_create_count = 0;
    g_request_close_count = 0;
    g_request_close_sync = 0;
    g_send_headers_result = 1;
    g_loopbreak_count = 0;
}

static void
completion_cb(xqc_downloader_t *dl,
              const xqc_downloader_request_t *request,
              int error_code,
              const xqc_downloader_stats_t *stats,
              void *opaque)
{
    (void)request;
    (void)stats;
    completion_state_t *state = (completion_state_t *)opaque;
    state->completion_count++;
    state->last_error = error_code;

    if (state->try_reentrant_send) {
        xqc_downloader_request_t probe;
        memset(&probe, 0, sizeof(probe));
        probe.method = "GET";
        probe.url = "https://example.invalid:8443/probe";
        probe.request_type = VIDEO_CHUNK;
        int create_count_before = g_request_create_count;
        assert(xqc_downloader_send(dl, &probe, NULL) < 0);
        assert(g_request_create_count == create_count_before);
        state->rejected_reentrant_send++;
    }
    if (state->reenter_cancel && !state->cancel_reentered
        && error_code == XQC_DL_ERR_CANCELLED) {
        state->cancel_reentered = 1;
        assert(xqc_dl_cancel_video_active(dl, 0, -1) == 2);
    }
}

static void
init_downloader(xqc_downloader_t *dl, completion_state_t *state)
{
    memset(dl, 0, sizeof(*dl));
    dl->eb = (struct event_base *)(uintptr_t)1;
    dl->engine = (xqc_engine_t *)(uintptr_t)1;
    dl->break_on_idle = 1;
    dl->cbs.on_response_complete = completion_cb;
    dl->user_ctx = state;
    memcpy(dl->base_url.scheme, "https", sizeof("https"));
    memcpy(dl->base_url.host, "example.invalid", sizeof("example.invalid"));
    dl->base_url.port = 8443;
}

static xqc_dl_stream_t *
make_counted_stream(xqc_downloader_t *dl, int request_index)
{
    xqc_dl_stream_t *stream =
        (xqc_dl_stream_t *)calloc(1, sizeof(*stream));
    assert(stream != NULL);
    stream->dl = dl;
    stream->h3_request = fake_request_at(request_index);
    stream->req.h3_request = stream->h3_request;
    stream->req.method = "GET";
    stream->req.url = "https://example.invalid:8443/media";
    stream->req.request_type = VIDEO_CHUNK;
    stream->req.video_index = 0;
    stream->req.chunk_index = request_index;
    stream->stream_id = (uint64_t)(request_index * 4);
    stream->stream_id_valid = 1;
    stream->counted_inflight = 1;
    xqc_dl_stream_all_link(dl, stream);
    xqc_dl_stream_link(dl, stream);
    dl->inflight++;
    fake_register_request(stream->h3_request, stream);
    return stream;
}

static void
test_clock_domains(void)
{
    struct timeval wall;
    assert(gettimeofday(&wall, NULL) == 0);
    xqc_usec_t wall_us = (xqc_usec_t)wall.tv_sec * 1000000u
                         + (xqc_usec_t)wall.tv_usec;
    xqc_usec_t ingress_us = xqc_dl_packet_recv_time();
    xqc_usec_t algorithm_us = xplayer_now_usec();
    xqc_usec_t wall_delta = ingress_us > wall_us
        ? ingress_us - wall_us : wall_us - ingress_us;

    assert(wall_delta < 5000000u);
    /* The test hosts use boot-relative CLOCK_MONOTONIC.  A one-day gap is
     * enough to catch accidentally feeding it into realtime xquic state. */
    assert(ingress_us > algorithm_us);
    assert(ingress_us - algorithm_us > 86400ULL * 1000000ULL);
}

static void
test_async_close_is_idempotent(void)
{
    fake_reset();
    completion_state_t state = {0};
    xqc_downloader_t dl;
    init_downloader(&dl, &state);
    xqc_dl_stream_t *stream = make_counted_stream(&dl, 0);

    xqc_dl_stream_finish(stream, 0);
    assert(state.completion_count == 1);
    assert(dl.inflight == 0 && dl.active_streams == NULL);
    assert(dl.all_streams == stream);
    assert(g_request_close_count == 1);
    assert(g_loopbreak_count >= 1);

    xqc_dl_stream_finish(stream, XQC_DL_ERR_CONNECTION_CLOSED);
    assert(state.completion_count == 1);
    assert(dl.inflight == 0);

    assert(xqc_dl_h3_request_close_notify(fake_request_at(0), stream) == 0);
    assert(dl.all_streams == NULL);
}

static void
test_sync_close_can_free_before_completion_callback(void)
{
    fake_reset();
    g_request_close_sync = 1;
    completion_state_t state = {0};
    xqc_downloader_t dl;
    init_downloader(&dl, &state);
    xqc_dl_stream_t *stream = make_counted_stream(&dl, 1);

    xqc_dl_stream_finish(stream, 0);
    assert(state.completion_count == 1);
    assert(state.last_error == 0);
    assert(dl.inflight == 0);
    assert(dl.active_streams == NULL && dl.all_streams == NULL);
    assert(g_request_close_count == 1);
}

static void
test_transport_close_drains_and_blocks_reentrant_send(void)
{
    fake_reset();
    g_request_close_sync = 1;
    completion_state_t state = {
        .try_reentrant_send = 1,
    };
    xqc_downloader_t dl;
    init_downloader(&dl, &state);
    xqc_dl_stream_t *first = make_counted_stream(&dl, 2);
    (void)make_counted_stream(&dl, 3);

    assert(xqc_dl_conn_closing_notify(NULL, NULL, -77, &dl) == XQC_OK);
    assert(dl.closed == 1);
    assert(dl.terminal_error == XQC_DL_ERR_CONNECTION_CLOSED);
    assert(g_loopbreak_count == 1);

    assert(xqc_dl_h3_request_close_notify(fake_request_at(2), first) == 0);
    assert(state.completion_count == 2);
    assert(state.last_error == XQC_DL_ERR_CONNECTION_CLOSED);
    assert(state.rejected_reentrant_send == 2);
    assert(g_request_create_count == 0);
    assert(dl.inflight == 0);
    assert(dl.active_streams == NULL && dl.all_streams != NULL);
    assert(g_loopbreak_count >= 1);
    assert(xqc_downloader_run(&dl) == -XQC_DL_ERR_CONNECTION_CLOSED);

    /* xqc_conn_destroy owns sibling physical destruction after its outer
     * iterator advances; downloader close_notify must not close it reentrantly. */
    xqc_dl_stream_t *remaining = fake_find_stream(fake_request_at(3));
    assert(remaining != NULL);
    assert(xqc_dl_h3_request_close_notify(fake_request_at(3), remaining) == 0);
    assert(dl.all_streams == NULL);
    assert(g_request_close_count == 0);
}

static void
test_destroy_suppresses_player_completion(void)
{
    fake_reset();
    completion_state_t state = {0};
    xqc_downloader_t dl;
    init_downloader(&dl, &state);
    xqc_dl_stream_t *stream = make_counted_stream(&dl, 4);
    dl.destroying = 1;

    assert(xqc_dl_h3_request_close_notify(fake_request_at(4), stream) == 0);
    assert(state.completion_count == 0);
    assert(dl.inflight == 0);
    assert(dl.active_streams == NULL && dl.all_streams == NULL);
}

static void
test_cancel_generation_survives_completion_reentry(void)
{
    fake_reset();
    g_request_close_sync = 1;
    completion_state_t state = {
        .reenter_cancel = 1,
    };
    xqc_downloader_t dl;
    init_downloader(&dl, &state);
    (void)make_counted_stream(&dl, 5);
    (void)make_counted_stream(&dl, 6);
    (void)make_counted_stream(&dl, 7);

    /* The outer generation owns its first match; its callback recursively
     * cancels the two remaining originals.  Neither loop keeps a next pointer
     * across the callback/free boundary. */
    assert(xqc_dl_cancel_video_active(&dl, 0, -1) == 1);
    assert(state.cancel_reentered == 1);
    assert(state.completion_count == 3);
    assert(state.last_error == XQC_DL_ERR_CANCELLED);
    assert(g_request_close_count == 3);
    assert(dl.inflight == 0);
    assert(dl.active_streams == NULL && dl.all_streams == NULL);
}

static void
test_send_headers_failure_has_single_owner_and_no_completion(void)
{
    fake_reset();
    g_send_headers_result = -9;
    completion_state_t state = {0};
    xqc_downloader_t dl;
    init_downloader(&dl, &state);

    xqc_downloader_request_t request;
    memset(&request, 0, sizeof(request));
    request.method = "GET";
    request.url = "https://example.invalid:8443/manifest.mpd";
    request.request_type = MPD_FILE;
    request.video_index = 0;
    request.chunk_index = -1;
    request.rep_index = -1;

    assert(xqc_downloader_send(&dl, &request, NULL) < 0);
    assert(g_request_create_count == 1);
    assert(g_request_close_count == 1);
    assert(state.completion_count == 0);
    assert(dl.inflight == 0 && dl.active_streams == NULL);
    assert(dl.all_streams != NULL);

    xqc_dl_stream_t *stream = dl.all_streams;
    xqc_h3_request_t *handle = fake_request_at(0);
    assert(fake_find_stream(handle) == stream);
    assert(xqc_dl_h3_request_close_notify(handle, stream) == 0);
    assert(dl.all_streams == NULL);

    /* The same ownership rule must hold if close_notify is synchronous. */
    fake_reset();
    g_send_headers_result = -9;
    g_request_close_sync = 1;
    memset(&state, 0, sizeof(state));
    init_downloader(&dl, &state);
    assert(xqc_downloader_send(&dl, &request, NULL) < 0);
    assert(g_request_create_count == 1);
    assert(g_request_close_count == 1);
    assert(state.completion_count == 0);
    assert(dl.inflight == 0);
    assert(dl.active_streams == NULL && dl.all_streams == NULL);
}

/* ---- Minimal xquic/libevent fakes retained by the focused code paths. ---- */

int
event_base_loopexit(struct event_base *base, struct timeval *tv)
{
    (void)base;
    (void)tv;
    g_loopbreak_count++;
    return 0;
}

int
event_base_dispatch(struct event_base *base)
{
    (void)base;
    return 0;
}

void
xqc_engine_main_logic(xqc_engine_t *engine)
{
    (void)engine;
}

xqc_h3_request_t *
xqc_h3_request_create(xqc_engine_t *engine, const xqc_cid_t *cid,
                      xqc_stream_settings_t *settings, void *user_data)
{
    (void)engine;
    (void)cid;
    (void)settings;
    assert(g_request_create_count < FAKE_REQUEST_COUNT);
    xqc_h3_request_t *request = fake_request_at(g_request_create_count);
    g_request_create_count++;
    fake_register_request(request, (xqc_dl_stream_t *)user_data);
    return request;
}

xqc_request_stats_t
xqc_h3_request_get_stats(xqc_h3_request_t *request)
{
    (void)request;
    xqc_request_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    memcpy(stats.assembling_delay, "0", sizeof("0"));
    return stats;
}

xqc_stream_id_t
xqc_h3_stream_id(xqc_h3_request_t *request)
{
    for (int i = 0; i < g_fake_request_count; ++i) {
        if (g_fake_requests[i].request == request) return (xqc_stream_id_t)(i * 4);
    }
    return 0;
}

ssize_t
xqc_h3_request_send_headers(xqc_h3_request_t *request,
                            xqc_http_headers_t *headers, uint8_t fin)
{
    (void)request;
    (void)headers;
    (void)fin;
    return g_send_headers_result;
}

xqc_int_t
xqc_h3_request_close(xqc_h3_request_t *request)
{
    g_request_close_count++;
    if (g_request_close_sync) {
        xqc_dl_stream_t *stream = fake_find_stream(request);
        assert(stream != NULL);
        assert(xqc_dl_h3_request_close_notify(request, stream) == 0);
    }
    return XQC_OK;
}

int
main(void)
{
    test_clock_domains();
    test_async_close_is_idempotent();
    test_sync_close_can_free_before_completion_callback();
    test_transport_close_drains_and_blocks_reentrant_send();
    test_destroy_suppresses_player_completion();
    test_cancel_generation_survives_completion_reentry();
    test_send_headers_failure_has_single_owner_and_no_completion();
    return 0;
}
