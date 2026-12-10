#include "xplayer_qoe.h"

#include "xplayer_ctx.h"
#include "xplayer_idle_checker.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xqc_video_ctx.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>

#define XPLAYER_QOE_KBPS_PER_MBPS 1000.0

static double
xqc_video_switch_penalty_mbps(const xqc_video_ctx_t *video,
                              const xqc_abr_ctx_t *abr)
{
    if (!video || !abr) return 0.0;

    double switch_pen = 0.0;
    double last_r = -1.0;
    int consumed_index = atomic_load_explicit(
        &video->consumed_index, memory_order_acquire);
    if (consumed_index >= video->chunk_count) {
        consumed_index = video->chunk_count - 1;
    }
    for (int j = 0; j <= consumed_index; ++j) {
        int rep_idx = video->bitrates ? video->bitrates[j] : -1;
        if (rep_idx < 0 || rep_idx >= video->rep_count) continue;

        double rk = video->rep_bitrates_kbps[rep_idx]
                    / XPLAYER_QOE_KBPS_PER_MBPS;
        if (last_r >= 0.0) {
            switch_pen += xqc_abr_switch_penalty_mbps(rk - last_r);
        }
        last_r = rk;
    }

    return switch_pen;
}

int
xqc_player_collect_reference_qoe(
    xqc_player_ctx_t *player, xqc_player_reference_qoe_t *out)
{
    if (!player || !player->abr || !out) return -1;

    memset(out, 0, sizeof(*out));
    xqc_abr_ctx_t *abr = player->abr;
    double qoe_sum = 0.0;
    double bitrate_sum = 0.0;
    double vmaf_sum = 0.0;
    double rebuf_sum = 0.0;
    double switch_sum = 0.0;
    double ttff_sum = 0.0;

    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; ++i) {
        xqc_video_ctx_t *video = player->videos[i];
        if (!video || video->rep_count <= 0) return -1;

        xqc_video_stats_t *stats = &video->stats;
        /* Reference uses the maximum of its one shared ladder. With
         * heterogeneous media, apply the same rule to this video's ladder so
         * an optional 4K source does not change every other video's QoE. */
        double rebuf_penalty = xqc_abr_max_bitrate_mbps(
            video->rep_bitrates_kbps, video->rep_count, 0.0);
        xqc_player_reference_qoe_video_t *detail = &out->videos[i];
        detail->video_index = i;
        detail->consumed_index = atomic_load_explicit(
            &video->consumed_index, memory_order_acquire);
        detail->switch_penalty = player->config.enable_user_ops
            ? stats->user_ops_switch_penalty
            : xqc_video_switch_penalty_mbps(video, abr);
        detail->bitrate_mbps = stats->played_time > 1e-9
            ? stats->bitrate_sum / stats->played_time : 0.0;
        detail->vmaf = stats->played_time > 1e-9
            ? stats->vmaf_sum / stats->played_time : 0.0;
        detail->rebuffering_time_sec =
            (double)stats->rebuffering_time / 1000.0;
        /* Video 0 is a warm-up item and has no TTFF penalty. Keep this
         * collector-side guard as part of the wire contract even if a future
         * playback driver accidentally records a startup sample there. */
        detail->ttff_sec = i == 0
            ? 0.0 : (double)stats->ttff_time / 1000.0;
        detail->qoe = stats->bitrate_sum / XQC_NORM_DURATION
            - rebuf_penalty
                * (detail->rebuffering_time_sec + detail->ttff_sec)
            - SMOOTH_PEN * detail->switch_penalty;
        detail->consume_time_ms = stats->played_time * 1000.0;
        detail->recv_video_time_ms = video->video_ts * 1000.0;
        detail->consume_bytes = (uint64_t)stats->consume_size;
        detail->recv_bytes = (uint64_t)stats->recv_size;
        detail->waste_rate = stats->recv_size > 0
            ? 1.0 - (double)stats->consume_size / (double)stats->recv_size
            : 0.0;
        if (detail->waste_rate < 0.0) {
            detail->waste_rate = 0.0;
        } else if (detail->waste_rate > 1.0) {
            detail->waste_rate = 1.0;
        }

        if (!isfinite(detail->qoe) || !isfinite(detail->bitrate_mbps)
            || !isfinite(detail->vmaf)
            || !isfinite(detail->rebuffering_time_sec)
            || !isfinite(detail->switch_penalty)
            || !isfinite(detail->ttff_sec)
            || !isfinite(detail->waste_rate)
            || !isfinite(detail->consume_time_ms)
            || !isfinite(detail->recv_video_time_ms)) {
            return -1;
        }

        qoe_sum += detail->qoe;
        bitrate_sum += detail->bitrate_mbps;
        vmaf_sum += detail->vmaf;
        rebuf_sum += detail->rebuffering_time_sec;
        switch_sum += detail->switch_penalty;
        ttff_sum += detail->ttff_sec;
        out->consume_time_ms += detail->consume_time_ms;
        out->recv_video_time_ms += detail->recv_video_time_ms;
        out->consume_bytes += detail->consume_bytes;
        out->recv_video_bytes += detail->recv_bytes;
        out->video_count++;
    }

    if (out->video_count <= 0) return -1;
    double count = (double)out->video_count;
    out->qoe = qoe_sum / count;
    out->avg_bitrate_mbps = bitrate_sum / count;
    out->avg_vmaf = vmaf_sum / count;
    out->rebuffering_time_sec = rebuf_sum / count;
    out->switch_penalty = switch_sum / count;
    out->ttff_sec = ttff_sum / count;
    out->played_time_sec = player->played_time;
    out->received_bytes = (uint64_t)player->recv_size;
    out->waste_rate = out->recv_video_bytes > 0
        ? 1.0 - (double)out->consume_bytes / (double)out->recv_video_bytes
        : 0.0;
    if (out->waste_rate < 0.0) {
        out->waste_rate = 0.0;
    } else if (out->waste_rate > 1.0) {
        out->waste_rate = 1.0;
    }
    out->idle_time_sec = xqc_player_get_idle_time_s(player);
    out->avg_task_time_sec = player->task_finish_count > 0
        ? player->task_finish_total_sec / (double)player->task_finish_count
        : 0.0;
    return isfinite(out->qoe) && isfinite(out->avg_bitrate_mbps)
        && isfinite(out->avg_vmaf) && isfinite(out->rebuffering_time_sec)
        && isfinite(out->switch_penalty) && isfinite(out->ttff_sec)
        && isfinite(out->played_time_sec) && isfinite(out->waste_rate)
        && isfinite(out->consume_time_ms)
        && isfinite(out->recv_video_time_ms)
        && isfinite(out->idle_time_sec) && isfinite(out->avg_task_time_sec)
        ? 0 : -1;
}
