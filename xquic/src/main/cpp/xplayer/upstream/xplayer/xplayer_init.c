#include "xplayer_init.h"

#include "xplayer_ctx.h"
#include "xplayer_consumer.h"
#include "xplayer_idle_checker.h"
#include "xplayer_log.h"
#include "xplayer_request.h"
#include "xplayer_util.h"
#include "xqc_abr_amphi.h"
#include "xqc_abr_common.h"
#include "xqc_abr_dashlet_online.h"
#include "xqc_abr_deload.h"
#include "xqc_abr_gamora.h"
#include "xqc_gamora_policy.h"
#include "xqc_abr_dashlet_mpc.h"
#include "xqc_abr_oracle.h"
#include "xqc_mp4_box.h"
#include "xqc_mp4_index.h"
#include "xqc_mpd.h"
#include "xqc_smdp_allocation_worker.h"
#include "xqc_smdp_state.h"
#include "xqc_video_ctx.h"
#include "xqc_video_gamora.h"
#include "xqc_preload.h"
#include "xqc_video_switch_model.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
xqc_player_load_abr_decision_trace(xqc_player_ctx_t *xplayer,
                                   const char *path)
{
    if (!xplayer || !path || path[0] == '\0') {
        return 0;
    }

    FILE *fp = fopen(path, "r");
    if (!fp) {
        LOGE("ABR Replay", "open decision trace failed: %s", path);
        return -1;
    }

    xqc_abr_decision_t *items = NULL;
    size_t count = 0;
    size_t capacity = 0;
    size_t line_no = 0;
    char line[256];

    while (fgets(line, sizeof(line), fp)) {
        line_no++;
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p == '\0' || *p == '#') {
            continue;
        }

        xqc_abr_decision_t d;
        if (sscanf(p, "%d %d %d",
                   &d.video_index, &d.chunk_index, &d.rep_index) != 3)
        {
            LOGE("ABR Replay", "bad decision trace line %zu in %s",
                 line_no, path);
            free(items);
            fclose(fp);
            return -1;
        }

        if (count == capacity) {
            size_t new_capacity = capacity == 0 ? 64 : capacity * 2;
            xqc_abr_decision_t *new_items =
                realloc(items, new_capacity * sizeof(*new_items));
            if (!new_items) {
                LOGE("ABR Replay", "alloc decision trace failed");
                free(items);
                fclose(fp);
                return -1;
            }
            items = new_items;
            capacity = new_capacity;
        }
        items[count++] = d;
    }

    fclose(fp);

    if (count == 0) {
        LOGE("ABR Replay", "empty decision trace: %s", path);
        free(items);
        return -1;
    }

    xplayer->abr_decision_trace.items = items;
    xplayer->abr_decision_trace.count = count;
    xplayer->abr_decision_trace.enabled = 1;
    LOGI("ABR Replay", "loaded %zu decisions from %s", count, path);
    return 0;
}

static size_t
xqc_player_metadata_source_count(const xqc_player_ctx_t *xplayer)
{
    if (!xplayer || xplayer->source_count == 0) return 1;
    return xplayer->source_count > VIDEO_SIZE ? VIDEO_SIZE
                                               : xplayer->source_count;
}

xqc_mpd_ctx_t *
xqc_player_mpd_for_video(const xqc_player_ctx_t *xplayer, int video_index)
{
    if (!xplayer || video_index < 0 || video_index >= VIDEO_SIZE) return NULL;
    if (video_index == 0 || xplayer->source_count == 0
        || (size_t)video_index >= xplayer->source_count) {
        return xplayer->mpd;
    }
    return xplayer->source_mpds[video_index];
}

const char *
xqc_player_source_url(const xqc_player_ctx_t *xplayer, int video_index)
{
    if (!xplayer || video_index < 0 || video_index >= VIDEO_SIZE) return NULL;
    if ((size_t)video_index < xplayer->source_count
        && xplayer->source_urls[video_index]
        && xplayer->source_urls[video_index][0]) {
        return xplayer->source_urls[video_index];
    }
    if (xplayer->source_count > 0 && xplayer->source_urls[0]
        && xplayer->source_urls[0][0]) {
        return xplayer->source_urls[0];
    }
    return xplayer->base_url;
}

const char *
xqc_player_source_base_url(const xqc_player_ctx_t *xplayer, int video_index)
{
    if (!xplayer || video_index < 0 || video_index >= VIDEO_SIZE) return NULL;
    if ((size_t)video_index < xplayer->source_count
        && xplayer->source_base_urls[video_index]
        && xplayer->source_base_urls[video_index][0]) {
        return xplayer->source_base_urls[video_index];
    }
    if (xplayer->source_count > 0 && xplayer->source_base_urls[0]
        && xplayer->source_base_urls[0][0]) {
        return xplayer->source_base_urls[0];
    }
    return xqc_player_source_url(xplayer, 0);
}

xqc_player_buffer_t *
xqc_player_mpd_buffer(xqc_player_ctx_t *xplayer, int video_index)
{
    if (!xplayer || video_index < 0 || video_index >= VIDEO_SIZE) return NULL;
    return video_index == 0 || xplayer->source_count == 0
           || (size_t)video_index >= xplayer->source_count
        ? &xplayer->init_buffer
        : &xplayer->source_mpd_buffers[video_index];
}

void
xqc_player_destroy(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    xqc_player_request_stop(xplayer);
    (void)xqc_player_join_consumer(xplayer);

    xqc_player_stop_retry_thread(xplayer);

    xqc_gamora_native_worker_stop(xplayer);

    xqc_allocation_async_stop(&xplayer->alloc_async);
    xqc_allocation_async_destroy(&xplayer->alloc_async);

    for (int i = 0; i < VIDEO_SIZE; ++i) {
        if (xplayer->videos[i]) {
            xqc_video_free(xplayer->videos[i]);
            xplayer->videos[i] = NULL;
        }
    }

    xqc_player_buffer_destroy(&xplayer->init_buffer);
    if (xplayer->mpd) {
        free_mpd(xplayer->mpd);
        xplayer->mpd = NULL;
    }
    for (int i = 1; i < VIDEO_SIZE; ++i) {
        xqc_player_buffer_destroy(&xplayer->source_mpd_buffers[i]);
        if (xplayer->source_mpds[i]) {
            free_mpd(xplayer->source_mpds[i]);
            xplayer->source_mpds[i] = NULL;
        }
    }

    if (xplayer->abr) {
        free(xplayer->abr);
        xplayer->abr = NULL;
    }

    if (xplayer->abr_decision_trace.items) {
        free(xplayer->abr_decision_trace.items);
        xplayer->abr_decision_trace.items = NULL;
    }

    if (xplayer->gamora_policy) {
        xqc_gamora_policy_destroy(xplayer->gamora_policy);
        xplayer->gamora_policy = NULL;
    }

    if (xplayer->downloader) {
        xqc_downloader_destroy(xplayer->downloader);
        xplayer->downloader = NULL;
    }

    xqc_request_queue_destroy(&xplayer->request_queue);
    free(xplayer);
}

static int
xqc_player_parse_representation_index(xqc_mpd_representation_t *rep,
                                      int parse_video_init)
{
    if (rep == NULL) {
        LOGE("Meta", "rep is NULL");
        return -1;
    }

    size_t init_s, init_e, index_s, index_e;
    if (sscanf(rep->init_chunk,  "%zu-%zu", &init_s,  &init_e) != 2 ||
        sscanf(rep->index_chunk, "%zu-%zu", &index_s, &index_e) != 2
        || init_e < init_s || index_e < index_s || index_s != init_e + 1)
    {
        LOGE("Meta", "DASH bad/non-adjacent MPD chunk format");
        return -1;
    }

    size_t init_size  = init_e  - init_s  + 1;
    size_t index_size = index_e - index_s + 1;
    if (!rep->init_buffer.data || rep->init_buffer.cap <= init_size + index_size) {
        LOGE("Meta", "DASH init/index buffer is incomplete");
        return -1;
    }
    if (parse_video_init) {
        if (!xqc_box_parse_init(rep->init_buffer.data,
                                init_size,
                                &rep->mp4_box_roots,
                                &rep->mp4_box_root_count))
        {
            LOGE("XPlayer", "DASH video init parse fail!");
            return -1;
        }
    }

    if (xqc_parse_index_chunk(index_e,
                              rep->init_buffer.data + init_size,
                              index_size,
                              &rep->ranges) < 0)
    {
        LOGE("XPlayer", "DASH parse index error!\n");
        return -1;
    }

    size_t need_cnt = rep->ranges.count;
    if (need_cnt == 0 || need_cnt > INT_MAX) {
        LOGE("Meta", "invalid sidx chunk count: %zu", need_cnt);
        return -1;
    }
    rep->ranges.cur_req = 0;

    return 0;
}

int
xqc_player_parse_audio_meta(xqc_mpd_representation_t *rep)
{
    return xqc_player_parse_representation_index(rep, 0);
}

int
xqc_player_parse_meta(xqc_player_ctx_t *xplayer, int video_index,
                      xqc_mpd_representation_t *rep)
{
    if (xplayer == NULL) {
        LOGE("Meta", "xplayer is NULL");
        return -1;
    }
    if (xqc_player_parse_representation_index(rep, 1) < 0) return -1;

    size_t need_cnt = rep->ranges.count;

    if (video_index < 0 || video_index >= VIDEO_SIZE) {
        LOGE("Meta", "bad video index: %d", video_index);
        return -1;
    }
    xqc_video_ctx_t *video_ctx = xplayer->videos[video_index];
    if (!video_ctx) {
        LOGE("Meta", "xplayer->videos[0] is NULL");
        return -1;
    }

    if (video_ctx->chunk_count > 0
        && video_ctx->chunk_count != (int)need_cnt) {
        LOGE("Meta",
             "representations in video %d have different chunk counts: "
             "%zu/%d", video_index, need_cnt, video_ctx->chunk_count);
        return -1;
    }
    video_ctx->chunk_count = (int)need_cnt;

    if (video_ctx->chunks == NULL) {
        video_ctx->chunks = (xqc_chunk_t **)calloc(need_cnt,
                                                   sizeof(xqc_chunk_t *));
        if (video_ctx->chunks == NULL) {
            LOGE("Calloc", "Error: alloc video0 chunks failed");
            return -1;
        }
    }

    return 0;
}

void
xqc_init_videos(xqc_player_ctx_t *xplayer)
{
    if (xplayer == NULL || xplayer->videos[0] == NULL) {
        LOGE("Videos", "xplayer or videos[0] is NULL");
        return;
    }

    unsigned int sm_seed = xplayer->config.rand_seed;
    const char *smdp_model_path = xplayer->config.global_switch_models_path[0]
                                  ? xplayer->config.global_switch_models_path
                                  : NULL;
    size_t metadata_count = xqc_player_metadata_source_count(xplayer);
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        if (!xplayer->videos[i]) {
            LOGE("Videos", "videos[%d] is NULL", i);
            return;
        }
        if (i > 0 && (size_t)i >= metadata_count) {
            xqc_video_clone(xplayer->videos[0], xplayer->videos[i]);
        }
        xqc_video_ctx_t *video = xplayer->videos[i];
        video->trans_index = 0;
        video->last_rep_index = -1;
        if (video->chunk_count > 0 && !video->bitrates) {
            video->bitrates = (int *)calloc((size_t)video->chunk_count,
                                            sizeof(*video->bitrates));
            if (!video->bitrates) {
                LOGE("Videos", "alloc video%d bitrates failed", i);
                return;
            }
        }
        video->switch_model = xqc_switch_model_create(
            xplayer->config.switch_models_path,
            sm_seed,
            xplayer->config.uniform_sample,
            NULL
        );
        if (smdp_model_path) {
            video->smdp_switch_model =
                xqc_switch_model_create(
                    xplayer->config.switch_models_path,
                    sm_seed,
                    xplayer->config.uniform_sample,
                    smdp_model_path
                );
        }
        sm_seed *= 2;
    }
}

static xqc_downloader_t *
xqc_player_downloader_create(xqc_player_ctx_t *xplayer,
                             xqc_player_client_args_t *args)
{
    xqc_downloader_callbacks_t cb = {
        .on_response_header   = xqc_player_on_response_header,
        .on_response_body     = xqc_player_on_response_body,
        .on_response_complete = xqc_player_on_response_complete,
        .qoe_update           = xqc_player_qoe_update,
    };

    xqc_downloader_t *downloader = xqc_downloader_create(args, &cb, xplayer);
    if (!downloader) {
        LOGE("Main", "xqc_downloader_create failed");
        return NULL;
    }

    return downloader;
}

xqc_player_ctx_t *
xqc_player_create(xqc_player_client_args_t *args)
{
    if (args == NULL) {
        LOGE("Main", "args is NULL");
        return NULL;
    }

    xqc_player_ctx_t *xplayer =
        (xqc_player_ctx_t *)calloc(1, sizeof(xqc_player_ctx_t));
    if (!xplayer) {
        LOGE("Main", "alloc xplayer failed");
        return NULL;
    }

    xplayer->duration = XPLAYER_DURATION;
    xplayer->config   = args->video_cfg;
    xplayer->base_url = args->net_cfg.base_url;
    xplayer->source_count = args->source_count > VIDEO_SIZE
        ? VIDEO_SIZE : args->source_count;
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xplayer->source_urls[i] = args->source_urls[i];
        xplayer->source_base_urls[i] = args->source_base_urls[i];
        xplayer->source_headers[i] = args->source_headers[i];
        xplayer->source_header_counts[i] = args->source_header_counts[i];
        xplayer->audio_rep_indices[i] = -1;
    }
    if (!xplayer->config.preload_select) {
        xplayer->config.preload_select = xqc_preload_select_dashlet;
    }
    if (!xplayer->config.abr_select) {
        if (xplayer->config.preload_select == xqc_preload_select_deload) {
            xplayer->config.abr_select = xqc_abr_select_deload;
        } else if (xplayer->config.preload_select == xqc_preload_select_amphi) {
            xplayer->config.abr_select = xqc_abr_select_amphi;
        } else if (xplayer->config.preload_select == xqc_preload_select_oracle) {
            xplayer->config.abr_select = xqc_abr_select_oracle_mpc;
        } else if (xplayer->config.preload_select == xqc_preload_select_gamora) {
            xplayer->config.abr_select = xqc_abr_select_gamora;
        } else {
            xplayer->config.abr_select = xqc_abr_select_mpc;
        }
    }
    xplayer->inflight_chunks = 0;
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xplayer->amphi_abr_pos_recv_size[i] = 0;
        xplayer->amphi_abr_video_bw_mbps[i] = 0.0;
        xplayer->amphi_abr_video_bw_valid[i] = 0;
        xplayer->amphi_abr_pos_ratio_avg[i] = 0.0;
        xplayer->amphi_abr_pos_ratio_valid[i] = 0;
        atomic_store_explicit(&xplayer->video_cancelled_for_bw[i], 0,
                              memory_order_relaxed);
    }
    memset(xplayer->amphi_abr_pos_ratio_hist, 0,
           sizeof(xplayer->amphi_abr_pos_ratio_hist));
    xplayer->amphi_abr_pos_ratio_len = 0;
    xplayer->amphi_abr_video_last_ts = 0;
    atomic_store_explicit(&xplayer->next_request_seq, 0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->active_request_epoch, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&xplayer->first_chunk_completed, 0, memory_order_relaxed);
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        atomic_store_explicit(&xplayer->visit_epochs[i], 1,
                              memory_order_relaxed);
    }
    atomic_store_explicit(&xplayer->last_allocation_update_key,
                          UINT64_MAX, memory_order_relaxed);
    atomic_store_explicit(&xplayer->last_allocation_buffer_msec,
                          UINT64_MAX, memory_order_relaxed);
    atomic_store_explicit(&xplayer->qoe_allocation_version,
                          0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->avg_response_header_rtt_usec,
                          0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->retry_thread_started, 0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->retry_thread_stop, 0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->idle_start_ts, 0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->idle_time_usec, 0, memory_order_relaxed);
    atomic_store_explicit(&xplayer->consumer_thread_started, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&xplayer->stop_requested, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&xplayer->playback_completed, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&xplayer->telemetry_last_playback_us, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&xplayer->telemetry_last_playback_key, UINT64_MAX,
                          memory_order_relaxed);
    xplayer->task_finish_total_sec = 0.0;
    xplayer->task_finish_count = 0;
    xqc_request_queue_init(&xplayer->request_queue, MAX_QUEUE_SIZE);
    xqc_allocation_async_init(&xplayer->alloc_async, xplayer,
                              xplayer->video_bw_allocation);
    xqc_allocation_async_set_done_callback(
        &xplayer->alloc_async,
        xqc_player_on_allocation_updated,
        NULL);
    if (xqc_player_load_abr_decision_trace(
            xplayer, xplayer->config.abr_decision_trace_path) < 0)
    {
        xqc_player_destroy(xplayer);
        return NULL;
    }

    if (xplayer->config.preload_select == xqc_preload_select_gamora
        && xplayer->config.gamora_model_path[0] != '\0') {
        char error[192];
        xplayer->gamora_policy = xqc_gamora_policy_load(
            xplayer->config.gamora_model_path, error, sizeof(error));
        if (!xplayer->gamora_policy) {
            LOGE("Gamora", "native policy load failed: %s", error);
            xqc_player_destroy(xplayer);
            return NULL;
        }
        LOGI("Gamora", "native policy loaded checkpoint_sha256=%s format=%s",
             xqc_gamora_policy_checkpoint_sha256(xplayer->gamora_policy),
             xqc_gamora_policy_export_sha256_hint(xplayer->gamora_policy));
    }

    xplayer->abr = (xqc_abr_ctx_t *)calloc(1, sizeof(xqc_abr_ctx_t));
    if (!xplayer->abr) {
        LOGE("Main", "alloc abr failed");
        xqc_player_destroy(xplayer);
        return NULL;
    }
    xqc_abr_bw_estimator_init(&xplayer->abr->bw_estimator);

    xplayer->downloader = xqc_player_downloader_create(xplayer, args);
    if (!xplayer->downloader) {
        LOGE("Main", "XPlayer create downloader failed");
        xqc_player_destroy(xplayer);
        return NULL;
    }

    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xqc_video_ctx_t *video_ctx =
            (xqc_video_ctx_t *)calloc(1, sizeof(xqc_video_ctx_t));
        if (!video_ctx) {
            LOGE("Main", "alloc video_ctx[%d] failed", i);
            xqc_player_destroy(xplayer);
            return NULL;
        }

        video_ctx->player         = xplayer;
        video_ctx->consumed_index = -1;
        xplayer->videos[i]        = video_ctx;
    }

    if (xplayer->gamora_policy
        && xqc_gamora_native_worker_start(xplayer) < 0) {
        LOGE("Gamora", "native policy worker start failed");
        xqc_player_destroy(xplayer);
        return NULL;
    }

    return xplayer;
}

int
xqc_player_mpd_init(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) {
        LOGE("MPD", "xplayer is NULL");
        return -1;
    }
    size_t source_count = xqc_player_metadata_source_count(xplayer);
    for (size_t i = 0; i < source_count; ++i) {
        xqc_player_buffer_t *buffer =
            xqc_player_mpd_buffer(xplayer, (int)i);
        if (!buffer
            || xqc_player_buffer_init(buffer,
                                      MAX_BUF_SIZE * sizeof(uint8_t)) < 0) {
            LOGE("MPD", "buffer init failed for source %zu", i);
            return -1;
        }

        xqc_downloader_header_t *headers = NULL;
        size_t header_count = 0;
        if (xqc_player_build_request_headers(xplayer, (int)i, NULL, 0,
                                             &headers, &header_count) < 0) {
            return -1;
        }
        xqc_downloader_request_t request;
        memset(&request, 0, sizeof(request));
        request.method = "GET";
        request.url = xqc_player_source_url(xplayer, (int)i);
        request.headers = headers;
        request.headers_count = header_count;
        request.request_type = MPD_FILE;
        request.video_index = (int)i;
        request.chunk_index = -1;
        request.rep_index = -1;
        xqc_player_transfer_begin_request(xplayer, &request);
        if (xqc_downloader_send(xplayer->downloader, &request, NULL) < 0) {
            LOGE("MPD", "send failed for source %zu", i);
            xqc_player_transfer_abort_request(xplayer, &request, -1);
            free(headers);
            return -1;
        }
        free(headers);
    }
    if (xqc_downloader_run(xplayer->downloader) < 0) return -1;
    for (size_t i = 0; i < source_count; ++i) {
        if (!xqc_player_mpd_for_video(xplayer, (int)i)) return -1;
    }
    return 0;
}

static int
xqc_player_send_representation_init(xqc_player_ctx_t *xplayer,
                                    int video_index,
                                    int rep_index,
                                    xqc_mpd_representation_t *rep,
                                    xqc_request_type_t request_type)
{
    if (!xplayer || !rep
        || (request_type != VIDEO_INIT && request_type != AUDIO_INIT)) {
        return -1;
    }
    if (xqc_player_buffer_init(&rep->init_buffer,
                               MAX_BUF_SIZE * sizeof(uint8_t)) < 0) {
        return -1;
    }

    size_t init_s, init_e, index_s, index_e;
    if (sscanf(rep->init_chunk, "%zu-%zu", &init_s, &init_e) != 2
        || sscanf(rep->index_chunk, "%zu-%zu", &index_s, &index_e) != 2
        || init_e < init_s || index_e < index_s || index_s != init_e + 1) {
        LOGE("Meta", "bad SegmentBase range for source=%d rep=%d track=%s",
             video_index, rep_index,
             request_type == AUDIO_INIT ? "audio" : "video");
        return -1;
    }
    char url_buf[URL_LEN] = {0};
    char range_buf[URL_LEN] = {0};
    const char *source_url = xqc_player_source_base_url(xplayer, video_index);
    if (!source_url || !source_url[0]) return -1;
    strncpy(url_buf, source_url, URL_LEN - 1);
    if (xqc_replace_path(url_buf, URL_LEN, rep->base_url) != 0) return -1;
    int range_len = snprintf(range_buf, sizeof(range_buf), "bytes=%zu-%zu",
                             init_s, index_e);
    if (range_len <= 0 || (size_t)range_len >= sizeof(range_buf)) return -1;

    xqc_downloader_header_t builtin = { "range", range_buf };
    xqc_downloader_header_t *headers = NULL;
    size_t header_count = 0;
    if (xqc_player_build_request_headers(
            xplayer, video_index, &builtin, 1,
            &headers, &header_count) < 0) return -1;

    xqc_downloader_request_t request;
    memset(&request, 0, sizeof(request));
    request.method = "GET";
    request.url = url_buf;
    request.headers = headers;
    request.headers_count = header_count;
    request.request_type = request_type;
    request.video_index = video_index;
    request.chunk_index = -1;
    request.rep_index = rep_index;
    xqc_player_transfer_begin_request(xplayer, &request);
    if (xqc_downloader_send(xplayer->downloader, &request, NULL) < 0) {
        xqc_player_transfer_abort_request(xplayer, &request, -1);
        free(headers);
        return -1;
    }
    free(headers);
    return 0;
}

int
xqc_player_video_init(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->mpd) {
        LOGE("Video Init", "xplayer or mpd is NULL");
        return -1;
    }

    size_t source_count = xqc_player_metadata_source_count(xplayer);
    xplayer->metadata_init_expected = 0;
    xplayer->metadata_init_completed = 0;
    xqc_abr_init_action_ladder(xplayer->abr);

    for (size_t video_index = 0; video_index < source_count; ++video_index) {
        xqc_video_ctx_t *video = xplayer->videos[video_index];
        xqc_mpd_adaptation_set_t *adaptation_set =
            xqc_mpd_video_adaptation_set(
                xqc_player_mpd_for_video(xplayer, (int)video_index));
        if (!video || !adaptation_set
            || adaptation_set->representation_count <= 0) {
            LOGE("Video Init", "missing video metadata for source %zu",
                 video_index);
            return -1;
        }
        if (adaptation_set->representation_count
            > XPLAYER_MAX_VIDEO_REPRESENTATIONS) {
            LOGE("Video Init", "too many representations for source %zu: %d",
                 video_index, adaptation_set->representation_count);
            return -1;
        }
        video->rep_count = adaptation_set->representation_count;
        memset(video->rep_bitrates_kbps, 0,
               sizeof(video->rep_bitrates_kbps));
        xplayer->metadata_init_expected += video->rep_count;

        for (int rep_index = 0; rep_index < video->rep_count; ++rep_index) {
            xqc_mpd_representation_t *rep =
                &adaptation_set->representations[rep_index];
            double bitrate_kbps = (double)rep->bandwidth / 1000.0;
            if (!(bitrate_kbps > 0.0)
                || (rep_index > 0
                    && bitrate_kbps
                       <= video->rep_bitrates_kbps[rep_index - 1])) {
                LOGE("Video Init",
                     "non-ascending local ladder: source=%zu rep=%d "
                     "bandwidth=%ld",
                     video_index, rep_index, rep->bandwidth);
                return -1;
            }
            video->rep_bitrates_kbps[rep_index] = bitrate_kbps;
            if (xqc_player_send_representation_init(
                    xplayer, (int)video_index, rep_index, rep,
                    VIDEO_INIT) < 0) return -1;
        }

        xqc_mpd_adaptation_set_t *audio_set =
            xqc_mpd_audio_adaptation_set(
                xqc_player_mpd_for_video(xplayer, (int)video_index));
        if (audio_set && audio_set->representation_count > 0) {
            /* Audio ABR is deliberately unsupported: choose the first MPD
             * representation once and keep it fixed for the whole source. */
            int audio_rep_index = 0;
            xplayer->audio_rep_indices[video_index] = audio_rep_index;
            xplayer->metadata_init_expected++;
            if (xqc_player_send_representation_init(
                    xplayer, (int)video_index, audio_rep_index,
                    &audio_set->representations[audio_rep_index],
                    AUDIO_INIT) < 0) return -1;
            LOGI("Audio", "fixed representation source=%zu rep=%d id=%s",
                 video_index, audio_rep_index,
                 audio_set->representations[audio_rep_index].id);
        }
    }
    if (xqc_downloader_run(xplayer->downloader) < 0
        || xplayer->metadata_init_completed
           != xplayer->metadata_init_expected) return -1;
    int reference_chunks = xplayer->videos[0]->chunk_count;
    for (size_t i = 1; i < source_count; ++i) {
        if (xplayer->videos[i]->chunk_count != reference_chunks) {
            LOGE("Video Init",
                 "incompatible SegmentBase chunk count: source=%zu count=%d "
                 "expected=%d", i, xplayer->videos[i]->chunk_count,
                 reference_chunks);
            return -1;
        }
    }
    for (size_t i = 0; i < source_count; ++i) {
        int audio_rep_index = xplayer->audio_rep_indices[i];
        if (audio_rep_index < 0) continue;
        xqc_mpd_ctx_t *mpd = xqc_player_mpd_for_video(xplayer, (int)i);
        xqc_mpd_adaptation_set_t *video_set =
            xqc_mpd_video_adaptation_set(mpd);
        xqc_mpd_adaptation_set_t *audio_set =
            xqc_mpd_audio_adaptation_set(mpd);
        if (!video_set || video_set->representation_count <= 0 || !audio_set
            || audio_rep_index >= audio_set->representation_count) {
            LOGE("Audio", "metadata disappeared for source=%zu", i);
            return -1;
        }
        const xqc_video_range_t *video_ranges =
            &video_set->representations[0].ranges;
        const xqc_video_range_t *audio_ranges =
            &audio_set->representations[audio_rep_index].ranges;
        for (int chunk = 0; chunk < xplayer->videos[i]->chunk_count; ++chunk) {
            size_t first_audio = 0, last_audio = 0;
            if (xqc_media_range_overlap_span(
                    video_ranges, (size_t)chunk, audio_ranges,
                    &first_audio, &last_audio) != 1) {
                LOGE("Audio",
                     "track does not cover video timeline: source=%zu chunk=%d",
                     i, chunk);
                return -1;
            }
        }
        LOGI("Audio",
             "timeline validated source=%zu video_chunks=%d audio_refs=%zu",
             i, xplayer->videos[i]->chunk_count, audio_ranges->count);
    }
    if (xplayer->gamora_policy) {
        char error[192];
        if (xqc_gamora_policy_validate_rates(
                xplayer->gamora_policy, xplayer->abr->bitrates,
                xplayer->abr->bitrate_nums, error, sizeof(error)) < 0) {
            LOGE("Gamora", "native policy ladder rejected: %s", error);
            return -1;
        }
        LOGI("Gamora", "six-action policy ladder validated actions=%d",
             xplayer->abr->bitrate_nums);
    }
    return 0;
}
