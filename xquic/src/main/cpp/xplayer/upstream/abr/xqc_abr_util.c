#include "xqc_abr_util.h"

#include "xplayer_config.h"
#include "xqc_abr_common.h"
#include "xplayer_ctx.h"
#include "xplayer_init.h"
#include "xplayer_util.h"
#include "xqc_mpd.h"
#include "xqc_mp4_frag.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ABR_UTIL_EPS 1e-9
#define XQC_ABR_START_DIST_MAX_BINS 8192

typedef struct xqc_abr_vmaf_ladder_s {
    double mbps;
    double vmaf;
} xqc_abr_vmaf_ladder_t;

static const xqc_abr_vmaf_ladder_t xqc_abr_default_vmaf_ladder[] = {
    {0.300, 43.0},
    {0.750, 63.0},
    {1.200, 72.0},
    {1.850, 82.0},
    {2.850, 90.0},
    {4.300, 95.0},
};

static const double xqc_abr_action_bitrates_kbps[
    XPLAYER_ABR_ACTION_COUNT] = {
    300.0, 750.0, 1200.0, 1850.0, 2850.0, 4300.0,
};

void
xqc_abr_init_action_ladder(xqc_abr_ctx_t *abr)
{
    if (!abr) return;
    memset(abr->bitrates, 0, sizeof(abr->bitrates));
    memcpy(abr->bitrates, xqc_abr_action_bitrates_kbps,
           sizeof(xqc_abr_action_bitrates_kbps));
    abr->bitrate_nums = XPLAYER_ABR_ACTION_COUNT;
}

int
xqc_abr_clamp_rep_index(int rep_index, int rates_count)
{
    if (rates_count <= 0) return 0;
    if (rep_index < 0) return 0;
    if (rep_index >= rates_count) return rates_count - 1;
    return rep_index;
}

static int
xqc_abr_action_count(const xqc_player_ctx_t *player)
{
    int n = player && player->abr ? player->abr->bitrate_nums : 0;
    if (n <= 0) n = XPLAYER_ABR_ACTION_COUNT;
    if (n > MAX_BITRATES) n = MAX_BITRATES;
    return n;
}

int
xqc_abr_video_rep_count(const xqc_player_ctx_t *player, int video_index)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return 0;
    const xqc_video_ctx_t *video = player->videos[video_index];
    return video && video->rep_count > 0 ? video->rep_count : 0;
}

int
xqc_abr_action_to_video_rep(const xqc_player_ctx_t *player,
                            int video_index,
                            int action_index)
{
    int actions = xqc_abr_action_count(player);
    int reps = xqc_abr_video_rep_count(player, video_index);
    action_index = xqc_abr_clamp_rep_index(action_index, actions);
    /* Legacy/in-memory fixtures that predate per-video metadata model one
     * representation per ABR action. Production videos always set rep_count
     * during metadata initialization. */
    if (reps <= 0) return action_index;
    if (reps == 1 || actions <= 1) return 0;
    /* Integer round(action * (reps - 1) / (actions - 1)). */
    int numerator = action_index * (reps - 1) + (actions - 1) / 2;
    return xqc_abr_clamp_rep_index(numerator / (actions - 1), reps);
}

int
xqc_abr_video_rep_to_action(const xqc_player_ctx_t *player,
                            int video_index,
                            int rep_index)
{
    int actions = xqc_abr_action_count(player);
    int reps = xqc_abr_video_rep_count(player, video_index);
    if (reps <= 0) return xqc_abr_clamp_rep_index(rep_index, actions);
    if (actions <= 1 || reps == 1) return 0;
    rep_index = xqc_abr_clamp_rep_index(rep_index, reps);
    int numerator = rep_index * (actions - 1) + (reps - 1) / 2;
    return xqc_abr_clamp_rep_index(numerator / (reps - 1), actions);
}

double
xqc_abr_video_rep_bitrate_kbps(const xqc_player_ctx_t *player,
                               int video_index,
                               int rep_index)
{
    int reps = xqc_abr_video_rep_count(player, video_index);
    if (reps <= 0) {
        if (player && player->abr && player->abr->bitrate_nums > 0) {
            return player->abr->bitrates[xqc_abr_clamp_rep_index(
                rep_index, player->abr->bitrate_nums)];
        }
        return 0.0;
    }
    rep_index = xqc_abr_clamp_rep_index(rep_index, reps);

    const xqc_video_ctx_t *video = player->videos[video_index];
    if (video && rep_index < XPLAYER_MAX_VIDEO_REPRESENTATIONS
        && video->rep_bitrates_kbps[rep_index] > 0.0)
    {
        return video->rep_bitrates_kbps[rep_index];
    }

    /* Host fixtures created before variable ladders may only initialize the
     * action ladder. Preserve their homogeneous semantics as a fallback. */
    if (player->abr && player->abr->bitrate_nums > 0) {
        int action = xqc_abr_video_rep_to_action(
            player, video_index, rep_index);
        return player->abr->bitrates[action];
    }
    return 0.0;
}

double
xqc_abr_video_action_bitrate_kbps(const xqc_player_ctx_t *player,
                                  int video_index,
                                  int action_index)
{
    return xqc_abr_video_rep_bitrate_kbps(
        player, video_index,
        xqc_abr_action_to_video_rep(player, video_index, action_index));
}

size_t
xqc_abr_video_rep_chunk_bytes(const xqc_player_ctx_t *player,
                              int video_index,
                              int chunk_index,
                              int rep_index,
                              double chunk_duration_s)
{
    int reps = xqc_abr_video_rep_count(player, video_index);
    int local_rep = xqc_abr_clamp_rep_index(rep_index, reps);
    const xqc_mpd_adaptation_set_t *aset =
        xqc_mpd_video_adaptation_set_const(
            xqc_player_mpd_for_video(player, video_index));
    if (aset && local_rep >= 0 && local_rep < aset->representation_count) {
        const xqc_mpd_representation_t *rep =
            &aset->representations[local_rep];
        if (rep->ranges.chunks && chunk_index >= 0
            && (size_t)chunk_index < rep->ranges.count)
        {
            size_t start = 0;
            size_t end = 0;
            if (sscanf(rep->ranges.chunks[chunk_index], "bytes=%zu-%zu",
                       &start, &end) == 2 && end >= start)
            {
                return end - start + 1;
            }
        }
    }
    return xqc_abr_estimate_chunk_bytes(
        xqc_abr_video_rep_bitrate_kbps(player, video_index, local_rep),
        chunk_duration_s);
}

size_t
xqc_abr_video_action_chunk_bytes(const xqc_player_ctx_t *player,
                                 int video_index,
                                 int chunk_index,
                                 int action_index,
                                 double chunk_duration_s)
{
    int local_rep = xqc_abr_action_to_video_rep(
        player, video_index, action_index);
    return xqc_abr_video_rep_chunk_bytes(
        player, video_index, chunk_index, local_rep, chunk_duration_s);
}

double
xqc_abr_player_max_media_bitrate_mbps(const xqc_player_ctx_t *player,
                                      double fallback_mbps)
{
    double maximum = 0.0;
    if (!player) return fallback_mbps > 0.0 ? fallback_mbps : 1.0;
    for (int video_index = 0; video_index < VIDEO_SIZE; ++video_index) {
        int reps = xqc_abr_video_rep_count(player, video_index);
        for (int rep = 0; rep < reps; ++rep) {
            double mbps = xqc_abr_video_rep_bitrate_kbps(
                player, video_index, rep) / 1000.0;
            if (mbps > maximum) maximum = mbps;
        }
    }
    return maximum > 0.0
        ? maximum : (fallback_mbps > 0.0 ? fallback_mbps : 1.0);
}

double
xqc_abr_player_min_media_bitrate_mbps(const xqc_player_ctx_t *player,
                                      double fallback_mbps)
{
    double minimum = 0.0;
    if (!player) return fallback_mbps > 0.0 ? fallback_mbps : 1.0;
    for (int video = 0; video < VIDEO_SIZE; ++video) {
        int reps = xqc_abr_video_rep_count(player, video);
        for (int rep = 0; rep < reps; ++rep) {
            double mbps = xqc_abr_video_rep_bitrate_kbps(
                player, video, rep) / 1000.0;
            if (mbps > 0.0 && (minimum <= 0.0 || mbps < minimum)) {
                minimum = mbps;
            }
        }
    }
    return minimum > 0.0
        ? minimum : (fallback_mbps > 0.0 ? fallback_mbps : 1.0);
}

double
xqc_abr_video_max_bitrate_mbps(const xqc_player_ctx_t *player,
                               int video_index,
                               double fallback_mbps)
{
    double maximum = 0.0;
    int reps = xqc_abr_video_rep_count(player, video_index);
    for (int rep = 0; rep < reps; ++rep) {
        double mbps = xqc_abr_video_rep_bitrate_kbps(
            player, video_index, rep) / 1000.0;
        if (mbps > maximum) maximum = mbps;
    }
    return maximum > 0.0
        ? maximum : (fallback_mbps > 0.0 ? fallback_mbps : 1.0);
}

size_t
xqc_abr_estimate_chunk_bytes(double br_kbps, double chunk_duration_s)
{
    if (!(br_kbps > 0.0) || !(chunk_duration_s > 0.0)) return 0;

    double bytes_d = (br_kbps * 1000.0) * chunk_duration_s / 8.0;
    if (!(bytes_d > 0.0)) return 0;
    if (bytes_d > (double)SIZE_MAX) return SIZE_MAX;
    return (size_t)(bytes_d + 0.5);
}

double
xqc_abr_bitrate_reward_mbps(double bitrate_mbps, double media_duration_s)
{
    if (!isfinite(bitrate_mbps) || bitrate_mbps <= 0.0
        || !isfinite(media_duration_s) || media_duration_s <= 0.0)
    {
        return 0.0;
    }

    double norm_duration_s = (double)XQC_NORM_DURATION;
    if (!isfinite(norm_duration_s) || norm_duration_s <= ABR_UTIL_EPS) {
        norm_duration_s = 1.0;
    }
    /* XQC_NORM_DURATION is the common QoE reporting unit, not the
     * runtime chunk duration. */
    return bitrate_mbps * media_duration_s / norm_duration_s;
}

double
xqc_abr_switch_penalty_mbps(double bitrate_delta_mbps)
{
    if (!isfinite(bitrate_delta_mbps)) return 0.0;
    return fabs(bitrate_delta_mbps);
}

double
xqc_abr_first_frame_duration_with_fps_s(double chunk_duration_s,
                                        double frame_rate)
{
    if (!(chunk_duration_s > ABR_UTIL_EPS)) chunk_duration_s = XPLAYER_DURATION;
    if (!(chunk_duration_s > ABR_UTIL_EPS)) chunk_duration_s = 1.0;
    if (!(frame_rate > ABR_UTIL_EPS) || !isfinite(frame_rate)) {
        frame_rate = XQC_VIDEO_DEFAULT_FPS;
    }

    double ff = 1.0 / frame_rate;
    if (!(ff > ABR_UTIL_EPS) || !isfinite(ff)) ff = chunk_duration_s;
    if (ff > chunk_duration_s) ff = chunk_duration_s;
    return ff;
}

double
xqc_abr_first_frame_duration_s(double chunk_duration_s)
{
    return xqc_abr_first_frame_duration_with_fps_s(
        chunk_duration_s, XQC_VIDEO_DEFAULT_FPS);
}

double
xqc_abr_first_frame_bits_with_fps(double total_bits,
                                  double chunk_duration_s,
                                  double frame_rate)
{
    if (!(total_bits > 0.0)) return 0.0;
    if (!(chunk_duration_s > ABR_UTIL_EPS)) chunk_duration_s = XPLAYER_DURATION;
    if (!(chunk_duration_s > ABR_UTIL_EPS)) chunk_duration_s = 1.0;

    double ff = xqc_abr_first_frame_duration_with_fps_s(
        chunk_duration_s, frame_rate);
    double frac = ff / chunk_duration_s;
    if (!isfinite(frac) || frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    return total_bits * frac;
}

double
xqc_abr_first_frame_bits(double total_bits, double chunk_duration_s)
{
    return xqc_abr_first_frame_bits_with_fps(
        total_bits, chunk_duration_s, XQC_VIDEO_DEFAULT_FPS);
}

double
xqc_abr_frame_visible_duration_s(double done_bits,
                                 double total_bits,
                                 double chunk_duration_s,
                                 double frame_duration_s,
                                 double first_frame_bits,
                                 double first_frame_duration_s)
{
    if (!(total_bits > ABR_UTIL_EPS) || !(chunk_duration_s > ABR_UTIL_EPS)) {
        return 0.0;
    }
    if (!isfinite(done_bits) || done_bits <= 0.0) return 0.0;
    if (done_bits >= total_bits - ABR_UTIL_EPS) return chunk_duration_s;

    if (!(frame_duration_s > ABR_UTIL_EPS) || !isfinite(frame_duration_s)) {
        frame_duration_s = xqc_abr_first_frame_duration_s(chunk_duration_s);
    }
    if (frame_duration_s > chunk_duration_s) frame_duration_s = chunk_duration_s;

    double visible = 0.0;
    int has_first_frame_model =
        first_frame_bits > ABR_UTIL_EPS
        && first_frame_bits < total_bits - ABR_UTIL_EPS
        && first_frame_duration_s > ABR_UTIL_EPS
        && first_frame_duration_s < chunk_duration_s - ABR_UTIL_EPS;

    if (has_first_frame_model) {
        if (done_bits + ABR_UTIL_EPS < first_frame_bits) {
            return 0.0;
        }

        double rest_bits = total_bits - first_frame_bits;
        double rest_dur = chunk_duration_s - first_frame_duration_s;
        double rest_done = done_bits - first_frame_bits;
        if (rest_done < 0.0) rest_done = 0.0;

        double rest_visible = rest_done / rest_bits * rest_dur;
        rest_visible = floor((rest_visible + ABR_UTIL_EPS)
                             / frame_duration_s) * frame_duration_s;
        if (rest_visible < 0.0) rest_visible = 0.0;
        if (rest_visible > rest_dur) rest_visible = rest_dur;
        visible = first_frame_duration_s + rest_visible;

    } else {
        visible = done_bits / total_bits * chunk_duration_s;
        visible = floor((visible + ABR_UTIL_EPS) / frame_duration_s)
                  * frame_duration_s;
    }

    if (!isfinite(visible) || visible < 0.0) visible = 0.0;
    if (visible > chunk_duration_s) visible = chunk_duration_s;
    return visible;
}

double
xqc_abr_chunk_visible_duration_s(double done_bits,
                                 double total_bits,
                                 double chunk_duration_s)
{
    if (!(total_bits > ABR_UTIL_EPS) || !(chunk_duration_s > ABR_UTIL_EPS)) {
        return 0.0;
    }
    if (!isfinite(done_bits) || done_bits <= 0.0) return 0.0;
    if (done_bits >= total_bits - ABR_UTIL_EPS) return chunk_duration_s;

    double visible = done_bits / total_bits * chunk_duration_s;
    if (!isfinite(visible) || visible < 0.0) visible = 0.0;
    if (visible > chunk_duration_s) visible = chunk_duration_s;
    return visible;
}

int
xqc_abr_mpc_horizon_for_duration(double chunk_duration_s, int max_horizon)
{
    if (max_horizon <= 0) return 0;
    (void)chunk_duration_s;
    return max_horizon;
}

double
xqc_abr_mpc_qoe_media_duration_s(double evaluated_media_s,
                                 double chunk_duration_s)
{
    if (!(chunk_duration_s > ABR_UTIL_EPS)
        || !isfinite(chunk_duration_s))
    {
        return 0.0;
    }

    (void)evaluated_media_s;
    return chunk_duration_s;
}

int
xqc_abr_mpc_queue_sim_len(const xqc_request_queue_t *q,
                          double chunk_duration_s,
                          int max_horizon)
{
    if (!q || !q->data || q->capacity == 0 || q->size == 0) return 0;

    int pending_limit =
        xqc_abr_mpc_horizon_for_duration(chunk_duration_s, max_horizon);
    if (pending_limit <= 0) return 0;

    int pending = 0;
    int n = 0;
    for (; (size_t)n < q->size; ++n) {
        size_t idx = (q->head + (size_t)n) % q->capacity;
        const xqc_request_state_t *req = &q->data[idx];
        if (!req->is_inflight && ++pending >= pending_limit) {
            n++;
            break;
        }
    }

    return n;
}

double
xqc_abr_mpc_next_buffer_checkpoint_s(
    double downloaded_media_s,
    double chunk_duration_s,
    double *commit_buffer_s)
{
    if (commit_buffer_s) *commit_buffer_s = 0.0;
    if (!(chunk_duration_s > ABR_UTIL_EPS)
        || !isfinite(chunk_duration_s))
    {
        return downloaded_media_s;
    }

    double downloaded_s = isfinite(downloaded_media_s)
        ? downloaded_media_s : 0.0;
    if (downloaded_s < 0.0) downloaded_s = 0.0;
    if (downloaded_s > chunk_duration_s) {
        downloaded_s = chunk_duration_s;
    }

    double interval_s = XQC_MPC_BUFFER_COMMIT_INTERVAL_S;
    if (!(interval_s > ABR_UTIL_EPS) || !isfinite(interval_s)) {
        if (commit_buffer_s) *commit_buffer_s = chunk_duration_s - downloaded_s;
        return chunk_duration_s;
    }

    double next_s =
        (floor((downloaded_s + ABR_UTIL_EPS) / interval_s) + 1.0)
        * interval_s;
    if (next_s > chunk_duration_s - ABR_UTIL_EPS) {
        next_s = chunk_duration_s;
    }
    if (next_s <= downloaded_s + ABR_UTIL_EPS) {
        return downloaded_s;
    }

    if (commit_buffer_s) *commit_buffer_s = next_s - downloaded_s;
    return next_s;
}

double
xqc_abr_bits_for_visible_duration_s(double visible_duration_s,
                                    double total_bits,
                                    double chunk_duration_s,
                                    double first_frame_bits,
                                    double first_frame_duration_s)
{
    if (!(total_bits > ABR_UTIL_EPS) || !(chunk_duration_s > ABR_UTIL_EPS)) {
        return 0.0;
    }
    if (!isfinite(visible_duration_s) || visible_duration_s <= 0.0) {
        return 0.0;
    }
    if (visible_duration_s >= chunk_duration_s - ABR_UTIL_EPS) {
        return total_bits;
    }

    int has_first_frame_model =
        first_frame_bits > ABR_UTIL_EPS
        && first_frame_bits < total_bits - ABR_UTIL_EPS
        && first_frame_duration_s > ABR_UTIL_EPS
        && first_frame_duration_s < chunk_duration_s - ABR_UTIL_EPS;

    double bits = 0.0;
    if (has_first_frame_model) {
        if (visible_duration_s <= first_frame_duration_s + ABR_UTIL_EPS) {
            bits = first_frame_bits;
        } else {
            double rest_dur = chunk_duration_s - first_frame_duration_s;
            double rest_bits = total_bits - first_frame_bits;
            double rest_visible = visible_duration_s - first_frame_duration_s;
            bits = first_frame_bits + rest_bits * rest_visible / rest_dur;
        }
    } else {
        bits = total_bits * visible_duration_s / chunk_duration_s;
    }

    if (!isfinite(bits) || bits < 0.0) bits = 0.0;
    if (bits > total_bits) bits = total_bits;
    return bits;
}

size_t
xqc_abr_estimate_first_frame_bytes_with_fps(double br_kbps,
                                            double chunk_duration_s,
                                            double frame_rate)
{
    return xqc_abr_estimate_chunk_bytes(
        br_kbps,
        xqc_abr_first_frame_duration_with_fps_s(chunk_duration_s,
                                                frame_rate));
}

size_t
xqc_abr_estimate_first_frame_bytes(double br_kbps, double chunk_duration_s)
{
    return xqc_abr_estimate_first_frame_bytes_with_fps(
        br_kbps, chunk_duration_s, XQC_VIDEO_DEFAULT_FPS);
}

static double
xqc_abr_valid_frame_rate(double frame_rate)
{
    return (frame_rate > ABR_UTIL_EPS && isfinite(frame_rate))
           ? frame_rate : 0.0;
}

double
xqc_abr_frame_rate_for_video_action(const xqc_player_ctx_t *player,
                                    int video_index,
                                    int action_index)
{
    const xqc_mpd_adaptation_set_t *aset =
        player ? xqc_mpd_video_adaptation_set_const(
            xqc_player_mpd_for_video(player, video_index)) : NULL;
    if (!aset || !aset->representations || aset->representation_count <= 0) {
        return XQC_VIDEO_DEFAULT_FPS;
    }

    int rep_index = xqc_abr_action_to_video_rep(
        player, video_index, action_index);
    if (rep_index >= 0 && rep_index < aset->representation_count) {
        double frame_rate =
            xqc_abr_valid_frame_rate(aset->representations[rep_index].frame_rate);
        if (frame_rate > 0.0) return frame_rate;
    }

    for (int i = 0; i < aset->representation_count; ++i) {
        double frame_rate =
            xqc_abr_valid_frame_rate(aset->representations[i].frame_rate);
        if (frame_rate > 0.0) return frame_rate;
    }

    return XQC_VIDEO_DEFAULT_FPS;
}

double
xqc_abr_frame_rate_for_rep(const xqc_player_ctx_t *player, int rep_index)
{
    int video_index = player
        ? atomic_load_explicit(&player->curr_index, memory_order_acquire) : 0;
    if (video_index < 0 || video_index >= VIDEO_SIZE) video_index = 0;
    return xqc_abr_frame_rate_for_video_action(
        player, video_index, rep_index);
}

double
xqc_abr_frame_rate_for_request(const xqc_player_ctx_t *player,
                               const xqc_request_state_t *req)
{
    if (!player || !req) return XQC_VIDEO_DEFAULT_FPS;

    if (req->video_index >= 0 && req->video_index < VIDEO_SIZE) {
        xqc_video_ctx_t *video = player->videos[req->video_index];
        if (video && video->chunks
            && req->chunk_index >= 0
            && req->chunk_index < video->chunk_count)
        {
            xqc_chunk_t *chunk = video->chunks[req->chunk_index];
            if (chunk && chunk->rep) {
                double frame_rate =
                    xqc_abr_valid_frame_rate(chunk->rep->frame_rate);
                if (frame_rate > 0.0) return frame_rate;
            }
        }
    }

    return xqc_abr_frame_rate_for_video_action(
        player, req->video_index, req->rep_index);
}

static double
xqc_abr_actual_first_frame_duration_s(const xqc_chunk_t *chunk,
                                      double chunk_duration_s,
                                      double frame_rate)
{
    if (chunk && chunk->chunk_info && chunk->chunk_info->frame_count > 0) {
        double dur = chunk->chunk_info->frames[0].dur;
        if (dur > ABR_UTIL_EPS && isfinite(dur)) return dur;
    }
    return xqc_abr_first_frame_duration_with_fps_s(chunk_duration_s,
                                                   frame_rate);
}

void
xqc_abr_prepare_request_first_frame(const xqc_player_ctx_t *player,
                                    xqc_request_state_t *req)
{
    if (!req) return;

    req->first_frame_request_size = 0;
    req->first_frame_ready = 0;
    double frame_rate = xqc_abr_frame_rate_for_request(player, req);
    req->first_frame_duration =
        xqc_abr_first_frame_duration_with_fps_s(req->duration, frame_rate);

    if (req->chunk_index != 0) return;

    double dur = req->duration;
    if (!(dur > ABR_UTIL_EPS) && player) dur = player->duration;
    if (!(dur > ABR_UTIL_EPS)) dur = XPLAYER_DURATION;
    frame_rate = xqc_abr_frame_rate_for_request(player, req);
    req->first_frame_duration =
        xqc_abr_first_frame_duration_with_fps_s(dur, frame_rate);

    if (!player || req->video_index < 0 || req->video_index >= VIDEO_SIZE) {
        return;
    }

    xqc_video_ctx_t *video = player->videos[req->video_index];
    if (!video) return;

    if (xqc_video_chunk_first_frame_ready(video, req->chunk_index)) {
        req->first_frame_ready = 1;
        return;
    }

    xqc_chunk_t *chunk = NULL;
    if (video->chunks && req->chunk_index >= 0
        && req->chunk_index < video->chunk_count)
    {
        chunk = video->chunks[req->chunk_index];
    }

    if (chunk) {
        req->first_frame_duration =
            xqc_abr_actual_first_frame_duration_s(chunk, dur, frame_rate);

        size_t threshold = 0;
        if (chunk->chunk_info && chunk->chunk_info->first_frame_end > 0) {
            threshold = chunk->chunk_info->first_frame_end;
            if (threshold > chunk->request_size) threshold = chunk->request_size;
        } else if (chunk->request_size > 0) {
            double bits = xqc_abr_first_frame_bits_with_fps(
                8.0 * (double)chunk->request_size, dur, frame_rate);
            threshold = (size_t)(bits / 8.0 + 0.5);
            if (threshold > chunk->request_size) threshold = chunk->request_size;
        }

        if (threshold > 0) {
            if (chunk->recv_size >= threshold) {
                req->first_frame_ready = 1;
                req->first_frame_request_size = 0;
            } else {
                req->first_frame_request_size = threshold - chunk->recv_size;
            }
        }
        return;
    }

    if (player->abr && req->rep_index >= 0
        && req->rep_index < player->abr->bitrate_nums)
    {
        req->first_frame_request_size =
            xqc_abr_estimate_first_frame_bytes_with_fps(
                xqc_abr_video_action_bitrate_kbps(
                    player, req->video_index, req->rep_index),
                dur, frame_rate);
    }
}

void
xqc_abr_prepare_request_queue_first_frame(const xqc_player_ctx_t *player,
                                          xqc_request_queue_t *q)
{
    if (!q || !q->data || q->capacity == 0) return;

    for (size_t i = 0; i < q->size; ++i) {
        size_t idx = (q->head + i) % q->capacity;
        xqc_abr_prepare_request_first_frame(player, &q->data[idx]);
    }
}

double
xqc_abr_max_bitrate_mbps(const double *bitrates_kbps,
                         int rates_count,
                         double fallback_mbps)
{
    if (!(fallback_mbps > ABR_UTIL_EPS)) fallback_mbps = 1.0;
    if (!bitrates_kbps || rates_count <= 0) return fallback_mbps;

    double max_mbps = 0.0;
    for (int i = 0; i < rates_count; ++i) {
        if (bitrates_kbps[i] <= 0) continue;

        double mbps = bitrates_kbps[i] / 1000.0;
        if (mbps > max_mbps) {
            max_mbps = mbps;
        }
    }

    return max_mbps > ABR_UTIL_EPS ? max_mbps : fallback_mbps;
}

double
xqc_abr_vmaf_for_bitrate_mbps(double bitrate_mbps)
{
    const int n = (int)(sizeof(xqc_abr_default_vmaf_ladder)
                        / sizeof(xqc_abr_default_vmaf_ladder[0]));
    if (!(bitrate_mbps > ABR_UTIL_EPS) || !isfinite(bitrate_mbps)) {
        return xqc_abr_default_vmaf_ladder[0].vmaf;
    }

    if (bitrate_mbps <= xqc_abr_default_vmaf_ladder[0].mbps) {
        return xqc_abr_default_vmaf_ladder[0].vmaf;
    }

    for (int i = 1; i < n; ++i) {
        double lo_b = xqc_abr_default_vmaf_ladder[i - 1].mbps;
        double hi_b = xqc_abr_default_vmaf_ladder[i].mbps;
        double lo_v = xqc_abr_default_vmaf_ladder[i - 1].vmaf;
        double hi_v = xqc_abr_default_vmaf_ladder[i].vmaf;
        if (bitrate_mbps <= hi_b + 1e-6) {
            double span = hi_b - lo_b;
            if (!(span > ABR_UTIL_EPS)) return hi_v;
            double t = (bitrate_mbps - lo_b) / span;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            return lo_v + t * (hi_v - lo_v);
        }
    }

    return xqc_abr_default_vmaf_ladder[n - 1].vmaf;
}

double
xqc_abr_quality_for_rep(const double *bitrates_kbps,
                        int rates_count,
                        int rep_index)
{
    if (!bitrates_kbps || rates_count <= 0) {
        return xqc_abr_default_vmaf_ladder[0].vmaf;
    }

    int idx = xqc_abr_clamp_rep_index(rep_index, rates_count);
    return xqc_abr_vmaf_for_bitrate_mbps(bitrates_kbps[idx] / 1000.0);
}

int
xqc_abr_request_queue_head_rep_index(const xqc_request_queue_t *q)
{
    if (!q || !q->data || q->size == 0 || q->capacity == 0) return -1;
    return q->data[q->head].rep_index;
}

int
xqc_abr_request_queue_local_rep_counts(
    const xqc_player_ctx_t *player,
    const xqc_request_queue_t *q,
    int request_count,
    int *rep_counts,
    int rep_counts_capacity)
{
    if (!player || !q || !q->data || q->capacity == 0
        || request_count <= 0 || !rep_counts || rep_counts_capacity <= 0)
    {
        return 0;
    }

    if ((size_t)request_count > q->size) request_count = (int)q->size;
    int count = 0;
    for (int i = 0; i < request_count; ++i) {
        size_t index = (q->head + (size_t)i) % q->capacity;
        const xqc_request_state_t *request = &q->data[index];
        if (request->is_inflight) continue;
        if (count >= rep_counts_capacity) return -1;

        int rep_count = xqc_abr_video_rep_count(
            player, request->video_index);
        if (rep_count <= 0) return -1;
        rep_counts[count++] = rep_count;
    }
    return count;
}

void
xqc_abr_start_dist_free(xqc_abr_start_dist_t *dist)
{
    if (!dist) return;
    free(dist->pmf);
    free(dist->prefix_prob);
    free(dist->prefix_time);
    memset(dist, 0, sizeof(*dist));
}

static double
xqc_abr_start_dist_dt(double dt_s)
{
    return dt_s > ABR_UTIL_EPS ? dt_s : XQC_ABR_START_DIST_DT_S;
}

int
xqc_abr_start_dist_init_point(xqc_abr_start_dist_t *dist,
                              double time_s,
                              double dt_s)
{
    if (!dist) return 0;
    xqc_abr_start_dist_free(dist);
    dt_s = xqc_abr_start_dist_dt(dt_s);
    if (!isfinite(time_s) || time_s < 0.0) time_s = 0.0;

    int idx = (int)floor(time_s / dt_s);
    if (idx < 0) idx = 0;
    if (idx >= XQC_ABR_START_DIST_MAX_BINS) {
        idx = XQC_ABR_START_DIST_MAX_BINS - 1;
    }

    dist->pmf = (double *)calloc((size_t)idx + 1, sizeof(double));
    if (!dist->pmf) return 0;
    dist->pmf[idx] = 1.0;
    dist->dt_s = dt_s;
    dist->n = idx + 1;
    dist->mean_s = (double)idx * dt_s;
    return 1;
}

static double
xqc_abr_cond_leave_cdf(const xqc_switch_model_t *model,
                       double start_ts,
                       double cap_s,
                       double u_s)
{
    if (!(u_s > 0.0)) return 0.0;
    if (!(cap_s > ABR_UTIL_EPS) || u_s >= cap_s - 1e-12) return 1.0;
    if (!model) return 0.0;

    if (start_ts < 0.0) start_ts = 0.0;
    double base = xqc_switch_model_cdf(model, start_ts);
    double denom = 1.0 - base;
    if (!(denom > 1e-12)) return 1.0;

    double val = (xqc_switch_model_cdf(model, start_ts + u_s) - base) / denom;
    if (!isfinite(val) || val < 0.0) val = 0.0;
    if (val > 1.0) val = 1.0;
    return val;
}

static int
xqc_abr_build_leave_pmf(const xqc_switch_model_t *model,
                        double start_ts,
                        double cap_s,
                        double dt_s,
                        double **pmf_out,
                        int *n_out)
{
    if (pmf_out) *pmf_out = NULL;
    if (n_out) *n_out = 0;
    if (!pmf_out || !n_out) return 0;
    dt_s = xqc_abr_start_dist_dt(dt_s);
    if (!isfinite(cap_s) || cap_s <= ABR_UTIL_EPS || !model) {
        xqc_abr_start_dist_t point;
        memset(&point, 0, sizeof(point));
        if (!xqc_abr_start_dist_init_point(&point, fmax(0.0, cap_s), dt_s)) {
            return 0;
        }
        *pmf_out = point.pmf;
        *n_out = point.n;
        point.pmf = NULL;
        xqc_abr_start_dist_free(&point);
        return 1;
    }

    int bins = (int)ceil(cap_s / dt_s);
    if (bins < 1) bins = 1;
    if (bins > XQC_ABR_START_DIST_MAX_BINS) {
        bins = XQC_ABR_START_DIST_MAX_BINS;
    }

    double *pmf = (double *)calloc((size_t)bins, sizeof(double));
    if (!pmf) return 0;

    double prev = 0.0;
    double sum = 0.0;
    for (int i = 0; i < bins; ++i) {
        double hi = (double)(i + 1) * dt_s;
        double cdf = (i == bins - 1 || hi >= cap_s - 1e-12)
                   ? 1.0
                   : xqc_abr_cond_leave_cdf(model, start_ts, cap_s, hi);
        double mass = cdf - prev;
        if (!isfinite(mass) || mass < 0.0) mass = 0.0;
        pmf[i] = mass;
        sum += mass;
        prev = cdf;
    }

    if (!(sum > 1e-12)) {
        free(pmf);
        return xqc_abr_build_leave_pmf(NULL, 0.0, cap_s, dt_s,
                                       pmf_out, n_out);
    }

    for (int i = 0; i < bins; ++i) {
        pmf[i] /= sum;
    }

    *pmf_out = pmf;
    *n_out = bins;
    return 1;
}

int
xqc_abr_start_dist_append_leave(xqc_abr_start_dist_t *dist,
                                const xqc_switch_model_t *model,
                                double start_ts,
                                double video_duration_s)
{
    if (!dist || !dist->pmf || dist->n <= 0) return 0;
    double dt_s = xqc_abr_start_dist_dt(dist->dt_s);
    if (!isfinite(start_ts) || start_ts < 0.0) start_ts = 0.0;
    if (!isfinite(video_duration_s) || video_duration_s < 0.0) {
        video_duration_s = 0.0;
    }

    double cap_s = video_duration_s - start_ts;
    if (cap_s < 0.0) cap_s = 0.0;

    double *leave = NULL;
    int leave_n = 0;
    if (!xqc_abr_build_leave_pmf(model, start_ts, cap_s, dt_s,
                                 &leave, &leave_n))
    {
        return 0;
    }

    int out_n = dist->n + leave_n - 1;
    if (out_n > XQC_ABR_START_DIST_MAX_BINS) {
        out_n = XQC_ABR_START_DIST_MAX_BINS;
    }

    double *out = (double *)calloc((size_t)out_n, sizeof(double));
    if (!out) {
        free(leave);
        return 0;
    }

    for (int i = 0; i < dist->n; ++i) {
        if (dist->pmf[i] <= 0.0) continue;
        for (int j = 0; j < leave_n; ++j) {
            if (leave[j] <= 0.0) continue;
            int idx = i + j;
            if (idx >= out_n) idx = out_n - 1;
            out[idx] += dist->pmf[i] * leave[j];
        }
    }

    free(leave);
    free(dist->pmf);
    free(dist->prefix_prob);
    free(dist->prefix_time);
    dist->pmf = out;
    dist->prefix_prob = NULL;
    dist->prefix_time = NULL;
    dist->n = out_n;
    dist->dt_s = dt_s;
    dist->mean_s = 0.0;
    return 1;
}

int
xqc_abr_start_dist_finalize(xqc_abr_start_dist_t *dist)
{
    if (!dist || !dist->pmf || dist->n <= 0) return 0;

    free(dist->prefix_prob);
    free(dist->prefix_time);
    dist->prefix_prob = (double *)calloc((size_t)dist->n, sizeof(double));
    dist->prefix_time = (double *)calloc((size_t)dist->n, sizeof(double));
    if (!dist->prefix_prob || !dist->prefix_time) {
        free(dist->prefix_prob);
        free(dist->prefix_time);
        dist->prefix_prob = NULL;
        dist->prefix_time = NULL;
        return 0;
    }

    double ps = 0.0;
    double ts = 0.0;
    double dt_s = xqc_abr_start_dist_dt(dist->dt_s);
    for (int i = 0; i < dist->n; ++i) {
        double p = dist->pmf[i];
        if (!isfinite(p) || p < 0.0) p = 0.0;
        double t = (double)i * dt_s;
        ps += p;
        ts += p * t;
        dist->prefix_prob[i] = ps;
        dist->prefix_time[i] = ts;
    }

    if (ps > 1e-12) {
        for (int i = 0; i < dist->n; ++i) {
            dist->prefix_prob[i] /= ps;
            dist->prefix_time[i] /= ps;
        }
        dist->mean_s = ts / ps;
    }

    if (!isfinite(dist->mean_s) || dist->mean_s < 0.0) dist->mean_s = 0.0;
    return 1;
}

double
xqc_abr_start_dist_expected_rebuf_s(const xqc_abr_start_dist_t *dist,
                                    double threshold_s,
                                    double fallback_start_s)
{
    if (!isfinite(threshold_s) || threshold_s <= 0.0) return 0.0;
    if (dist && dist->n > 0 && dist->dt_s > ABR_UTIL_EPS
        && dist->prefix_prob && dist->prefix_time)
    {
        int idx = (int)floor(threshold_s / dist->dt_s);
        if (idx < 0) return 0.0;
        if (idx >= dist->n) idx = dist->n - 1;

        double p = dist->prefix_prob[idx];
        double st = dist->prefix_time[idx];
        if (!isfinite(p) || p < 0.0) p = 0.0;
        if (p > 1.0) p = 1.0;
        if (!isfinite(st) || st < 0.0) st = 0.0;

        double e = threshold_s * p - st;
        return (isfinite(e) && e > 0.0) ? e : 0.0;
    }

    if (!isfinite(fallback_start_s) || fallback_start_s < 0.0) {
        fallback_start_s = 0.0;
    }
    double e = threshold_s - fallback_start_s;
    return (isfinite(e) && e > 0.0) ? e : 0.0;
}
