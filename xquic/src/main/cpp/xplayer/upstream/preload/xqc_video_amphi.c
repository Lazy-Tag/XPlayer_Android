#include "xqc_video_amphi.h"

#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xqc_request_queue.h"
#include "xqc_smdp_config.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>

static int
xqc_amphi_clamp_k(const xqc_player_ctx_t *player)
{
    int k = player ? player->config.smdp_k : XQC_SMDP_DEFAULT_K;
    if (k < XQC_SMDP_MIN_K) k = XQC_SMDP_MIN_K;
    if (k > XQC_SMDP_MAX_K) k = XQC_SMDP_MAX_K;
    return k;
}

static void
xqc_request_queue_clear(xqc_request_queue_t *q)
{
    if (!q) return;
    q->head = 0;
    q->tail = 0;
    q->size = 0;
}

static double
xqc_amphi_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > 1e-9) || !isfinite(dur)) dur = XPLAYER_DURATION;
    if (!(dur > 1e-9) || !isfinite(dur)) dur = 1.0;
    return dur;
}

static double
xqc_amphi_chunk_play_prob(const xqc_player_ctx_t *player,
                          int vid,
                          int chunk,
                          double chunk_dur)
{
    if (!player || vid < 0 || vid >= VIDEO_SIZE) return 1.0;
    if (chunk < 0) return 1.0;
    if (!(chunk_dur > 1e-9)) chunk_dur = 1.0;

    xqc_video_ctx_t *video = player->videos[vid];
    if (!video) return 1.0;

    const xqc_switch_model_t *model =
        video->smdp_switch_model ? video->smdp_switch_model
                                 : video->switch_model;
    if (!model) return 1.0;

    double chunk_start_s = (double)chunk * chunk_dur;
    if (chunk_start_s < 0.0) chunk_start_s = 0.0;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    double p = 1.0;
    if (vid == curr) {
        double ts = video->wall_ts;
        if (!isfinite(ts) || ts < 0.0) ts = 0.0;
        p = chunk_start_s <= ts + 1e-12
            ? 1.0
            : xqc_switch_model_cond_survival(model, chunk_start_s, ts);
    } else {
        p = xqc_switch_model_cond_survival(model, chunk_start_s, 0.0);
    }

    if (!isfinite(p) || p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    return p;
}

static int
xqc_amphi_request_allowed(const xqc_player_ctx_t *player,
                          const xqc_video_ctx_t *video,
                          int vid,
                          int chunk)
{
    if (!player || !video) return 0;

    int forced_video = atomic_load_explicit(
        &player->user_ops_forced_video, memory_order_acquire) - 1;
    int curr = atomic_load_explicit(&player->curr_index,
                                    memory_order_acquire);
    if (player->config.enable_user_ops
        && forced_video == vid && curr == vid)
    {
        return 1;
    }

#if XQC_SMDP_ENABLE_IDLE_PERIOD
    double dur = xqc_amphi_chunk_duration_s(player);
    double min_prob = player->config.amphi_min_play_prob;
    if (min_prob > 0.0 && isfinite(min_prob)) {
        double play_prob = xqc_amphi_chunk_play_prob(player, vid, chunk, dur);
        if (play_prob + 1e-12 < min_prob) {
            return 0;
        }
    }
#else
    (void)vid;
    (void)chunk;
#endif

    return 1;
}

static int
xqc_amphi_video_pipeline_ready(const xqc_video_ctx_t *video)
{
    if (!video || !video->chunks) return 0;

    int inflight = xqc_video_get_inflight_chunk_index(video);
    if (inflight < 0 || inflight >= video->chunk_count) return 0;
    if (!video->chunks[inflight]) return 0;

    return atomic_load_explicit(&video->chunks[inflight]->pipeline_triggered,
                                memory_order_acquire) == 1;
}

static int
xqc_amphi_enqueue_next_chunk(xqc_player_ctx_t *player, int vid)
{
    if (!player || vid < 0 || vid >= xqc_player_download_video_count(player)) {
        return 0;
    }

    xqc_video_ctx_t *video = player->videos[vid];
    if (!video) return 0;

    xqc_video_state_t state =
        atomic_load_explicit(&video->state, memory_order_acquire);
    if (state == XQC_VIDEO_TRANSMITTING) {
        if (!atomic_load_explicit(&player->first_chunk_completed,
                                  memory_order_acquire)
            || !xqc_amphi_video_pipeline_ready(video))
        {
            return 0;
        }
    } else if (state != XQC_VIDEO_PAUSING) {
        return 0;
    }

    int chunk = xqc_video_next_pending_chunk_index(video);
    if (chunk < 0 || chunk >= video->chunk_count) return 0;
    if (!xqc_amphi_request_allowed(player, video, vid, chunk)) return 0;

    double dur = xqc_amphi_chunk_duration_s(player);
    xqc_request_state_t req;
    memset(&req, 0, sizeof(req));
    req.video_index = vid;
    req.chunk_index = chunk;
    req.rep_index = -1;
    req.is_inflight = 0;
    req.duration = dur;
    req.play_prob = xqc_amphi_chunk_play_prob(player, vid, chunk, dur);

    return xqc_request_queue_enqueue(&player->request_queue, &req) == 0;
}

int
xqc_preload_select_amphi(xqc_player_ctx_t *player)
{
    if (!player || !player->request_queue.data) return -1;

    xqc_request_queue_clear(&player->request_queue);

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;
    int limit = xqc_player_download_video_count(player);
    if (curr >= limit) return -1;

    int k = xqc_amphi_clamp_k(player);
    int added = 0;
    int end = curr + k;
    if (end > limit) end = limit;
    for (int vid = curr; vid < end; ++vid) {
        added += xqc_amphi_enqueue_next_chunk(player, vid);
    }

    LOGD("Amphi", "request_queue generated: curr=%d K=%d end=%d size=%zu",
         curr, k, end, player->request_queue.size);

    return added > 0 ? added : -1;
}
