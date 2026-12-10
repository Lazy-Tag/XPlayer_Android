#include "xplayer_request.h"

#include "xplayer_ctx.h"
#include "xplayer_idle_checker.h"
#include "xplayer_init.h"
#include "xplayer_log.h"
#include "xplayer_util.h"
#include "xqc_abr_common.h"
#include "xqc_abr_throughput.h"
#include "xqc_abr_util.h"
#include "xqc_mp4_index.h"
#include "xqc_mp4_frag.h"
#include "xqc_mpd.h"
#include "xqc_smdp_allocation_worker.h"
#include "xqc_smdp_state.h"
#include "xqc_preload.h"
#include "xqc_video_ctx.h"

#include <math.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define XQC_PLAYER_TRANSFER_DISABLED ((void *)(uintptr_t)1)

static void xqc_player_refresh_qoe_state(xqc_player_ctx_t *xplayer);
static size_t
xqc_player_estimate_smdp_bandwidth_bps(xqc_player_ctx_t *xplayer);

static void
xqc_player_refresh_qoe_state_task(void *user_data)
{
    xqc_player_refresh_qoe_state((xqc_player_ctx_t *)user_data);
}
static xplayer_return_code_t xqc_player_chunk_send(xqc_player_ctx_t *xplayer);
static int xqc_player_send_stream_limit(xqc_player_ctx_t *xplayer);
static void xqc_player_rollback_failed_chunk_send(xqc_video_ctx_t *video,
                                                  int chunk_index);

static void
xqc_player_notify_scheduler_state(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->transfer_observer.scheduler_state) return;
    xqc_player_queue_telemetry_t queue[MAX_QUEUE_SIZE];
    size_t queue_size = xplayer->request_queue.size;
    if (!xplayer->request_queue.data || xplayer->request_queue.capacity == 0) {
        queue_size = 0;
    }
    if (queue_size > MAX_QUEUE_SIZE) queue_size = MAX_QUEUE_SIZE;
    for (size_t i = 0; i < queue_size; ++i) {
        size_t index = (xplayer->request_queue.head + i)
                       % xplayer->request_queue.capacity;
        const xqc_request_state_t *request =
            &xplayer->request_queue.data[index];
        queue[i].video_index = request->video_index;
        queue[i].chunk_index = request->chunk_index;
        queue[i].representation_index = request->rep_index;
    }
    xplayer->transfer_observer.scheduler_state(
        xplayer->transfer_observer.opaque, xplayer->inflight_chunks,
        queue_size > 0 ? queue : NULL, queue_size);
}

static int
xqc_player_cache_state(xqc_chunk_state_t state)
{
    switch (state) {
    case XQC_CHUNK_INFLIGHT:
    case XQC_CHUNK_INIT_FINISH: return XQC_PLAYER_CACHE_INFLIGHT;
    case XQC_CHUNK_DOWNLOADED: return XQC_PLAYER_CACHE_DONE;
    case XQC_CHUNK_PENDING:
    default: return XQC_PLAYER_CACHE_EMPTY;
    }
}

static int
xqc_player_uses_amphi(const xqc_player_ctx_t *xplayer)
{
    return xplayer
           && xplayer->config.preload_select == xqc_preload_select_amphi;
}

static void
xqc_player_reset_amphi_abr_position_ratios(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    memset(xplayer->amphi_abr_pos_ratio_hist, 0,
           sizeof(xplayer->amphi_abr_pos_ratio_hist));
    xplayer->amphi_abr_pos_ratio_len = 0;
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xplayer->amphi_abr_pos_recv_size[i] = 0;
        xplayer->amphi_abr_video_bw_mbps[i] = 0.0;
        xplayer->amphi_abr_video_bw_valid[i] = 0;
        xplayer->amphi_abr_pos_ratio_avg[i] = 0.0;
        xplayer->amphi_abr_pos_ratio_valid[i] = 0;
    }
}

static void
xqc_player_discard_amphi_abr_position_sample(xqc_player_ctx_t *xplayer,
                                             xqc_usec_t now)
{
    if (!xplayer) return;

    memset(xplayer->amphi_abr_pos_recv_size, 0,
           sizeof(xplayer->amphi_abr_pos_recv_size));
    xplayer->amphi_abr_video_last_ts = now;
}

static void
xqc_player_push_amphi_abr_position_ratios(xqc_player_ctx_t *xplayer,
                                          const double ratios[VIDEO_SIZE])
{
    if (!xplayer || !ratios) return;

    int idx = xplayer->amphi_abr_pos_ratio_len;
    if (idx < XQC_ABR_TP_WIN_LEN) {
        xplayer->amphi_abr_pos_ratio_len++;
    } else {
        memmove(xplayer->amphi_abr_pos_ratio_hist,
                xplayer->amphi_abr_pos_ratio_hist + 1,
                sizeof(xplayer->amphi_abr_pos_ratio_hist[0])
                * (size_t)(XQC_ABR_TP_WIN_LEN - 1));
        idx = XQC_ABR_TP_WIN_LEN - 1;
    }

    memcpy(xplayer->amphi_abr_pos_ratio_hist[idx], ratios,
           sizeof(xplayer->amphi_abr_pos_ratio_hist[idx]));

    int n = xplayer->amphi_abr_pos_ratio_len;
    for (int pos = 0; pos < VIDEO_SIZE; ++pos) {
        double sum = 0.0;
        for (int w = 0; w < n; ++w) {
            double ratio = xplayer->amphi_abr_pos_ratio_hist[w][pos];
            if (isfinite(ratio) && ratio > 0.0) sum += ratio;
        }

        double avg = n > 0 ? sum / (double)n : 0.0;
        if (!isfinite(avg) || avg < 0.0) avg = 0.0;
        if (avg > 1.0) avg = 1.0;
        xplayer->amphi_abr_pos_ratio_avg[pos] = avg;
        xplayer->amphi_abr_pos_ratio_valid[pos] = avg > 1e-9;
    }
}

static void
xqc_player_publish_amphi_abr_video_bandwidth(xqc_player_ctx_t *xplayer,
                                             int curr,
                                             double total_bw_mbps)
{
    if (!xplayer) return;
    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;
    if (curr < 0) curr = 0;
    if (curr >= VIDEO_SIZE) curr = VIDEO_SIZE - 1;

    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xplayer->amphi_abr_video_bw_mbps[i] = 0.0;
        xplayer->amphi_abr_video_bw_valid[i] = 0;
    }

    char line[1024];
    int off = 0;
    line[0] = '\0';

    for (int pos = 0; pos < VIDEO_SIZE && off < (int)sizeof(line) - 1; ++pos) {
        int video_index = curr + pos;
        if (video_index >= VIDEO_SIZE) break;
        if (!xplayer->amphi_abr_pos_ratio_valid[pos]) continue;

        double ratio = xplayer->amphi_abr_pos_ratio_avg[pos];
        double bw_mbps = total_bw_mbps * ratio;
        if (!isfinite(bw_mbps) || bw_mbps < 0.0) bw_mbps = 0.0;
        xplayer->amphi_abr_video_bw_mbps[video_index] = bw_mbps;
        xplayer->amphi_abr_video_bw_valid[video_index] = bw_mbps > 0.0;

        const char *sep = off == 0 ? "" : " | ";
        int n = snprintf(line + off, sizeof(line) - (size_t)off,
                         "%sP[%d]=%.2fMbps(V[%d])",
                         sep, pos, bw_mbps, video_index);
        if (n < 0) break;
        off += n;
        if (off >= (int)sizeof(line)) {
            off = (int)sizeof(line) - 1;
            line[off] = '\0';
            break;
        }
    }

    if (off > 0) {
        LOGI("ABR Update", "PerPosBW %s", line);
    }
}

static void
xqc_player_update_amphi_abr_video_bandwidth(xqc_player_ctx_t *xplayer,
                                            xqc_usec_t now,
                                            double total_bw_mbps)
{
    if (!xplayer) return;
    xqc_usec_t last_ts = xplayer->amphi_abr_video_last_ts;
    if (last_ts == 0) {
        xplayer->amphi_abr_video_last_ts = now;
        return;
    }

    double active_sec =
        now >= last_ts ? (double)(now - last_ts) / 1e6 : 0.0;
    if (!(active_sec > 1e-9)) return;

    double samples[VIDEO_SIZE] = {0.0};
    int touched[VIDEO_SIZE] = {0};
    double sum_samples = 0.0;
    int curr = atomic_load_explicit(&xplayer->curr_index,
                                    memory_order_acquire);

    for (int pos = 0; pos < VIDEO_SIZE; ++pos) {
        size_t recv = xplayer->amphi_abr_pos_recv_size[pos];
        if (recv > 0) {
            double sample_mbps = (double)recv * 8.0 / active_sec / 1e6;
            if (sample_mbps > 0.0) {
                if (sample_mbps < MIN_BW_Mbps) {
                    sample_mbps = MIN_BW_Mbps;
                }
                samples[pos] = sample_mbps;
                touched[pos] = 1;
                sum_samples += sample_mbps;
            }
        }
        xplayer->amphi_abr_pos_recv_size[pos] = 0;
    }
    xplayer->amphi_abr_video_last_ts = now;

    if (!(total_bw_mbps > MIN_BW_Mbps)) total_bw_mbps = MIN_BW_Mbps;
    if (!(sum_samples > 1e-9)) return;

    double pos_ratios[VIDEO_SIZE] = {0.0};
    for (int pos = 0; pos < VIDEO_SIZE; ++pos) {
        if (!touched[pos]) continue;
        pos_ratios[pos] += samples[pos] / sum_samples;
    }

    xqc_player_push_amphi_abr_position_ratios(xplayer, pos_ratios);
    xqc_player_publish_amphi_abr_video_bandwidth(
        xplayer, curr, total_bw_mbps);
}

static void
xqc_player_update_amphi_abr_window(xqc_player_ctx_t *xplayer,
                                   double elapsed_sec)
{
    if (!xplayer || !xplayer->abr) return;
    if (!(elapsed_sec > 1e-9)) return;

    if (!isfinite(elapsed_sec)) return;

    xqc_abr_ctx_t *abr = xplayer->abr;
    int n = abr->chunk_finish_samples;
    if (n < 0) n = 0;

    if (n == 0 || !(abr->avg_chunk_request_sec > 0.0)) {
        abr->avg_chunk_request_sec = elapsed_sec;
    } else {
        abr->avg_chunk_request_sec +=
            (elapsed_sec - abr->avg_chunk_request_sec)
            / (double)(n + 1);
    }
    abr->chunk_finish_samples = n + 1;
}

static double
xqc_player_refresh_abr_bandwidth_sample(xqc_player_ctx_t *xplayer,
                                        int update_video_bw)
{
    if (!xplayer || !xplayer->abr) return 0.0;

    xqc_abr_ctx_t *abr = xplayer->abr;
    xqc_abr_bandwidth_estimator_t *bw = &abr->bw_estimator;
    if (xqc_abr_bw_sample_recv_size(bw) == 0) return 0.0;

    xqc_usec_t now = xplayer_now_usec();
    xqc_usec_t elapsed_usec = 0;
    double last_tp = xqc_abr_bw_sample_mbps(bw, now, &elapsed_usec);

    if (xqc_player_uses_amphi(xplayer)) {
        if (elapsed_usec < XQC_AMPHI_ABR_MIN_UPDATE_USEC)
        {
            LOGI("ABR Update",
                 "Amphi skip bandwidth update: interval_usec=%" PRIu64
                 " min_update_usec=%d",
                 (uint64_t)elapsed_usec,
                 XQC_AMPHI_ABR_MIN_UPDATE_USEC);
            return 0.0;
        }
    }

    if (!(last_tp > 0.0)) return 0.0;

    double sample_weight = 1.0;
#if XQC_AMPHI_ABR_WEIGHTED_BW_SAMPLE
    sample_weight = (double)elapsed_usec / 1e6;
#endif
    double bw_est = xqc_abr_update_weighted(xplayer, last_tp, sample_weight);
    if (!(bw_est > 0.0)) {
        if (xqc_player_uses_amphi(xplayer)) {
            xqc_player_discard_amphi_abr_position_sample(xplayer, now);
        }
        xqc_abr_bw_sample_reset(bw, now);
        return 0.0;
    }

    if (xqc_player_uses_amphi(xplayer)) {
        double total_bw_mbps =
            xqc_abr_bw_latest_raw_estimate(&abr->bw_estimator, MIN_BW_Mbps);
        if (update_video_bw) {
            xqc_player_update_amphi_abr_video_bandwidth(
                xplayer, now, total_bw_mbps);
        }
    }
    atomic_store_explicit(
        &xplayer->total_bandwidth,
        xqc_player_estimate_smdp_bandwidth_bps(xplayer),
        memory_order_release);
    xqc_abr_bw_sample_reset(bw, now);

    return last_tp;
}

double
xqc_player_refresh_abr_bandwidth(xqc_player_ctx_t *xplayer)
{
    return xqc_player_refresh_abr_bandwidth_sample(xplayer, 1);
}

static size_t
xqc_player_estimate_smdp_bandwidth_bps(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->abr) return 0;

    xqc_abr_ctx_t *abr = xplayer->abr;
#if XQC_SMDP_USE_MEASURED_BW
    double bw_mbps = xqc_abr_bw_latest(
        &abr->bw_estimator,
        MIN_BW_Mbps);
#else
    double bw_mbps = xqc_abr_bw_estimate(
        &abr->bw_estimator,
        MIN_BW_Mbps,
        0,
        NULL, NULL);
#endif
    if (!(bw_mbps > 0.0)) return 0;

    return (size_t)(bw_mbps * 1000000.0 + 0.5);
}

void
xqc_player_on_allocation_updated(xqc_player_ctx_t *xplayer, void *user_data)
{
    (void)user_data;

    if (!xplayer) {
        return;
    }

    uint64_t allocation_version = atomic_fetch_add_explicit(
        &xplayer->qoe_allocation_version, 1, memory_order_acq_rel) + 1;
    if (xplayer->transfer_observer.bandwidth_allocation) {
        xplayer->transfer_observer.bandwidth_allocation(
            xplayer->transfer_observer.opaque, allocation_version,
            xplayer->video_bw_allocation, VIDEO_SIZE);
    }
    (void)xqc_downloader_post(xplayer->downloader,
                              xqc_player_refresh_qoe_state_task, xplayer);
}

static void
xqc_player_assign_qoe_allocation_version(xqc_player_ctx_t *xplayer,
                                         xqc_conn_qoe_state_t *qoe_state)
{
    if (!xplayer || !qoe_state) {
        return;
    }

    qoe_state->allocation_version =
        atomic_load_explicit(&xplayer->qoe_allocation_version,
                             memory_order_acquire);
}

void
xqc_player_on_response_header(xqc_downloader_t *dl,
                              const xqc_downloader_request_t *req,
                              const xqc_downloader_resp_headers_t *headers,
                              void *user_ctx)
{
    (void)dl;
    (void)headers;

    if (!req || !user_ctx || req->response_header_rtt_usec == 0) {
        return;
    }

    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)user_ctx;
    uint64_t sample = req->response_header_rtt_usec;
    uint64_t old_avg =
        atomic_load_explicit(&xplayer->avg_response_header_rtt_usec,
                             memory_order_relaxed);
    uint64_t new_avg = old_avg == 0 ? sample : (old_avg * 7 + sample) / 8;

    atomic_store_explicit(&xplayer->avg_response_header_rtt_usec,
                          new_avg, memory_order_relaxed);
}

static xqc_video_ctx_t *
xqc_player_video_for_request(xqc_player_ctx_t *xplayer, int video_index)
{
    if (!xplayer || video_index < 0 || video_index >= VIDEO_SIZE) {
        return NULL;
    }

    return xplayer->videos[video_index];
}

static xqc_chunk_t *
xqc_player_chunk_for_request(xqc_video_ctx_t *video, int chunk_index)
{
    if (!video || !video->chunks) return NULL;
    if (chunk_index < 0 || chunk_index >= video->chunk_count) return NULL;

    return video->chunks[chunk_index];
}

static xqc_chunk_t *
xqc_player_video_first_inflight_chunk(const xqc_video_ctx_t *video,
                                      int *chunk_index)
{
    if (chunk_index) *chunk_index = -1;
    if (!video || !video->chunks) return NULL;

    xqc_chunk_t *best = NULL;
    uint64_t best_seq = UINT64_MAX;
    int best_index = -1;
    for (int i = 0; i < video->chunk_count; ++i) {
        xqc_chunk_t *chunk = video->chunks[i];
        if (!chunk) continue;
        if (!xqc_chunk_state_is_inflight(
                atomic_load_explicit(&chunk->state, memory_order_acquire)))
        {
            continue;
        }
        if (!best || chunk->request_seq < best_seq) {
            best = chunk;
            best_seq = chunk->request_seq;
            best_index = i;
        }
    }

    if (chunk_index) *chunk_index = best_index;
    return best;
}

static int
xqc_player_video_has_any_inflight(const xqc_video_ctx_t *video)
{
    return xqc_player_video_first_inflight_chunk(video, NULL) != NULL;
}

static int
xqc_player_amphi_video_pipeline_ready(const xqc_player_ctx_t *xplayer,
                                      const xqc_video_ctx_t *video)
{
    if (!xqc_player_uses_amphi(xplayer)) return 0;
    if (!atomic_load_explicit(&xplayer->first_chunk_completed,
                              memory_order_acquire))
    {
        return 0;
    }

    xqc_chunk_t *chunk = xqc_player_video_first_inflight_chunk(video, NULL);
    if (!chunk) return 0;

    return atomic_load_explicit(&chunk->pipeline_triggered,
                                memory_order_acquire) == 1;
}

static int
xqc_player_current_amphi_pipeline_ready(xqc_player_ctx_t *xplayer)
{
    if (!xqc_player_uses_amphi(xplayer)) return 0;

    int curr = atomic_load_explicit(&xplayer->curr_index,
                                    memory_order_acquire);
    return curr >= 0 && curr < VIDEO_SIZE
           && xqc_player_amphi_video_pipeline_ready(
                  xplayer, xplayer->videos[curr]);
}

static void
xqc_player_amphi_mark_pipeline_consumed(const xqc_player_ctx_t *xplayer,
                                        const xqc_video_ctx_t *video)
{
    if (!xqc_player_uses_amphi(xplayer)) return;

    xqc_chunk_t *chunk = xqc_player_video_first_inflight_chunk(video, NULL);
    if (!chunk) return;

    int expected = 1;
    (void)atomic_compare_exchange_strong_explicit(
        &chunk->pipeline_triggered, &expected, 2,
        memory_order_acq_rel, memory_order_acquire);
}

static void
xqc_player_maybe_send_amphi_pipeline_request(xqc_player_ctx_t *xplayer,
                                             int video_index,
                                             int chunk_index,
                                             xqc_chunk_t *chunk)
{
    if (!xqc_player_uses_amphi(xplayer) || !chunk) return;
    if (!atomic_load_explicit(&xplayer->first_chunk_completed,
                              memory_order_acquire))
    {
        return;
    }
    if (!(chunk->request_size > 0)) return;
    if (video_index < 0 || chunk_index < 0) return;

    xqc_video_ctx_t *video = xplayer->videos[video_index];
    if (!video) return;

    double ratio = (double)chunk->recv_size / (double)chunk->request_size;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;

    double chunk_duration_s = xplayer->duration;
    if (!(chunk_duration_s > 0.0) || !isfinite(chunk_duration_s)) {
        chunk_duration_s = XPLAYER_DURATION;
    }
    double remaining_media_s = (1.0 - ratio) * chunk_duration_s;
    if (remaining_media_s
        > XQC_AMPHI_PIPELINE_TRIGGER_REMAINING_S + 1e-12)
    {
        return;
    }

    int first_c = -1;
    xqc_chunk_t *first_chunk =
        xqc_player_video_first_inflight_chunk(video, &first_c);
    if (first_chunk != chunk || first_c != chunk_index) {
        return;
    }

    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &chunk->pipeline_triggered, &expected, 1,
            memory_order_acq_rel, memory_order_acquire))
    {
        return;
    }

    LOGD("XPlayer", "Amphi pipeline trigger: Video=%d Chunk=%d %.1f%% "
         "remaining=%.3fs", video_index, chunk_index, ratio * 100.0,
         remaining_media_s);
    (void)xqc_player_send_pending_chunks(xplayer);
}

static void
xqc_player_count_response_bytes(xqc_player_ctx_t *xplayer,
                                const xqc_downloader_request_t *req,
                                xqc_video_ctx_t *video,
                                size_t len)
{
    if (req->request_type == AUDIO_INIT
        || req->request_type == AUDIO_CHUNK) return;
    xplayer->recv_size += len;
    xqc_abr_bw_sample_add_bytes(&xplayer->abr->bw_estimator, len);

    int skip_video_bw = 0;
    if (req->request_type == VIDEO_CHUNK
        && req->video_index >= 0 && req->video_index < VIDEO_SIZE)
    {
        skip_video_bw = atomic_load_explicit(
            &xplayer->video_cancelled_for_bw[req->video_index],
            memory_order_acquire);
    }

    if (video && req->request_type == VIDEO_CHUNK) {
        video->stats.recv_size += len;
        if (skip_video_bw) return;
        if (xqc_player_uses_amphi(xplayer)) {
            int curr = atomic_load_explicit(&xplayer->curr_index,
                                            memory_order_acquire);
            int pos = req->video_index - curr;
            if (pos >= 0 && pos < VIDEO_SIZE) {
                xplayer->amphi_abr_pos_recv_size[pos] += len;
            }
        }
    }
}

static int
xqc_player_drop_finished_video_response(xqc_video_ctx_t *video,
                                        xqc_downloader_request_t *req,
                                        uint8_t *fin)
{
    if (!video) return 0;

    xqc_video_state_t state =
        atomic_load_explicit(&video->state, memory_order_acquire);
    /* FINISH is owned by the consumer and means playback has moved on. */
    if (state != XQC_VIDEO_FINISH) return 0;

    if (req->recv_fin) return 1;

    xqc_video_chunks_free(video);
    req->recv_fin = 1;
    if (fin) *fin = 1;
    return 1;
}

static xqc_player_buffer_t *
xqc_player_response_body_buffer(xqc_player_ctx_t *xplayer,
                                const xqc_downloader_request_t *req,
                                xqc_chunk_t *chunk)
{
    if (req->request_type == MPD_FILE) {
        return xqc_player_mpd_buffer(xplayer, req->video_index);
    }

    if (req->request_type == VIDEO_INIT || req->request_type == AUDIO_INIT) {
        xqc_mpd_ctx_t *mpd =
            xqc_player_mpd_for_video(xplayer, req->video_index);
        xqc_mpd_adaptation_set_t *aset = req->request_type == AUDIO_INIT
            ? xqc_mpd_audio_adaptation_set(mpd)
            : xqc_mpd_video_adaptation_set(mpd);
        if (!aset || req->rep_index < 0
            || req->rep_index >= aset->representation_count)
        {
            LOGE("Body", "bad %s init rep index: %d",
                 req->request_type == AUDIO_INIT ? "audio" : "video",
                 req->rep_index);
            return NULL;
        }
        xqc_mpd_representation_t *rep = &aset->representations[req->rep_index];
        return &rep->init_buffer;
    }

    if (!chunk) {
        LOGE("Body", "VIDEO_CHUNK but chunk is NULL (v=%d,c=%d)",
             req->video_index, req->chunk_index);
        return NULL;
    }

    return &chunk->data;
}

static void
xqc_player_write_response_body(xqc_player_buffer_t *data_buf,
                               xqc_chunk_t *chunk,
                               const uint8_t *data,
                               size_t len)
{
    size_t written  = 0;
    size_t to_write = len;

    while (written < len) {
        size_t n = xqc_player_buffer_write(
            data_buf,
            (const uint8_t *)data + written,
            to_write
        );

        if (n == 0) {
            LOGE("Body", "xqc_player_buffer_write wrote 0 bytes");
            break;
        }

        written  += n;
        to_write -= n;

        if (chunk != NULL) {
            chunk->recv_size += n;
        }
    }
}

void
xqc_player_on_response_body(xqc_downloader_t               *dl,
                            xqc_downloader_request_t       *req,
                            const uint8_t                  *data,
                            size_t                          len,
                            void                           *user_ctx,
                            uint8_t                        *fin)
{
    (void)dl;

    if (req == NULL || user_ctx == NULL || data == NULL) {
        LOGE("Body", "invalid argument: req/user_ctx/data is NULL");
        return;
    }

    xqc_player_ctx_t *xplayer     = (xqc_player_ctx_t *)user_ctx;
    int               video_index = req->video_index;
    int               chunk_index = req->chunk_index;

    if (!req->user_tag) {
        xqc_player_transfer_begin_request(xplayer, req);
    }
    if (req->user_tag && req->user_tag != XQC_PLAYER_TRANSFER_DISABLED
        && xplayer->transfer_observer.append) {
        (void)xplayer->transfer_observer.append(
            xplayer->transfer_observer.opaque, req->user_tag, data, len);
    }

    /* Audio bytes are streamed directly into SegmentStore. They are never
     * sampled by the video bandwidth estimator, chunk parser, QoE, or cache
     * state machine. */
    if (req->request_type == AUDIO_CHUNK) return;

    xqc_video_ctx_t *video =
        xqc_player_video_for_request(xplayer, video_index);
    xqc_chunk_t *chunk = xqc_player_chunk_for_request(video, chunk_index);

#if XQC_PLAYER_LOG_RESPONSE_BODY
    LOGI("Body", "recv len=%zu video=%d chunk=%d",
         len, video_index, chunk_index);
#endif

    xqc_player_count_response_bytes(xplayer, req, video, len);
    if (xqc_player_drop_finished_video_response(video, req, fin)) {
        return;
    }

    xqc_player_buffer_t *data_buf =
        xqc_player_response_body_buffer(xplayer, req, chunk);
    if (data_buf == NULL) {
        LOGE("Body", "data_buf is NULL");
        return;
    }

    xqc_player_write_response_body(data_buf, chunk, data, len);

    if (req->request_type != VIDEO_CHUNK) return;
    if (!video || !chunk) {
        LOGE("Body", "VIDEO_CHUNK, but video or chunk is NULL after write");
        return;
    }

    xqc_chunk_state_t state_before =
        xqc_video_get_chunk_state(video, chunk_index);
    if (xqc_video_update(video, (size_t)chunk_index) < 0) {
        LOGE("Body", "chunk update failed: v=%d c=%d",
             video_index, chunk_index);
    }
    xqc_chunk_state_t state_after =
        xqc_video_get_chunk_state(video, chunk_index);
    if (state_after != state_before
        && xplayer->transfer_observer.chunk_state) {
        xplayer->transfer_observer.chunk_state(
            xplayer->transfer_observer.opaque, video_index, chunk_index,
            req->rep_index, xqc_player_cache_state(state_after));
    }
    xqc_player_maybe_send_amphi_pipeline_request(
        xplayer, video_index, chunk_index, chunk);
}

void
xqc_player_on_response_complete(xqc_downloader_t               *dl,
                                const xqc_downloader_request_t *req,
                                int                             error_code,
                                const xqc_downloader_stats_t   *stats,
                                void                           *user_ctx)
{
    (void)dl;

    if (req == NULL || user_ctx == NULL) {
        LOGE("Complete", "invalid argument: req/user_ctx is NULL");
        return;
    }

    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)user_ctx;

    if (req->user_tag && req->user_tag != XQC_PLAYER_TRANSFER_DISABLED
        && xplayer->transfer_observer.complete) {
        xplayer->transfer_observer.complete(
            xplayer->transfer_observer.opaque, req->user_tag, error_code,
            error_code == XQC_DL_ERR_CANCELLED);
    }

    if (req->request_type == MPD_FILE) {
        xqc_player_buffer_t *buffer =
            xqc_player_mpd_buffer(xplayer, req->video_index);
        if (error_code != 0 || req->recv_len <= 0 || !buffer
            || !buffer->data) {
            LOGE("MPD_FILE",
                 "download failed for video=%d error=%d bytes=%zd",
                 req->video_index, error_code, req->recv_len);
            return;
        }
        xqc_mpd_ctx_t *mpd =
            parse_mpd(buffer->data, (size_t)req->recv_len);
        if (req->video_index == 0) {
            xplayer->mpd = mpd;
        } else if (req->video_index > 0
                   && req->video_index < VIDEO_SIZE) {
            xplayer->source_mpds[req->video_index] = mpd;
        }
        if (!mpd) {
            LOGE("MPD_FILE", "parse failed for video=%d", req->video_index);
        }
        return;
    }

    xqc_abr_ctx_t *abr = xplayer->abr;
    if (req->request_type == VIDEO_INIT || req->request_type == AUDIO_INIT) {
        int rep_index   = req->rep_index;
        int video_index = req->video_index;
        int is_audio = req->request_type == AUDIO_INIT;

        if (error_code != 0 || req->recv_len <= 0) {
            LOGE("Meta",
                 "%s init/index download failed: video=%d rep=%d error=%d "
                 "bytes=%zd", is_audio ? "audio" : "video",
                 video_index, rep_index, error_code,
                 req->recv_len);
            return;
        }

        xqc_mpd_ctx_t *mpd = xqc_player_mpd_for_video(xplayer, video_index);
        xqc_mpd_adaptation_set_t *aset = is_audio
            ? xqc_mpd_audio_adaptation_set(mpd)
            : xqc_mpd_video_adaptation_set(mpd);
        if (!aset || rep_index < 0 || rep_index >= aset->representation_count) {
            LOGE("Meta", "bad %s rep index: %d",
                 is_audio ? "audio" : "video", rep_index);
            return;
        }
        xqc_mpd_representation_t *rep = &aset->representations[rep_index];
        xqc_video_ctx_t *video = xplayer->videos[video_index];

        int parse_result = is_audio
            ? xqc_player_parse_audio_meta(rep)
            : xqc_player_parse_meta(xplayer, video_index, rep);
        if (parse_result < 0) {
            LOGE("Meta", "parse %s metadata failed",
                 is_audio ? "audio" : "video");
            return;
        }

        if (!is_audio) video->rep_init_size++;
        xplayer->metadata_init_completed++;
        if (xplayer->metadata_init_completed
            == xplayer->metadata_init_expected) {
            xqc_init_videos(xplayer);
            xqc_usec_t now = xplayer_now_usec();
            xqc_abr_bw_sample_reset(&abr->bw_estimator, now);
            xqc_player_reset_amphi_abr_position_ratios(xplayer);
            xplayer->amphi_abr_video_last_ts = now;
        }

        return;
    }

    if (req->request_type == AUDIO_CHUNK) {
        if (error_code != 0) {
            LOGE("Audio",
                 "media request failed: video=%d video_chunk=%d rep=%d "
                 "error=%d bytes=%zd",
                 req->video_index, req->chunk_index, req->rep_index,
                 error_code, req->recv_len);
        } else {
            LOGI("Audio",
                 "media request complete: video=%d video_chunk=%d rep=%d "
                 "bytes=%zd stream=%" PRIu64,
                 req->video_index, req->chunk_index, req->rep_index,
                 req->recv_len, stats ? stats->stream_id : UINT64_MAX);
        }
        return;
    }

    int video_index = req->video_index;
    int chunk_index = req->chunk_index;
    xqc_video_ctx_t *video = NULL;

    if (video_index >= 0 && video_index < VIDEO_SIZE) {
        video = xplayer->videos[video_index];
    }

    if (!video) {
        LOGE("Complete", "video is NULL (v=%d)", video_index);
        return;
    }

    int interrupted = req->recv_fin || error_code == XQC_DL_ERR_CANCELLED;
    int completed_ok = !interrupted && error_code == 0;

    double chunk_tp_mbps = 0.0;
    if (stats && stats->elapsed_sec > 1e-9) {
        chunk_tp_mbps =
            (double)stats->recv_body_size * 8.0 / 1e6 / stats->elapsed_sec;
    }

    LOGI("Transport",
         "Stream=%" PRIu64 " | Video=%d | Chunk=%d | Cost=%.3lfs | Throughput=%.3lfMbps/s | "
         "Out of order=%zu | Delay=[%s]",
         stats ? stats->stream_id : UINT64_MAX, video_index, chunk_index,
         stats ? stats->elapsed_sec : 0.0, chunk_tp_mbps,
         stats ? stats->out_of_order_count : 0,
         stats ? stats->assembling_delay : "");

    int chunk_ready = 0;
    if (completed_ok) {
        if (xqc_video_update(video, (size_t)chunk_index) < 0) {
            LOGE("Complete", "chunk update failed: v=%d c=%d",
                 video_index, chunk_index);
        } else {
            chunk_ready = xqc_chunk_state_is_downloaded(
                xqc_video_get_chunk_state(video, chunk_index));
        }
        if (!chunk_ready) {
            LOGE("Complete",
                 "chunk not fully downloaded after completion: v=%d c=%d",
                 video_index, chunk_index);
        }
    } else {
        xqc_video_state_t vc_state =
            atomic_load_explicit(&video->state, memory_order_acquire);
        if (vc_state != XQC_VIDEO_FINISH
            && chunk_index >= 0 && chunk_index < video->chunk_count
            && xqc_chunk_state_is_inflight(
                   xqc_video_get_chunk_state(video, chunk_index)))
        {
            LOGW("Complete",
                 "request incomplete, rollback chunk: v=%d c=%d err=%d interrupted=%d",
                 video_index, chunk_index, error_code, interrupted);
            xqc_player_rollback_failed_chunk_send(video, chunk_index);
        }
    }

    if (chunk_ready) {
        atomic_store_explicit(&xplayer->first_chunk_completed, 1,
                              memory_order_release);
        if (stats && stats->elapsed_sec > 1e-9) {
            xplayer->task_finish_total_sec += stats->elapsed_sec;
            xplayer->task_finish_count++;
        }
    }

    if (chunk_ready
        && video->trans_index >= video->chunk_count
        && !xqc_player_video_has_any_inflight(video))
    {
        LOGI("XPlayer", "=== Video %d transfer completed ===", video_index);
    }

    if (xplayer->inflight_chunks > 0) {
        xplayer->inflight_chunks--;
    }
    atomic_fetch_add_explicit(&xplayer->active_request_epoch, 1,
                              memory_order_acq_rel);
    if (xplayer->inflight_chunks <= 0) {
        if (xqc_player_uses_amphi(xplayer)) {
            (void)xqc_player_refresh_abr_bandwidth_sample(xplayer, 1);
        }
        xqc_player_idle_begin(xplayer);
    }

    if (xqc_player_uses_amphi(xplayer) && completed_ok && stats) {
        xqc_player_update_amphi_abr_window(xplayer, stats->elapsed_sec);
    }

    if (!xqc_player_uses_amphi(xplayer)) {
        (void)xqc_player_refresh_abr_bandwidth_sample(xplayer, 1);
    }

    xqc_video_state_t vc_state =
        atomic_load_explicit(&video->state, memory_order_acquire);
    if (vc_state != XQC_VIDEO_FINISH
        && !xqc_player_video_has_any_inflight(video))
    {
        atomic_store_explicit(&video->state, XQC_VIDEO_PAUSING,
                              memory_order_release);
    }

    if (chunk_ready) {
        xqc_chunk_t *completed_chunk =
            chunk_index >= 0 && chunk_index < video->chunk_count
            && video->chunks ? video->chunks[chunk_index] : NULL;
        video->last_rep_index = completed_chunk
            && completed_chunk->abr_rep_index >= 0
            ? completed_chunk->abr_rep_index
            : xqc_abr_video_rep_to_action(
                xplayer, video_index, req->rep_index);
    }
    (void)xqc_player_send_pending_chunks(xplayer);
}

void
xqc_player_qoe_update(size_t total_bandwidth,
                      const uint64_t *path_ids,
                      const uint64_t *path_bandwidth_bps,
                      size_t path_count,
                      void* user_ctx)
{
    (void)total_bandwidth;

    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t*)user_ctx;
    if (!xplayer) return;

    if (xplayer->transfer_observer.path_bandwidths) {
        xplayer->transfer_observer.path_bandwidths(
            xplayer->transfer_observer.opaque, path_ids,
            path_bandwidth_bps, path_count);
    }

    /* This callback runs right before ACK QoE state is serialized, so
     * buffered_time is refreshed at ACK cadence, not SMDP cadence. */
    atomic_store_explicit(
        &xplayer->total_bandwidth,
        xqc_player_estimate_smdp_bandwidth_bps(xplayer),
        memory_order_release);
    xqc_player_refresh_qoe_state(xplayer);
}

static int
xqc_player_collect_transmitting_videos(xqc_player_ctx_t *xplayer,
                                       int candidates[VIDEO_SIZE])
{
    if (!xplayer || !candidates) {
        return 0;
    }

    int cand_cnt = 0;
    for (int i = 0; i < VIDEO_SIZE; i++) {
        xqc_video_ctx_t *video = xplayer->videos[i];
        if (!video) {
            continue;
        }

        xqc_video_state_t vc_state =
            atomic_load_explicit(&video->state, memory_order_acquire);

        if (vc_state != XQC_VIDEO_FINISH
            && (vc_state == XQC_VIDEO_TRANSMITTING
                || xqc_video_get_inflight_chunk_index(video) >= 0))
        {
            candidates[cand_cnt++] = i;
        }
    }

    return cand_cnt;
}

static int
xqc_player_configured_stream_limit(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 1;
    if (xplayer->config.preload_select == xqc_preload_select_amphi) {
        return xqc_smdp_clamp_k(xplayer->config.smdp_k);
    }
    return 1;
}

static int
xqc_player_send_stream_limit(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 1;
    if (atomic_load_explicit(&xplayer->first_chunk_completed,
                             memory_order_acquire))
    {
        return xqc_player_configured_stream_limit(xplayer);
    }

    return 1;
}

static size_t
xqc_player_estimate_chorus_expected_bw_bps(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->abr) {
        return 0;
    }
    xqc_abr_ctx_t *abr = xplayer->abr;
    double bw_mbps = xqc_abr_bw_estimate(
        &abr->bw_estimator,
        MIN_BW_Mbps,
        0,
        NULL,
        NULL);

    if (!(bw_mbps > 0.0) || !isfinite(bw_mbps)) {
        return 0;
    }
    return (size_t)(bw_mbps * 1000000.0 + 0.5);
}

static uint64_t
xqc_player_expected_transmission_time_us(xqc_player_ctx_t *xplayer,
                                         const xqc_chunk_t *chunk,
                                         size_t *estimated_bw_bps_out)
{
    if (estimated_bw_bps_out) *estimated_bw_bps_out = 0;
    if (!xplayer || !chunk || chunk->request_size == 0) {
        return 0;
    }

    size_t bw_bps = xqc_player_estimate_chorus_expected_bw_bps(xplayer);
    if (bw_bps == 0) {
        return 0;
    }
    if (estimated_bw_bps_out) *estimated_bw_bps_out = bw_bps;

    double expected_us = 8.0 * (double)chunk->request_size
                         / (double)bw_bps * 1e6;

    const double max_vint = (double)((UINT64_C(1) << 62) - 1);
    if (!isfinite(expected_us) || !(expected_us > 0.0)) {
        return 0;
    }
    if (expected_us > max_vint) {
        expected_us = max_vint;
    }

    return (uint64_t)(expected_us + 0.5);
}

int
xqc_player_needs_request_replenish(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 0;

    int candidates[VIDEO_SIZE];
    return xqc_player_collect_transmitting_videos(xplayer, candidates) == 0
           || xqc_player_current_amphi_pipeline_ready(xplayer);
}

static xqc_conn_qoe_state_t
xqc_player_build_qoe_state_from_allocation(xqc_player_ctx_t *xplayer)
{
    xqc_conn_qoe_state_t qoe_state;
    memset(&qoe_state, 0, sizeof(qoe_state));

    int curr_index =
        atomic_load_explicit(&xplayer->curr_index, memory_order_acquire);
    if (curr_index >= 0 && curr_index < VIDEO_SIZE
        && xplayer->videos[curr_index])
    {
        qoe_state.buffered_time = xplayer->videos[curr_index]->buffered_time;
    }

    int candidates[VIDEO_SIZE];
    int cand_cnt = xqc_player_collect_transmitting_videos(xplayer, candidates);
    if (!cand_cnt) return qoe_state;

    cand_cnt = cand_cnt > XQC_QOE_MAX_STREAM ? XQC_QOE_MAX_STREAM : cand_cnt;

    for (int i = 0; i < cand_cnt; i++) {
        int video_index = candidates[i];
        xqc_video_ctx_t *video = xplayer->videos[video_index];
        if (!video || !video->chunks) {
            return (xqc_conn_qoe_state_t){0};
        }

        qoe_state.stream_size++;
        qoe_state.stream_ids[i] =
            xqc_player_uses_amphi(xplayer) ? (uint64_t)video_index
                                           : video->stream_id;
        qoe_state.ratios[i] =
            (uint64_t)(xplayer->video_bw_allocation[video_index] * 1000);
        qoe_state.video_indices[i] = video_index;
        qoe_state.chunk_indices[i] = xqc_video_get_inflight_chunk_index(video);

    }

    return qoe_state;
}

static void
xqc_player_refresh_qoe_state(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->downloader) {
        return;
    }

    xqc_conn_qoe_state_t qoe_state =
        xqc_player_build_qoe_state_from_allocation(xplayer);
    xqc_player_assign_qoe_allocation_version(xplayer, &qoe_state);

    xqc_downloader_update_qoe(xplayer->downloader, qoe_state);
}

static int
xqc_player_mark_allocation_update(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 0;

    int curr_index =
        atomic_load_explicit(&xplayer->curr_index, memory_order_acquire);
    uint64_t next_seq =
        atomic_load_explicit(&xplayer->next_request_seq, memory_order_acquire);
    uint64_t active_epoch =
        atomic_load_explicit(&xplayer->active_request_epoch,
                             memory_order_acquire);
    uint64_t key = 1469598103934665603ULL;
    key ^= (uint64_t)(uint32_t)curr_index;
    key *= 1099511628211ULL;
    key ^= next_seq;
    key *= 1099511628211ULL;
    key ^= active_epoch;
    key *= 1099511628211ULL;

    uint64_t old = atomic_load_explicit(&xplayer->last_allocation_update_key,
                                        memory_order_acquire);
    while (old != key) {
        if (atomic_compare_exchange_weak_explicit(
                &xplayer->last_allocation_update_key,
                &old, key,
                memory_order_acq_rel,
                memory_order_acquire))
        {
            return 1;
        }
    }

    LOGD("QoE", "allocation update skipped: duplicate curr=%d seq=%" PRIu64
         " active=%" PRIu64, curr_index, next_seq, active_epoch);
    return 0;
}

static uint64_t
xqc_player_current_buffer_msec(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 0;

    int curr_index =
        atomic_load_explicit(&xplayer->curr_index, memory_order_acquire);
    if (curr_index < 0 || curr_index >= VIDEO_SIZE) return 0;

    xqc_video_ctx_t *video = xplayer->videos[curr_index];
    if (!video || !(video->buffered_time > 0.0)) return 0;

    return (uint64_t)(video->buffered_time * 1000.0 + 0.5);
}

static uint64_t
xqc_player_chunk_duration_msec(xqc_player_ctx_t *xplayer)
{
    double dur = xplayer ? xplayer->duration : 0.0;
    if (!(dur > 0.0)) dur = XPLAYER_DURATION;

    uint64_t dur_ms = (uint64_t)(dur * 1000.0 + 0.5);
    return dur_ms > 0 ? dur_ms : 1;
}

static void
xqc_player_record_allocation_buffer(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    atomic_store_explicit(&xplayer->last_allocation_buffer_msec,
                          xqc_player_current_buffer_msec(xplayer),
                          memory_order_release);
}

static int
xqc_player_buffer_drop_reaches_chunk(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->config.enable_smdp_allocation) return 0;

    uint64_t curr_ms = xqc_player_current_buffer_msec(xplayer);
    uint64_t chunk_ms = xqc_player_chunk_duration_msec(xplayer);
    uint64_t old_ms = atomic_load_explicit(
        &xplayer->last_allocation_buffer_msec, memory_order_acquire);

    if (old_ms == UINT64_MAX) {
        atomic_store_explicit(&xplayer->last_allocation_buffer_msec,
                              curr_ms, memory_order_release);
        return 0;
    }

    if (curr_ms > old_ms) {
        atomic_store_explicit(&xplayer->last_allocation_buffer_msec,
                              curr_ms, memory_order_release);
        return 0;
    }

    return old_ms - curr_ms > chunk_ms >> 2;
}

static int
xqc_player_update_static_allocation(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return 0;

    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xplayer->video_bw_allocation[i] = 0.0;
    }

    int candidates[VIDEO_SIZE];
    int cand_cnt = xqc_player_collect_transmitting_videos(xplayer, candidates);
    if (cand_cnt <= 0) return 1;

    xplayer->video_bw_allocation[candidates[0]] = 1.0;
    return 1;
}

static uint64_t
xqc_player_smdp_effective_delay_usec(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) {
        return 0;
    }

    uint64_t runtime =
        xqc_allocation_async_avg_runtime_usec(&xplayer->alloc_async);
    uint64_t header_rtt =
        atomic_load_explicit(&xplayer->avg_response_header_rtt_usec,
                             memory_order_relaxed);

    return runtime + header_rtt / 2;
}

static void
xqc_player_update_smdp_allocation_with_bandwidth(xqc_player_ctx_t *xplayer,
                                                 size_t total_bw)
{
    if (!xplayer) return;

    atomic_store_explicit(&xplayer->total_bandwidth, total_bw,
                          memory_order_release);
    if (total_bw == 0) {
        LOGD("SMDP", "async allocation skipped: total_bandwidth=0");
        return;
    }

    if (!atomic_load_explicit(&xplayer->alloc_async.started,
                              memory_order_relaxed))
    {
        LOGW("SMDP", "async allocation skipped: worker not started");
        return;
    }

    if (!xqc_player_mark_allocation_update(xplayer)) {
        return;
    }

    uint64_t effective_delay_usec =
        xqc_player_smdp_effective_delay_usec(xplayer);
    if (xqc_allocation_async_update(&xplayer->alloc_async, total_bw,
                                    effective_delay_usec) <= 0)
    {
        return;
    }
    xqc_player_record_allocation_buffer(xplayer);
    xqc_allocation_async_wakeup(&xplayer->alloc_async);
}

void
xqc_player_update_allocation(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) return;

    if (!xplayer->config.enable_smdp_allocation) {
        if (xqc_player_update_static_allocation(xplayer)) {
            xqc_player_on_allocation_updated(xplayer, NULL);
        }
        return;
    }

    xqc_player_update_smdp_allocation_with_bandwidth(
        xplayer, xqc_player_estimate_smdp_bandwidth_bps(xplayer));
}

void
xqc_player_update_allocation_on_buffer_drop(xqc_player_ctx_t *xplayer)
{
    if (!xqc_player_buffer_drop_reaches_chunk(xplayer)) {
        return;
    }

    atomic_store_explicit(&xplayer->last_allocation_update_key,
                          UINT64_MAX, memory_order_release);
    LOGD("SMDP", "buffer drop trigger: last=%" PRIu64 "ms curr=%" PRIu64 "ms",
         atomic_load_explicit(&xplayer->last_allocation_buffer_msec,
                              memory_order_acquire),
         xqc_player_current_buffer_msec(xplayer));
    xqc_player_update_allocation(xplayer);
}

static int
xqc_player_send_pending_chunks_limited(xqc_player_ctx_t *xplayer,
                                       int max_to_send)
{
    if (!xplayer) {
        return -1;
    }

    int send_error = 0;
    int candidates[VIDEO_SIZE];
    int blocked = 0;
    int sent_count = 0;
    int stream_limit = xqc_player_send_stream_limit(xplayer);
    int pipeline_retry = xqc_player_current_amphi_pipeline_ready(xplayer);
    int was_idle = atomic_load_explicit(&xplayer->idle_start_ts,
                                        memory_order_acquire) != 0;

    if (pipeline_retry
        || xqc_player_collect_transmitting_videos(xplayer, candidates)
           < stream_limit)
    {
        if (xqc_video_select(xplayer) < 0) {
            blocked = 1;
        } else {
            if (!was_idle) {
                (void)xqc_player_refresh_abr_bandwidth_sample(xplayer, 1);
            }
            (void)xqc_abr_select(xplayer);
        }
    }

    if (pipeline_retry && !blocked
        && (max_to_send <= 0 || sent_count < max_to_send))
    {
        xplayer_return_code_t ret = xqc_player_chunk_send(xplayer);
        if (ret == XPLAYER_OK) {
            xplayer->inflight_chunks++;
            sent_count++;
        } else if (ret == XPLAYER_ERROR) {
            LOGE("XPlayer", "Video send failed");
            send_error = 1;
        } else {
            blocked = 1;
        }
    }

    while (xqc_player_collect_transmitting_videos(xplayer, candidates)
               < stream_limit
           && (max_to_send <= 0 || sent_count < max_to_send)
           && xplayer->request_queue.size > 0)
    {
        if (blocked) {
            break;
        }

        xplayer_return_code_t ret = xqc_player_chunk_send(xplayer);
        if (ret == XPLAYER_ERROR) {
            LOGE("XPlayer", "Video send failed");
            send_error = 1;
            break;
        }

        if (ret == XPLAYER_BREAK) {
            blocked = 1;
            break;
        }

        xplayer->inflight_chunks++;
        sent_count++;
    }

    if (xplayer->inflight_chunks <= 0) {
        if (!was_idle) {
            (void)xqc_player_refresh_abr_bandwidth_sample(xplayer, 1);
        }
        xqc_player_idle_begin(xplayer);
    } else if (blocked) {
        LOGD("XPlayer",
             "send retry pending: inflight=%d limit=%d next_retry=%.3fs",
             xplayer->inflight_chunks, stream_limit,
             (double)XQC_PLAYER_REQUEST_RETRY_INTERVAL_USEC / 1e6);
    }

    xqc_player_update_allocation(xplayer);
    xqc_player_notify_scheduler_state(xplayer);
    return send_error;
}

int
xqc_player_send_pending_chunks(xqc_player_ctx_t *xplayer)
{
    int max_to_send = xqc_player_uses_amphi(xplayer)
                    ? XQC_PLAYER_MAX_REQUESTS_PER_SEND
                    : 0;
    return xqc_player_send_pending_chunks_limited(
        xplayer, max_to_send);
}

int
xqc_player_send_one_pending_chunk(xqc_player_ctx_t *xplayer)
{
    return xqc_player_send_pending_chunks_limited(xplayer, 1);
}

static int
xqc_player_take_first_pausing_request(xqc_player_ctx_t *xplayer,
                                      xqc_request_state_t *out)
{
    if (!xplayer || !out) return -1;

    xqc_request_queue_t *q = &xplayer->request_queue;
    if (!q->data || q->size == 0 || q->capacity == 0) return -1;

    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        xqc_request_state_t *req = &q->data[idx];

        if (req->video_index < 0 || req->video_index >= VIDEO_SIZE) continue;
        xqc_video_ctx_t *video = xplayer->videos[req->video_index];
        if (!video) continue;

        xqc_video_state_t state =
            atomic_load_explicit(&video->state, memory_order_acquire);
        int can_send =
            state == XQC_VIDEO_PAUSING
            || (state == XQC_VIDEO_TRANSMITTING
                && xqc_player_amphi_video_pipeline_ready(xplayer, video));
        if (!can_send) continue;

        if (req->rep_index < 0) continue;

        int next_pending = xqc_video_next_pending_chunk_index(video);
        if (req->chunk_index != next_pending) {
            LOGD("XPlayer",
                 "skip non-prefix request: Video=%d Chunk=%d Next=%d",
                 req->video_index, req->chunk_index, next_pending);
            continue;
        }

        return xqc_request_queue_remove(q, i, out);
    }

    return -1;
}

static int
xqc_player_lookup_locked_rep(const xqc_player_ctx_t *xplayer,
                             int video_index,
                             int chunk_index,
                             int *rep_out)
{
    if (!xplayer || !rep_out) return 0;

    const xqc_abr_decision_trace_t *trace = &xplayer->abr_decision_trace;
    if (!trace->enabled) {
        return 0;
    }

    for (size_t i = 0; i < trace->count; ++i) {
        const xqc_abr_decision_t *decision = &trace->items[i];
        if (decision->video_index == video_index
            && decision->chunk_index == chunk_index)
        {
            *rep_out = decision->rep_index;
            return 1;
        }
    }

    return 0;
}

static void
xqc_player_apply_locked_abr_decision(const xqc_player_ctx_t *xplayer,
                                     xqc_request_state_t *req)
{
    if (!xplayer || !req) return;

    int locked_rep = -1;
    if (xqc_player_lookup_locked_rep(xplayer, req->video_index,
                                     req->chunk_index, &locked_rep))
    {
        req->rep_index = locked_rep;
    }
}

static int
xqc_player_video_has_active_request(xqc_video_ctx_t *video)
{
    if (!video) return 0;

    xqc_video_state_t state =
        atomic_load_explicit(&video->state, memory_order_acquire);
    return state == XQC_VIDEO_TRANSMITTING
           || (state != XQC_VIDEO_FINISH
               && xqc_video_get_inflight_chunk_index(video) >= 0);
}

static xplayer_return_code_t
xqc_player_validate_selected_request(xqc_player_ctx_t *xplayer,
                                     xqc_video_ctx_t *video,
                                     const xqc_request_state_t *req)
{
    if (xqc_player_video_has_active_request(video)
        && !xqc_player_amphi_video_pipeline_ready(xplayer, video))
    {
        return XPLAYER_BREAK;
    }

    int video_index = req->video_index;
    int chunk_index = req->chunk_index;
    int rep_index   = req->rep_index;

    if (chunk_index < 0 || chunk_index >= video->chunk_count) {
        LOGE("Chunk", "bad selected chunk index: v=%d c=%d",
             video_index, chunk_index);
        return XPLAYER_ERROR;
    }

    int next_pending = xqc_video_next_pending_chunk_index(video);
    if (chunk_index != next_pending) {
        LOGE("Chunk", "selected chunk is not next: v=%d selected=%d next=%d",
             video_index, chunk_index, next_pending);
        return XPLAYER_ERROR;
    }

    xqc_mpd_adaptation_set_t *aset =
        xqc_mpd_video_adaptation_set(
            xqc_player_mpd_for_video(xplayer, req->video_index));
    if (!aset) {
        LOGE("Chunk", "video adaptation set not found");
        return XPLAYER_ERROR;
    }

    int rep_count = aset->representation_count;
    if (rep_index < 0 || rep_index >= rep_count) {
        LOGE("Chunk", "bad selected rep index: v=%d c=%d rep=%d",
             video_index, chunk_index, rep_index);
        return XPLAYER_ERROR;
    }

    return XPLAYER_OK;
}

static void
xqc_player_log_bitrate_switch(xqc_player_ctx_t *xplayer,
                              xqc_video_ctx_t *video,
                              int rep_index)
{
    if (!video->trans_index || rep_index == video->last_rep_index) {
        return;
    }

    xplayer->abr->switches++;
}

static xplayer_return_code_t
xqc_player_prepare_chunk_storage(xqc_player_ctx_t *xplayer,
                                 xqc_video_ctx_t *video,
                                 int video_index,
                                 int chunk_index,
                                 int rep_index,
                                 xqc_mpd_representation_t **rep_out,
                                 const char **range_out)
{
    video->chunks[chunk_index] =
        (xqc_chunk_t *)calloc(1, sizeof(xqc_chunk_t));
    if (!video->chunks[chunk_index]) {
        LOGE("Chunk", "alloc chunk failed");
        return XPLAYER_ERROR;
    }

    xqc_chunk_t *chunk = video->chunks[chunk_index];
    chunk->abr_rep_index = -1;
    atomic_store_explicit(&chunk->state, XQC_CHUNK_INFLIGHT,
                          memory_order_release);

    xqc_mpd_adaptation_set_t *aset =
        xqc_mpd_video_adaptation_set(
            xqc_player_mpd_for_video(xplayer, video_index));
    if (!aset || rep_index < 0 || rep_index >= aset->representation_count) {
        LOGE("Chunk", "bad selected rep index: %d", rep_index);
        xqc_video_chunk_free(video, (uint32_t)chunk_index);
        return XPLAYER_ERROR;
    }
    xqc_mpd_representation_t *rep = &aset->representations[rep_index];
    chunk->rep = rep;

    size_t start = 0, end = 0;
    const char *range = rep->ranges.chunks[chunk_index];
    if (sscanf(range, "bytes=%zu-%zu", &start, &end) != 2) {
        LOGE("Chunk", "bad range format: %s", range);
        xqc_video_chunk_free(video, (uint32_t)chunk_index);
        return XPLAYER_ERROR;
    }

    if (xqc_player_buffer_init(&chunk->data,
                               (end - start + 2) * sizeof(uint8_t)) < 0)
    {
        LOGE("Chunk Init", "Chunk buffer init failed");
        xqc_video_chunk_free(video, (uint32_t)chunk_index);
        return XPLAYER_ERROR;
    }

    chunk->request_size = end - start + 1;
    chunk->request_seq = atomic_fetch_add_explicit(&xplayer->next_request_seq,
                                                   1, memory_order_acq_rel);

    if (rep_out) *rep_out = rep;
    if (range_out) *range_out = range;
    return XPLAYER_OK;
}

static xplayer_return_code_t
xqc_player_build_chunk_url(xqc_player_ctx_t *xplayer,
                           int video_index,
                           const xqc_mpd_representation_t *rep,
                           char url[URL_LEN])
{
    const char *source_url =
        xqc_player_source_base_url(xplayer, video_index);
    if (!source_url) return XPLAYER_ERROR;
    strncpy(url, source_url, URL_LEN - 1);
    if (xqc_replace_path(url, URL_LEN, rep->base_url) != 0) {
        LOGE("Chunk", "replace path failed");
        return XPLAYER_ERROR;
    }

    return XPLAYER_OK;
}

static void
xqc_player_fill_chunk_request(xqc_downloader_request_t *chunk_req,
                              const char *url,
                              xqc_downloader_header_t *headers,
                              size_t header_cnt,
                              int video_index,
                              int chunk_index,
                              int rep_index)
{
    memset(chunk_req, 0, sizeof(*chunk_req));

    chunk_req->method        = "GET";
    chunk_req->url           = url;
    chunk_req->headers       = headers;
    chunk_req->headers_count = header_cnt;
    chunk_req->request_type  = VIDEO_CHUNK;
    chunk_req->video_index   = video_index;
    chunk_req->chunk_index   = chunk_index;
    chunk_req->rep_index     = rep_index;
}

static int
xqc_player_audio_source_index(const xqc_player_ctx_t *xplayer,
                              int video_index)
{
    if (!xplayer || video_index < 0 || video_index >= VIDEO_SIZE) return -1;
    return (size_t)video_index < xplayer->source_count ? video_index : 0;
}

/* Send one fixed-representation audio Range that covers the exact SIDX
 * presentation interval of the already selected video chunk. AAC fragment
 * boundaries need not fall on the two-second video boundaries, so the range
 * may contain two adjacent audio references. This request is deliberately
 * absent from request_queue/inflight_chunks and all ABR/QoE accounting. */
static int
xqc_player_send_companion_audio(xqc_player_ctx_t *xplayer,
                                int video_index,
                                int chunk_index,
                                const xqc_mpd_representation_t *video_rep)
{
    int source_index = xqc_player_audio_source_index(xplayer, video_index);
    if (source_index < 0 || !video_rep) return -1;
    int audio_rep_index = xplayer->audio_rep_indices[source_index];
    if (audio_rep_index < 0) return 0; /* Optional silent MPD. */

    xqc_mpd_ctx_t *mpd = xqc_player_mpd_for_video(xplayer, video_index);
    xqc_mpd_adaptation_set_t *audio_set =
        xqc_mpd_audio_adaptation_set(mpd);
    if (!audio_set || audio_rep_index >= audio_set->representation_count) {
        LOGE("Audio", "fixed representation missing: video=%d rep=%d",
             video_index, audio_rep_index);
        return -1;
    }
    xqc_mpd_representation_t *audio_rep =
        &audio_set->representations[audio_rep_index];
    size_t first_audio = 0;
    size_t last_audio = 0;
    int overlap = xqc_media_range_overlap_span(
        &video_rep->ranges, (size_t)chunk_index, &audio_rep->ranges,
        &first_audio, &last_audio);
    if (overlap < 0) {
        LOGE("Audio", "invalid A/V timeline: video=%d chunk=%d",
             video_index, chunk_index);
        return -1;
    }
    if (overlap == 0) {
        LOGE("Audio", "audio does not cover video timeline: video=%d chunk=%d",
             video_index, chunk_index);
        return -1;
    }

    uint64_t range_start = 0, ignored_end = 0, ignored_start = 0,
             range_end = 0;
    if (!audio_rep->ranges.chunks
        || sscanf(audio_rep->ranges.chunks[first_audio],
                  "bytes=%" SCNu64 "-%" SCNu64,
                  &range_start, &ignored_end) != 2
        || sscanf(audio_rep->ranges.chunks[last_audio],
                  "bytes=%" SCNu64 "-%" SCNu64,
                  &ignored_start, &range_end) != 2
        || range_end < range_start) {
        LOGE("Audio", "invalid audio byte range: video=%d chunk=%d",
             video_index, chunk_index);
        return -1;
    }

    char url[URL_LEN] = {0};
    if (xqc_player_build_chunk_url(xplayer, video_index, audio_rep, url)
        != XPLAYER_OK) return -1;
    char range[64];
    int range_len = snprintf(range, sizeof(range),
                             "bytes=%" PRIu64 "-%" PRIu64,
                             range_start, range_end);
    if (range_len <= 0 || (size_t)range_len >= sizeof(range)) return -1;
    char video_header[16];
    xqc_downloader_header_t builtin_headers[3] = {
        { "range", range },
        { "x-xplayer-media-type", "audio" },
    };
    size_t builtin_count = 2;
    if (xqc_player_uses_amphi(xplayer)) {
        /* The server allocates by video. An untagged audio stream can starve
         * while the matching video stream consumes its allocated share. */
        snprintf(video_header, sizeof(video_header), "%d", video_index);
        builtin_headers[builtin_count++] =
            (xqc_downloader_header_t){ "x-amphi-video-index", video_header };
    }
    xqc_downloader_header_t *headers = NULL;
    size_t header_count = 0;
    if (xqc_player_build_request_headers(
            xplayer, video_index, builtin_headers, builtin_count,
            &headers, &header_count) < 0) return -1;

    xqc_downloader_request_t request;
    xqc_player_fill_chunk_request(&request, url, headers, header_count,
                                  video_index, chunk_index,
                                  audio_rep_index);
    request.request_type = AUDIO_CHUNK;
    xqc_player_transfer_begin_request(xplayer, &request);
    int result = xqc_downloader_send(xplayer->downloader, &request, NULL);
    if (result < 0) {
        xqc_player_transfer_abort_request(xplayer, &request, -1);
        LOGE("Audio", "request send failed: video=%d chunk=%d rep=%d",
             video_index, chunk_index, audio_rep_index);
        free(headers);
        return -1;
    }
    LOGI("Audio",
         "request started: video=%d video_chunk=%d rep=%d audio_refs=%zu-%zu "
         "timeline_us=%" PRIu64 "-%" PRIu64 " range=%s",
         video_index, chunk_index, audio_rep_index, first_audio, last_audio,
         video_rep->ranges.start_time_us[chunk_index],
         video_rep->ranges.end_time_us[chunk_index], range);
    free(headers);
    return 0;
}

static void
xqc_player_mark_chunk_transmitting(xqc_video_ctx_t *video, int chunk_index)
{
    video->trans_index = chunk_index + 1;
    atomic_store_explicit(&video->state, XQC_VIDEO_TRANSMITTING,
                          memory_order_release);
}

static void
xqc_player_rollback_failed_chunk_send(xqc_video_ctx_t *video, int chunk_index)
{
    xqc_video_chunk_free(video, (uint32_t)chunk_index);
    video->trans_index = chunk_index;
    atomic_store_explicit(&video->state, XQC_VIDEO_PAUSING,
                          memory_order_release);
}

static xplayer_return_code_t
xqc_player_chunk_send(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) {
        LOGE("Chunk", "xplayer is NULL");
        return XPLAYER_ERROR;
    }

    xqc_request_state_t selected_req;
    if (xqc_player_take_first_pausing_request(xplayer, &selected_req) < 0) {
        LOGD("XPlayer", "No assigned PAUSING request ready to send");
        return XPLAYER_BREAK;
    }
    xqc_player_apply_locked_abr_decision(xplayer, &selected_req);

    int video_index = selected_req.video_index;
    xqc_video_ctx_t *video = xplayer->videos[video_index];
    if (!video) {
        LOGE("Chunk", "video is NULL (v=%d)", video_index);
        return XPLAYER_ERROR;
    }

    int abr_rep_index = selected_req.rep_index;
    if (!xplayer->abr || abr_rep_index < 0
        || abr_rep_index >= xplayer->abr->bitrate_nums) {
        LOGE("Chunk", "bad selected ABR action: v=%d c=%d action=%d",
             video_index, selected_req.chunk_index, abr_rep_index);
        return XPLAYER_ERROR;
    }
    int rep_index = xqc_abr_action_to_video_rep(
        xplayer, video_index, abr_rep_index);
    selected_req.rep_index = rep_index;
    int chunk_index = selected_req.chunk_index;
    xqc_video_state_t state_before_send =
        atomic_load_explicit(&video->state, memory_order_acquire);
    int pipeline_send =
        state_before_send == XQC_VIDEO_TRANSMITTING
        && xqc_player_amphi_video_pipeline_ready(xplayer, video);

    xplayer_return_code_t ret =
        xqc_player_validate_selected_request(xplayer, video, &selected_req);
    if (ret != XPLAYER_OK) {
        return ret;
    }

    xqc_player_log_bitrate_switch(xplayer, video, abr_rep_index);

    xqc_mpd_representation_t *rep = NULL;
    const char *range = NULL;
    ret = xqc_player_prepare_chunk_storage(
        xplayer, video, video_index, chunk_index, rep_index, &rep, &range);
    if (ret != XPLAYER_OK) return ret;
    video->chunks[chunk_index]->abr_rep_index = abr_rep_index;

    char url[URL_LEN] = {0};
    if (xqc_player_build_chunk_url(xplayer, video_index, rep, url)
        != XPLAYER_OK) {
        xqc_video_chunk_free(video, (uint32_t)chunk_index);
        return XPLAYER_ERROR;
    }

    xqc_player_mark_chunk_transmitting(video, chunk_index);

    char video_header[16] = {0};
    char chunk_header[16] = {0};
    char expected_time_header[32] = {0};
    xqc_downloader_header_t builtin_headers[4];
    size_t header_cnt = 0;
    builtin_headers[header_cnt++] =
        (xqc_downloader_header_t){ "range", range };

    size_t expected_bw_bps;
    uint64_t expected_time_us = xqc_player_expected_transmission_time_us(
        xplayer, video->chunks[chunk_index], &expected_bw_bps);
    snprintf(expected_time_header, sizeof(expected_time_header), "%" PRIu64,
             expected_time_us);
    builtin_headers[header_cnt++] = (xqc_downloader_header_t){
        "x-chorus-expected-time-us", expected_time_header
    };

    if (xqc_player_uses_amphi(xplayer)) {
        snprintf(video_header, sizeof(video_header), "%d", video_index);
        snprintf(chunk_header, sizeof(chunk_header), "%d", chunk_index);
        builtin_headers[header_cnt++] =
            (xqc_downloader_header_t){ "x-amphi-video-index", video_header };
        builtin_headers[header_cnt++] =
            (xqc_downloader_header_t){ "x-amphi-chunk-index", chunk_header };
    }

    xqc_downloader_header_t *headers = NULL;
    size_t all_header_cnt = 0;
    if (xqc_player_build_request_headers(
            xplayer, video_index, builtin_headers, header_cnt,
            &headers, &all_header_cnt) < 0) {
        xqc_player_rollback_failed_chunk_send(video, chunk_index);
        return XPLAYER_ERROR;
    }

    xqc_downloader_request_t chunk_req;
    xqc_player_fill_chunk_request(&chunk_req, url, headers, all_header_cnt,
                                  video_index, chunk_index, rep_index);

    xqc_player_transfer_begin_request(xplayer, &chunk_req);

    LOGI("XPlayer",
         "Next request: Video=%d Chunk=%d Action=%d LocalRep=%d "
         "Bitrate=%.3fMbps",
         video_index, chunk_index, abr_rep_index, rep_index,
         xqc_abr_video_rep_bitrate_kbps(xplayer, video_index, rep_index)
             / 1000.0);

    video->bitrates[chunk_index] = rep_index;
    int was_idle = atomic_load_explicit(&xplayer->idle_start_ts,
                                        memory_order_acquire) != 0;
    if (was_idle && xplayer->abr) {
        xqc_abr_bw_sample_reset(&xplayer->abr->bw_estimator, xplayer_now_usec());
    }
    if (xqc_downloader_send(xplayer->downloader, &chunk_req,
                            &video->stream_id) < 0)
    {
        LOGE("XPlayer", "Downloader send failed");
        xqc_player_transfer_abort_request(xplayer, &chunk_req, -1);
        free(headers);
        xqc_player_rollback_failed_chunk_send(video, chunk_index);
        return XPLAYER_ERROR;
    }
    free(headers);
    if (xqc_player_send_companion_audio(
            xplayer, video_index, chunk_index, rep) < 0) {
        /* The video request is already valid and remains the scheduler's sole
         * decision. Surface the companion failure through Store/Media3 logs
         * without rolling back or mutating the video queue. */
        LOGE("Audio", "companion request unavailable: video=%d chunk=%d",
             video_index, chunk_index);
    }
    if (pipeline_send) {
        xqc_player_amphi_mark_pipeline_consumed(xplayer, video);
    }

    atomic_fetch_add_explicit(&xplayer->active_request_epoch, 1,
                              memory_order_acq_rel);
    xqc_player_idle_end(xplayer);
    return XPLAYER_OK;
}
void
xqc_player_set_transfer_observer(
    xqc_player_ctx_t *xplayer,
    const xqc_player_transfer_observer_t *observer)
{
    if (!xplayer) return;
    if (observer) {
        xplayer->transfer_observer = *observer;
    } else {
        memset(&xplayer->transfer_observer, 0,
               sizeof(xplayer->transfer_observer));
    }
}

int
xqc_player_build_request_headers(
    const xqc_player_ctx_t *xplayer, int video_index,
    const xqc_downloader_header_t *builtin_headers, size_t builtin_count,
    xqc_downloader_header_t **out_headers, size_t *out_count)
{
    if (!out_headers || !out_count || (builtin_count && !builtin_headers)) {
        return -1;
    }
    *out_headers = NULL;
    *out_count = 0;
    size_t source_count = 0;
    const xqc_player_http_header_t *source_headers = NULL;
    if (xplayer && video_index >= 0 && video_index < VIDEO_SIZE) {
        int source_index = (size_t)video_index < xplayer->source_count
            ? video_index : 0;
        source_count = xplayer->source_header_counts[source_index];
        source_headers = xplayer->source_headers[source_index];
    }
    if (source_count > SIZE_MAX - builtin_count
        || (source_count && !source_headers)) return -1;
    size_t count = builtin_count + source_count;
    if (count == 0) return 0;
    xqc_downloader_header_t *headers =
        (xqc_downloader_header_t *)calloc(count, sizeof(*headers));
    if (!headers) return -1;
    for (size_t i = 0; i < builtin_count; ++i) headers[i] = builtin_headers[i];
    for (size_t i = 0; i < source_count; ++i) {
        headers[builtin_count + i].name = source_headers[i].name;
        headers[builtin_count + i].value = source_headers[i].value;
    }
    *out_headers = headers;
    *out_count = count;
    return 0;
}

static void
xqc_player_request_range(const xqc_downloader_request_t *request,
                         int64_t *start, int64_t *length)
{
    *start = 0;
    *length = -1;
    if (!request || !request->headers) return;

    for (size_t i = 0; i < request->headers_count; ++i) {
        const xqc_downloader_header_t *header = &request->headers[i];
        if (!header->name || !header->value
            || strcasecmp(header->name, "range") != 0) {
            continue;
        }

        uint64_t first = 0;
        uint64_t last = 0;
        if (sscanf(header->value, "bytes=%" SCNu64 "-%" SCNu64,
                   &first, &last) == 2
            && last >= first && first <= INT64_MAX
            && last - first < (uint64_t)INT64_MAX) {
            *start = (int64_t)first;
            *length = (int64_t)(last - first + 1);
        }
        return;
    }
}

void
xqc_player_transfer_begin_request(xqc_player_ctx_t *xplayer,
                                   xqc_downloader_request_t *request)
{
    if (!xplayer || !request || request->user_tag
        || !xplayer->transfer_observer.begin) {
        return;
    }

    xqc_player_transfer_info_t info;
    memset(&info, 0, sizeof(info));
    info.video_index = request->video_index;
    info.chunk_index = request->chunk_index;
    info.representation_index = request->rep_index;
    info.uri = request->url;
    info.range_length = -1;

    if (request->request_type == MPD_FILE) {
        info.kind = XQC_PLAYER_TRANSFER_MANIFEST;
        info.chunk_index = -1;
        info.representation_index = -1;
    } else if (request->request_type == VIDEO_INIT) {
        info.kind = XQC_PLAYER_TRANSFER_INITIALIZATION;
        info.chunk_index = -1;
    } else if (request->request_type == AUDIO_INIT) {
        info.kind = XQC_PLAYER_TRANSFER_AUDIO_INITIALIZATION;
        info.chunk_index = -1;
    } else if (request->request_type == AUDIO_CHUNK) {
        info.kind = XQC_PLAYER_TRANSFER_AUDIO_MEDIA;
    } else {
        info.kind = XQC_PLAYER_TRANSFER_MEDIA;
    }

    if (info.video_index >= 0 && info.video_index < VIDEO_SIZE) {
        info.visit_epoch = atomic_load_explicit(
            &xplayer->visit_epochs[info.video_index], memory_order_acquire);
    }
    xqc_player_request_range(request, &info.range_start, &info.range_length);

    xqc_mpd_ctx_t *mpd =
        xqc_player_mpd_for_video(xplayer, info.video_index);
    xqc_mpd_adaptation_set_t *aset =
        request->request_type == AUDIO_INIT
            || request->request_type == AUDIO_CHUNK
        ? xqc_mpd_audio_adaptation_set(mpd)
        : xqc_mpd_video_adaptation_set(mpd);
    if (aset && info.representation_index >= 0
        && info.representation_index < aset->representation_count) {
        info.representation_id =
            aset->representations[info.representation_index].id;
    }

    request->user_tag = xplayer->transfer_observer.begin(
        xplayer->transfer_observer.opaque, &info);
    if (!request->user_tag) {
        request->user_tag = XQC_PLAYER_TRANSFER_DISABLED;
    }
}

void
xqc_player_transfer_abort_request(xqc_player_ctx_t *xplayer,
                                   xqc_downloader_request_t *request,
                                   int error_code)
{
    if (!xplayer || !request || !request->user_tag
        || request->user_tag == XQC_PLAYER_TRANSFER_DISABLED
        || !xplayer->transfer_observer.complete) {
        return;
    }
    xplayer->transfer_observer.complete(xplayer->transfer_observer.opaque,
                                        request->user_tag, error_code, 0);
    request->user_tag = XQC_PLAYER_TRANSFER_DISABLED;
}
