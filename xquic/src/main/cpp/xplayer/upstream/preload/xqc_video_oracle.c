#include "xqc_preload.h"

#include "xplayer_ctx.h"
#include "xplayer_log.h"
#include "xplayer_util.h"
#include "xqc_abr_util.h"
#include "xqc_request_queue.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>

static void
xqc_oracle_queue_clear(xqc_request_queue_t *q)
{
    if (!q) return;
    q->head = 0;
    q->tail = 0;
    q->size = 0;
}

static double
xqc_oracle_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > 1e-9) || !isfinite(dur)) dur = XPLAYER_DURATION;
    if (!(dur > 1e-9) || !isfinite(dur)) dur = 1.0;
    return dur;
}

static double
xqc_oracle_video_duration_s(const xqc_video_ctx_t *video, double chunk_dur)
{
    if (!video || video->chunk_count <= 0) return 0.0;
    return (double)video->chunk_count * chunk_dur;
}

static double
xqc_oracle_leave_time_s(const xqc_video_ctx_t *video, double video_dur)
{
    if (!video) return video_dur;

    double t = video_dur;
    if (video->switch_model
        && isfinite(video->switch_model->t_switch)
        && video->switch_model->t_switch >= 0.0)
    {
        t = video->switch_model->t_switch;
    }

    if (!isfinite(t) || t < 0.0) t = 0.0;
    if (video_dur > 0.0 && t > video_dur) t = video_dur;
    return t;
}

static int
xqc_oracle_enqueue_chunk(xqc_player_ctx_t *player,
                         int video_index,
                         int chunk_index,
                         double chunk_dur)
{
    if (!player || video_index < 0
        || video_index >= xqc_player_download_video_count(player))
    {
        return -1;
    }

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video || chunk_index < 0 || chunk_index >= video->chunk_count) {
        return -1;
    }

    xqc_request_state_t req;
    memset(&req, 0, sizeof(req));
    req.video_index = video_index;
    req.chunk_index = chunk_index;
    req.rep_index = -1;
    req.duration = chunk_dur;
    req.play_prob = 1.0;

    if (xqc_chunk_state_is_inflight(
            xqc_video_get_chunk_state(video, chunk_index)))
    {
        req.is_inflight = 1;
        if (video->chunks && video->chunks[chunk_index]) {
            req.rep_index = video->chunks[chunk_index]->abr_rep_index;
        } else if (video->bitrates) {
            req.rep_index = xqc_abr_video_rep_to_action(
                player, video_index, video->bitrates[chunk_index]);
        }
        if (video->chunks && video->chunks[chunk_index]
            && video->chunks[chunk_index]->request_size
                   > video->chunks[chunk_index]->recv_size)
        {
            req.request_size = video->chunks[chunk_index]->request_size
                             - video->chunks[chunk_index]->recv_size;
        }
    }

    return xqc_request_queue_enqueue(&player->request_queue, &req);
}

int
xqc_preload_select_oracle(xqc_player_ctx_t *player)
{
    if (!player || !player->request_queue.data) return -1;

    xqc_request_queue_t *q = &player->request_queue;
    xqc_oracle_queue_clear(q);

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;

    int limit = xqc_player_download_video_count(player);
    if (curr >= limit) return -1;

    double chunk_dur = xqc_oracle_chunk_duration_s(player);
    int pushed = 0;

    for (int v = curr; v < limit && q->size < q->capacity; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        xqc_video_state_t state =
            atomic_load_explicit(&video->state, memory_order_acquire);
        if (state == XQC_VIDEO_FINISH) continue;

        double video_dur = xqc_oracle_video_duration_s(video, chunk_dur);
        if (!(video_dur > 0.0)) continue;

        double start_ts = (v == curr) ? video->wall_ts : 0.0;
        if (!isfinite(start_ts) || start_ts < 0.0) start_ts = 0.0;
        if (start_ts > video_dur) start_ts = video_dur;

        double leave_ts = xqc_oracle_leave_time_s(video, video_dur);
        if (leave_ts <= start_ts + 1e-9) continue;

        int next = xqc_video_next_pending_chunk_index(video);
        if (next < 0) next = 0;

        for (int c = next; c < video->chunk_count && q->size < q->capacity; ++c) {
            double chunk_start = (double)c * chunk_dur;
            if (chunk_start >= leave_ts - 1e-9) break;

            if (xqc_oracle_enqueue_chunk(player, v, c, chunk_dur) == 0) {
                pushed++;
            } else {
                break;
            }
        }
    }

    LOGD("Oracle", "request_queue generated: size=%zu", q->size);
    return pushed > 0 ? pushed : -1;
}
