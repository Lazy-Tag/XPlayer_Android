#define _GNU_SOURCE

#include "xplayer_consumer.h"

#include "xplayer_ctx.h"
#include "xplayer_idle_checker.h"
#include "xplayer_log.h"
#include "xplayer_request.h"
#include "xplayer_util.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xqc_mp4_frag.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#define K 1000

int
xqc_player_is_stopping(const xqc_player_ctx_t *xplayer)
{
    return !xplayer
        || atomic_load_explicit(&xplayer->stop_requested,
                                memory_order_acquire);
}

static size_t
xqc_consumer_log_interval_frames(const xqc_player_ctx_t *player,
                                 const xqc_video_ctx_t *video)
{
    double frame_rate = xqc_abr_frame_rate_for_rep(
        player, video ? video->last_rep_index : -1);
    if (!(frame_rate > 0.0) || !isfinite(frame_rate)) {
        frame_rate = XQC_VIDEO_DEFAULT_FPS;
    }

    size_t interval = (size_t)(frame_rate + 0.5);
    return interval > 0 ? interval : 1;
}

static double
xqc_consumer_switch_wait_s(const xqc_video_ctx_t *video, double frame_dur)
{
    if (!(frame_dur > 0.0) || !isfinite(frame_dur)) {
        return 0.0;
    }

    if (!video || !video->switch_model) {
        return frame_dur;
    }

    double until_switch = video->switch_model->t_switch - video->wall_ts;
    if (!(until_switch > 0.0)) {
        return 0.0;
    }

    return until_switch < frame_dur ? until_switch : frame_dur;
}

static double
xqc_consumer_sleep_elapsed_s(useconds_t wait_us)
{
    xqc_usec_t start = xplayer_now_usec();
    usleep(wait_us);
    xqc_usec_t end = xplayer_now_usec();

    if (end > start) {
        return (double)(end - start) / 1e6;
    }
    return (double)wait_us / 1e6;
}

static double xqc_consumer_telemetry_qoe(xqc_player_ctx_t *xplayer);
static void xqc_consumer_notify_playback(xqc_player_ctx_t *xplayer,
                                         xqc_video_ctx_t *video,
                                         int video_index, int chunk_index,
                                         int rep_index, int buffering,
                                         int force);

static void
xqc_consumer_add_rebuffer(xqc_player_ctx_t *xplayer, xqc_video_ctx_t *video,
                          double seconds, int ttff)
{
    if (!(seconds > 0.0) || !isfinite(seconds)) {
        return;
    }

    size_t ms = (size_t)(seconds * 1000.0 + 0.5);
    if (ms == 0) {
        ms = 1;
    }

    xplayer->rebuffering_time += ms;
    video->stats.rebuffering_time += ms;
    if (ttff) {
        xplayer->ttff_time += ms;
        video->stats.ttff_time += ms;
    }
}

static void
xqc_consumer_wait_rebuffer(xqc_player_ctx_t *xplayer, xqc_video_ctx_t *video,
                           useconds_t wait_us, int ttff,
                           int advance_switch_clock)
{
    int video_index = atomic_load_explicit(&xplayer->curr_index,
                                           memory_order_acquire);
    double before = video->wall_ts;
    double elapsed = xqc_consumer_sleep_elapsed_s(wait_us);
    double accounted = elapsed;

    if (advance_switch_clock && video->switch_model) {
        double until_switch = video->switch_model->t_switch - before;
        if (until_switch > 0.0 && accounted > until_switch) {
            accounted = until_switch;
        }
    }

    if (!(accounted > 0.0) || !isfinite(accounted)) {
        return;
    }

    /* The first feed item is the experiment warm-up. TTFF starts at the
     * first swipe target (logical video 1), while all waiting—including video
     * 0 startup—continues to count as rebuffering. */
    xqc_consumer_add_rebuffer(xplayer, video, accounted,
                              ttff && video_index > 0);
    if (advance_switch_clock) {
        video->wall_ts = before + accounted;
    }

    int chunk_index = atomic_load_explicit(&video->consumed_index,
                                           memory_order_acquire) + 1;
    int rep_index = -1;
    if (video->bitrates && chunk_index >= 0
        && chunk_index < video->chunk_count) {
        rep_index = video->bitrates[chunk_index];
    }
    xqc_consumer_notify_playback(xplayer, video, video_index, chunk_index,
                                 rep_index, 1, 0);
}

static void
xqc_appendf(char *buf, size_t cap, int *off, const char *fmt, ...)
{
    if (!buf || !off || *off >= (int)cap - 1) return;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - (size_t)*off, fmt, ap);
    va_end(ap);

    if (n < 0) return;
    *off += n;
    if (*off >= (int)cap) {
        *off = (int)cap - 1;
        buf[*off] = '\0';
    }
}

typedef struct xqc_consumer_user_ops_runtime_s {
    double speed_wall_remaining_s;
    double seek_target_s;
    int has_rendered_frame;
} xqc_consumer_user_ops_runtime_t;

static int
xqc_consumer_user_speed_active(
    const xqc_consumer_user_ops_runtime_t *runtime)
{
    return runtime && runtime->speed_wall_remaining_s > 1e-9;
}

static int
xqc_consumer_should_switch(
    const xqc_video_ctx_t *video,
    const xqc_consumer_user_ops_runtime_t *runtime)
{
    if (xqc_consumer_user_speed_active(runtime)) return 0;
    return xqc_video_should_switch(video, video->wall_ts);
}

static void
xqc_consumer_init_user_ops(xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->config.enable_user_ops) return;

    double switch_times[XPLAYER_PLAY_VIDEO_COUNT] = {0};
    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; ++i) {
        xqc_video_ctx_t *video = xplayer->videos[i];
        if (video && video->switch_model) {
            switch_times[i] = video->switch_model->t_switch;
        }
    }

    xqc_user_ops_build_plan(
        xplayer->user_op_plans,
        XPLAYER_PLAY_VIDEO_COUNT,
        (uint64_t)(uint32_t)xplayer->config.rand_seed,
        XQC_USER_OP_PROBABILITY,
        XQC_USER_OP_DURATION_S,
        switch_times);
    xplayer->user_op_plan_signature = xqc_user_ops_plan_signature(
        xplayer->user_op_plans, XPLAYER_PLAY_VIDEO_COUNT);

    char plan_text[1024] = {0};
    int off = 0;
    xplayer->user_ops_scheduled = 0;
    xplayer->user_ops_executed = 0;
    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; ++i) {
        const xqc_user_op_plan_t *plan = &xplayer->user_op_plans[i];
        if (plan->type != XQC_USER_OP_NONE) {
            xplayer->user_ops_scheduled++;
        }
        xqc_appendf(plan_text, sizeof(plan_text), &off,
                    "%sV[%d]=%s@%.3fs",
                    i == 0 ? "" : " | ", i,
                    xqc_user_op_name(plan->type), plan->trigger_s);
    }

    LOGI("UserOps Plan",
         "seed=%d probability=%.3f amount=%.3fs signature=%016" PRIx64
         " scheduled=%d | %s",
         xplayer->config.rand_seed, XQC_USER_OP_PROBABILITY,
         XQC_USER_OP_DURATION_S, xplayer->user_op_plan_signature,
         xplayer->user_ops_scheduled, plan_text);
}

static void
xqc_consumer_user_ops_summary(const xqc_player_ctx_t *xplayer)
{
    if (!xplayer || !xplayer->config.enable_user_ops) return;

    LOGI("UserOps Summary",
         "signature=%016" PRIx64 " scheduled=%d executed=%d",
         xplayer->user_op_plan_signature,
         xplayer->user_ops_scheduled,
         xplayer->user_ops_executed);
}

static void
xqc_consumer_refresh_after_navigation(xqc_player_ctx_t *xplayer)
{
    atomic_fetch_add_explicit(&xplayer->active_request_epoch, 1,
                              memory_order_acq_rel);
    atomic_store_explicit(&xplayer->last_allocation_update_key,
                          UINT64_MAX, memory_order_release);
    xqc_player_update_allocation(xplayer);
    xqc_player_post_one_pending_chunk(xplayer);
}

static void
xqc_consumer_run_pause(xqc_player_ctx_t *xplayer,
                       int video_index,
                       const xqc_user_op_plan_t *plan)
{
    (void)xplayer;
    LOGI("UserOps", "start video=%d type=pause duration=%.3fs",
         video_index, plan->amount_s);
    if (plan->amount_s > 0.0) {
        (void)xqc_consumer_sleep_elapsed_s(
            (useconds_t)(plan->amount_s * 1e6));
    }
    LOGI("UserOps", "end video=%d type=pause duration=%.3fs",
         video_index, plan->amount_s);
}

static void
xqc_consumer_run_swipe_back(xqc_player_ctx_t *xplayer,
                            int video_index,
                            const xqc_user_op_plan_t *plan)
{
    int previous_index = video_index - 1;
    if (!xplayer || previous_index < 0) return;

    xqc_video_ctx_t *previous = xplayer->videos[previous_index];
    if (!previous) return;

    if (!previous->chunks && previous->chunk_count > 0) {
        previous->chunks = (xqc_chunk_t **)calloc(
            (size_t)previous->chunk_count, sizeof(*previous->chunks));
        if (!previous->chunks) {
            LOGE("UserOps", "reopen previous video failed: video=%d",
                 previous_index);
            return;
        }
        previous->video_ts = previous->played_ts;
        previous->buffered_time = 0.0;
        previous->trans_index = previous->consumed_index + 1;
    }

    LOGI("UserOps",
         "start video=%d type=swipe-back target=%d duration=%.3fs",
         video_index, previous_index, plan->amount_s);

    atomic_store_explicit(&xplayer->video_cancelled_for_bw[previous_index],
                          0, memory_order_release);
    atomic_store_explicit(&previous->state, XQC_VIDEO_PAUSING,
                          memory_order_release);
    atomic_store_explicit(&xplayer->curr_index, previous_index,
                          memory_order_release);
    xqc_consumer_refresh_after_navigation(xplayer);

    if (plan->amount_s > 0.0) {
        (void)xqc_consumer_sleep_elapsed_s(
            (useconds_t)(plan->amount_s * 1e6));
    }

    atomic_store_explicit(&previous->state, XQC_VIDEO_FINISH,
                          memory_order_release);
    atomic_store_explicit(&xplayer->video_cancelled_for_bw[previous_index],
                          1, memory_order_release);
    atomic_store_explicit(&xplayer->curr_index, video_index,
                          memory_order_release);
    if (xqc_downloader_cancel_video(xplayer->downloader, previous_index) < 0) {
        LOGW("UserOps", "cancel swipe-back request failed: video=%d",
             previous_index);
    }
    xqc_consumer_refresh_after_navigation(xplayer);

    LOGI("UserOps",
         "end video=%d type=swipe-back target=%d duration=%.3fs",
         video_index, previous_index, plan->amount_s);
}

static int
xqc_consumer_prepare_seek(xqc_player_ctx_t *xplayer,
                          xqc_video_ctx_t *video,
                          int video_index,
                          const xqc_user_op_plan_t *plan,
                          xqc_consumer_user_ops_runtime_t *runtime)
{
    double chunk_duration_s = xplayer->duration;
    if (!(chunk_duration_s > 0.0) || !isfinite(chunk_duration_s)) {
        chunk_duration_s = XPLAYER_DURATION;
    }

    double old_position_s = video->played_ts;
    if (!isfinite(old_position_s) || old_position_s < 0.0) {
        old_position_s = 0.0;
    }
    double total_duration_s = video->chunk_count * chunk_duration_s;
    double target_s = old_position_s + plan->amount_s;
    if (target_s > total_duration_s) target_s = total_duration_s;

    int target_chunk = target_s >= total_duration_s - 1e-9
        ? video->chunk_count
        : (int)(target_s / chunk_duration_s);
    if (target_chunk < 0) target_chunk = 0;

    int skipped_through = target_chunk - 1;
    if (skipped_through > video->consumed_index) {
        video->consumed_index = skipped_through;
    }
    video->played_time = target_chunk * chunk_duration_s;
    video->played_ts = target_s;
    runtime->seek_target_s = target_s;
    (void)xqc_video_refresh_buffered_time(video, chunk_duration_s);

    if (xqc_downloader_cancel_video_before_chunk(
            xplayer->downloader, video_index, target_chunk) < 0)
    {
        LOGW("UserOps", "cancel pre-seek request failed: video=%d chunk<%d",
             video_index, target_chunk);
    }
    xqc_consumer_refresh_after_navigation(xplayer);

    LOGI("UserOps",
         "end video=%d type=seek-forward from=%.3fs to=%.3fs chunk=%d",
         video_index, old_position_s, target_s, target_chunk);
    return target_chunk;
}

static int
xqc_consumer_maybe_start_user_op(
    xqc_player_ctx_t *xplayer,
    xqc_video_ctx_t *video,
    int video_index,
    xqc_consumer_user_ops_runtime_t *runtime)
{
    if (!xplayer || !video || !runtime
        || !xplayer->config.enable_user_ops
        || video_index < 0 || video_index >= XPLAYER_PLAY_VIDEO_COUNT)
    {
        return -1;
    }

    xqc_user_op_plan_t *plan = &xplayer->user_op_plans[video_index];
    if (plan->executed || plan->type == XQC_USER_OP_NONE
        || video->wall_ts + 1e-9 < plan->trigger_s)
    {
        return -1;
    }

    plan->executed = 1;
    xplayer->user_ops_executed++;

    switch (plan->type) {
    case XQC_USER_OP_PAUSE:
        xqc_consumer_run_pause(xplayer, video_index, plan);
        return -1;

    case XQC_USER_OP_SWIPE_BACK:
        xqc_consumer_run_swipe_back(xplayer, video_index, plan);
        return -1;

    case XQC_USER_OP_SEEK_FORWARD:
        LOGI("UserOps", "start video=%d type=seek-forward amount=%.3fs",
             video_index, plan->amount_s);
        return xqc_consumer_prepare_seek(
            xplayer, video, video_index, plan, runtime);

    case XQC_USER_OP_SPEED_UP:
        runtime->speed_wall_remaining_s = plan->amount_s;
        atomic_store_explicit(&xplayer->user_ops_forced_video,
                              video_index + 1, memory_order_release);
        xqc_consumer_refresh_after_navigation(xplayer);
        LOGI("UserOps",
             "start video=%d type=speed-up duration=%.3fs rate=%.1fx",
             video_index, plan->amount_s, XQC_USER_OP_SPEED_RATE);
        return -1;

    case XQC_USER_OP_NONE:
    default:
        return -1;
    }
}

static void
xqc_consumer_record_played_media(xqc_player_ctx_t *xplayer,
                                 xqc_video_ctx_t *video,
                                 xqc_abr_ctx_t *abr,
                                 int rep_idx,
                                 double media_s)
{
    if (!(media_s > 0.0) || !isfinite(media_s)) return;

    xplayer->played_time += media_s;
    video->played_ts += media_s;
    xqc_video_refresh_buffered_time(video, xplayer->duration);
    video->stats.played_time += media_s;

    if (abr && rep_idx >= 0 && rep_idx < video->rep_count) {
        double rk = video->rep_bitrates_kbps[rep_idx] / K;
        video->stats.bitrate_sum += rk * media_s;
        double vmaf = xqc_abr_quality_for_rep(
            video->rep_bitrates_kbps, video->rep_count, rep_idx);
        video->stats.vmaf_sum += vmaf * media_s;

        if (xplayer->config.enable_user_ops) {
            if (video->stats.user_ops_has_last_rep
                && video->stats.user_ops_last_rep != rep_idx)
            {
                double old_r = video->rep_bitrates_kbps[
                    video->stats.user_ops_last_rep] / K;
                video->stats.user_ops_switch_penalty +=
                    xqc_abr_switch_penalty_mbps(rk - old_r);
            }
            video->stats.user_ops_last_rep = rep_idx;
            video->stats.user_ops_has_last_rep = 1;
        }
    }
}

static int
xqc_consumer_play_frame(xqc_player_ctx_t *xplayer,
                        xqc_video_ctx_t *video,
                        xqc_abr_ctx_t *abr,
                        int video_index,
                        int rep_idx,
                        double frame_duration_s,
                        xqc_consumer_user_ops_runtime_t *runtime)
{
    double media_remaining_s = frame_duration_s;
    while (media_remaining_s > 1e-9) {
        if (xqc_player_is_stopping(xplayer)) return 1;
        if (xqc_consumer_user_speed_active(runtime)) {
            double media_s = runtime->speed_wall_remaining_s
                             * XQC_USER_OP_SPEED_RATE;
            if (media_s > media_remaining_s) media_s = media_remaining_s;
            double wall_s = media_s / XQC_USER_OP_SPEED_RATE;
            usleep((useconds_t)(wall_s * 1e6));
            runtime->speed_wall_remaining_s -= wall_s;
            if (runtime->speed_wall_remaining_s < 1e-9) {
                runtime->speed_wall_remaining_s = 0.0;
            }
            xqc_consumer_record_played_media(
                xplayer, video, abr, rep_idx, media_s);
            media_remaining_s -= media_s;

            if (!xqc_consumer_user_speed_active(runtime)) {
                int expected = video_index + 1;
                (void)atomic_compare_exchange_strong_explicit(
                    &xplayer->user_ops_forced_video, &expected, 0,
                    memory_order_acq_rel, memory_order_acquire);
                LOGI("UserOps",
                     "end video=%d type=speed-up duration=%.3fs rate=%.1fx",
                     video_index, XQC_USER_OP_DURATION_S,
                     XQC_USER_OP_SPEED_RATE);
            }
            continue;
        }

        double wait_s = xqc_consumer_switch_wait_s(video, media_remaining_s);
        if (!(wait_s > 0.0)) return 1;

        usleep((useconds_t)(wait_s * 1e6));
        video->wall_ts += wait_s;
        xqc_consumer_record_played_media(
            xplayer, video, abr, rep_idx, wait_s);
        media_remaining_s -= wait_s;

        if (xqc_consumer_should_switch(video, runtime)) return 1;
    }

    return 0;
}

static double
xqc_consumer_telemetry_qoe(xqc_player_ctx_t *xplayer)
{
    xqc_player_reference_qoe_t snapshot;
    return xqc_player_collect_reference_qoe(xplayer, &snapshot) == 0
        ? snapshot.qoe : 0.0;
}

static void
xqc_consumer_notify_playback(xqc_player_ctx_t *xplayer,
                             xqc_video_ctx_t *video,
                             int video_index, int chunk_index,
                             int rep_index, int buffering, int force)
{
    if (!xplayer || !video
        || !xplayer->transfer_observer.playback_progress) {
        return;
    }

    uint64_t key = ((uint64_t)(uint16_t)(video_index + 1) << 48)
                   | ((uint64_t)(uint32_t)(chunk_index + 1) << 16)
                   | ((uint64_t)(uint8_t)(rep_index + 1) << 1)
                   | (buffering ? 1u : 0u);
    uint64_t previous_key = atomic_exchange_explicit(
        &xplayer->telemetry_last_playback_key, key, memory_order_acq_rel);
    if (previous_key != key) force = 1;

    uint64_t now_us = xplayer_now_usec();
    uint64_t last_us = atomic_load_explicit(
        &xplayer->telemetry_last_playback_us, memory_order_acquire);
    if (!force && last_us != 0 && now_us >= last_us
        && now_us - last_us < XQC_PLAYER_TELEMETRY_INTERVAL_US) {
        return;
    }
    atomic_store_explicit(&xplayer->telemetry_last_playback_us, now_us,
                          memory_order_release);

    xqc_player_playback_telemetry_t telemetry;
    memset(&telemetry, 0, sizeof(telemetry));
    telemetry.video_index = video_index;
    telemetry.chunk_index = chunk_index;
    telemetry.representation_index = rep_index;
    telemetry.consumed_index = atomic_load_explicit(&video->consumed_index,
                                                    memory_order_acquire);
    telemetry.trans_index = atomic_load_explicit(&video->trans_index,
                                                 memory_order_acquire);
    telemetry.buffering = buffering ? 1 : 0;
    if (video_index >= 0 && video_index < VIDEO_SIZE) {
        telemetry.visit_epoch = atomic_load_explicit(
            &xplayer->visit_epochs[video_index], memory_order_acquire);
    }
    telemetry.consumed_bytes = xplayer->consume_size;
    telemetry.estimated_bandwidth_bps = (uint64_t)atomic_load_explicit(
        &xplayer->total_bandwidth, memory_order_acquire);
    telemetry.played_time_sec = video->played_ts;
    telemetry.buffered_time_sec = video->buffered_time;
    telemetry.rebuffering_time_sec =
        (double)xplayer->rebuffering_time / 1000.0;
    telemetry.current_video_ttff_sec =
        (double)video->stats.ttff_time / 1000.0;
    telemetry.total_ttff_sec = (double)xplayer->ttff_time / 1000.0;
    telemetry.qoe = xqc_consumer_telemetry_qoe(xplayer);
    xplayer->transfer_observer.playback_progress(
        xplayer->transfer_observer.opaque, &telemetry);
}

void
xqc_log_qoe(xqc_player_ctx_t *player)
{
    char rep_str[1024] = {0};
    char video_consume_time_str[512] = {0};
    char qoe_details[4096] = {0};
    char waste_details[4096] = {0};
    int qoe_off = 0;
    int waste_off = 0;
    xqc_abr_ctx_t *abr = player ? player->abr : NULL;
    xqc_player_reference_qoe_t metrics;
    if (xqc_player_collect_reference_qoe(player, &metrics) != 0) {
        LOGE("QoE", "xqc_log_qoe: reference snapshot unavailable");
        return;
    }

    xqc_appendf(qoe_details, sizeof(qoe_details), &qoe_off, "[");
    xqc_appendf(waste_details, sizeof(waste_details), &waste_off, "[");

    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; i++) {
        xqc_video_ctx_t *video = player->videos[i];

        if (!video) {
            LOGE("QoE", "xqc_log_qoe: video_ctx is NULL");
            return;
        }
        const xqc_player_reference_qoe_video_t *detail = &metrics.videos[i];

        xqc_appendf(qoe_details, sizeof(qoe_details), &qoe_off,
                    "%s{\"video\":%d,\"qoe\":%.6f,\"bitrate\":%.6f,"
                    "\"rebuffering\":%.6f,\"switch\":%.6f,\"ttff\":%.6f}",
                    i == 0 ? "" : ",", i, detail->qoe,
                    detail->bitrate_mbps, detail->rebuffering_time_sec,
                    detail->switch_penalty, detail->ttff_sec);
        xqc_appendf(waste_details, sizeof(waste_details), &waste_off,
                    "%s{\"video\":%d,\"waste_rate\":%.6f,"
                    "\"consume_time_ms\":%.3f,\"recv_video_time_ms\":%.3f,"
                    "\"consume_data_mb\":%.6f,\"recv_data_mb\":%.6f}",
                    i == 0 ? "" : ",", i, detail->waste_rate,
                    detail->consume_time_ms, detail->recv_video_time_ms,
                    (double)detail->consume_bytes / (1024.0 * 1024.0),
                    (double)detail->recv_bytes / (1024.0 * 1024.0));

        char consume_tmp[64];
        snprintf(consume_tmp, sizeof(consume_tmp), "%.3f%s",
                 detail->consume_time_ms,
                 i + 1 == XPLAYER_PLAY_VIDEO_COUNT ? "" : " ");
        strncat(video_consume_time_str, consume_tmp,
                sizeof(video_consume_time_str)
                - strlen(video_consume_time_str) - 1);

        if (rep_str[0] != '\0' && detail->consumed_index >= 0) {
            strncat(rep_str, "| ", sizeof(rep_str) - strlen(rep_str) - 1);
        }

        for (int j = 0; j <= detail->consumed_index
                        && j < video->chunk_count; ++j) {
            int rep_idx = video->bitrates[j];
            if (rep_idx < 0 || rep_idx >= video->rep_count) continue;
            double rk = video->rep_bitrates_kbps[rep_idx] / K;

            char temp[64];
            snprintf(temp, sizeof(temp), "%.2f ", rk);
            strncat(rep_str, temp, sizeof(rep_str) - strlen(rep_str) - 1);
        }
    }

    xqc_appendf(qoe_details, sizeof(qoe_details), &qoe_off, "]");
    xqc_appendf(waste_details, sizeof(waste_details), &waste_off, "]");

    char sz_recv[32];
    xqc_fmt_bytes((unsigned long)metrics.received_bytes,
                  sz_recv, sizeof(sz_recv));

    LOGI("QoE",
         "qoe=%.3f, avg_bitrate=%.3fMbps, avg_vmaf=%.3f, switch=%.3lf, rebuffering_time=%.3fs,"
         " ttff=%.3lfs, bitrates={%s}, video_consume_time_ms={%s}, recv_data=%s,"
         " played_time=%.3lfs, waste_rate=%.3lf,"
         " consume_time_ms=%.3lf, recv_video_time_ms=%.3lf,"
         " consume_data_mb=%.6lf, recv_video_data_mb=%.6lf,"
         " idle_time=%.3lfs, avg_task_time=%.3lfs,"
         " qoe_details=%s, waste_details=%s",
         metrics.qoe, metrics.avg_bitrate_mbps, metrics.avg_vmaf,
         metrics.switch_penalty, metrics.rebuffering_time_sec,
         metrics.ttff_sec, rep_str, video_consume_time_str, sz_recv,
         metrics.played_time_sec, metrics.waste_rate,
         metrics.consume_time_ms, metrics.recv_video_time_ms,
         (double)metrics.consume_bytes / (1024.0 * 1024.0),
         (double)metrics.recv_video_bytes / (1024.0 * 1024.0),
         metrics.idle_time_sec, metrics.avg_task_time_sec,
         qoe_details, waste_details);
}

void *
xqc_player_consumer_thread(void *arg)
{
    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)arg;
    xqc_abr_ctx_t *abr = xplayer ? xplayer->abr : NULL;

    if (!xplayer) {
        return NULL;
    }

    while (!xqc_player_is_stopping(xplayer)
           && atomic_load_explicit(&xplayer->curr_index,
                                memory_order_acquire)
           < XPLAYER_PLAY_VIDEO_COUNT)
    {
        int video_index = atomic_load_explicit(&xplayer->curr_index,
                                               memory_order_acquire);
        xqc_video_ctx_t *video = xplayer->videos[video_index];
        xqc_consumer_user_ops_runtime_t user_runtime = {
            .speed_wall_remaining_s = 0.0,
            .seek_target_s = -1.0,
            .has_rendered_frame = 0,
        };

        char t_played[32];

        size_t interval = xqc_consumer_log_interval_frames(xplayer, video);
        size_t tot_frame = 0;
        struct timeval start_tv;
        gettimeofday(&start_tv, NULL);

        int chunk_idx = 0;
        while (!xqc_player_is_stopping(xplayer)
               && chunk_idx < video->chunk_count) {
RESTART_CHUNK:;
            if (xqc_player_is_stopping(xplayer)) goto CONSUMER_DONE;
            if (chunk_idx >= video->chunk_count) break;

            while (!xqc_player_is_stopping(xplayer)
                   && ((chunk_idx == 0)
                   ? !xqc_video_chunk_first_frame_ready(video, chunk_idx)
                   : !xqc_chunk_state_is_playable(
                         xqc_video_get_chunk_state(video, chunk_idx))))
            {
                int seek_chunk = xqc_consumer_maybe_start_user_op(
                    xplayer, video, video_index, &user_runtime);
                if (seek_chunk >= 0 && seek_chunk != chunk_idx) {
                    chunk_idx = seek_chunk;
                    goto RESTART_CHUNK;
                }
                if (xqc_consumer_should_switch(video, &user_runtime)) {
                    goto NEXT_VIDEO;
                }

                xqc_consumer_wait_rebuffer(xplayer, video, 10 * 1000,
                                           !user_runtime.has_rendered_frame,
                                           !xqc_consumer_user_speed_active(
                                               &user_runtime));

                seek_chunk = xqc_consumer_maybe_start_user_op(
                    xplayer, video, video_index, &user_runtime);
                if (seek_chunk >= 0 && seek_chunk != chunk_idx) {
                    chunk_idx = seek_chunk;
                    goto RESTART_CHUNK;
                }
                if (xqc_consumer_should_switch(video, &user_runtime)) {
                    goto NEXT_VIDEO;
                }
            }

            if (xqc_player_is_stopping(xplayer)) goto CONSUMER_DONE;

            xqc_chunk_t *chunk = video->chunks[chunk_idx];
            if (!chunk) {
                chunk_idx++;
                continue;
            }
            xqc_chunk_info_t *info = chunk->chunk_info;
            if (!info || info->frame_count == 0) {
                chunk_idx++;
                continue;
            }

            if (chunk_idx > video->consumed_index) {
                video->consumed_index = chunk_idx;
            }
            for (uint32_t f = 0; f < info->frame_count; ++f) {
                if (xqc_player_is_stopping(xplayer)) goto CONSUMER_DONE;
                xqc_frame_info_t *frame = &info->frames[f];

                int seek_chunk = xqc_consumer_maybe_start_user_op(
                    xplayer, video, video_index, &user_runtime);
                if (seek_chunk >= 0 && seek_chunk != chunk_idx) {
                    chunk_idx = seek_chunk;
                    goto RESTART_CHUNK;
                }
                if (xqc_consumer_should_switch(video, &user_runtime)) {
                    goto NEXT_VIDEO;
                }

                while (!xqc_player_is_stopping(xplayer)
                       && chunk_idx == 0 && f > 0
                       && !xqc_chunk_state_is_playable(
                           xqc_video_get_chunk_state(video, chunk_idx)))
                {
                    xqc_consumer_wait_rebuffer(
                        xplayer, video, 10 * 1000, 0,
                        !xqc_consumer_user_speed_active(&user_runtime));

                    seek_chunk = xqc_consumer_maybe_start_user_op(
                        xplayer, video, video_index, &user_runtime);
                    if (seek_chunk >= 0 && seek_chunk != chunk_idx) {
                        chunk_idx = seek_chunk;
                        goto RESTART_CHUNK;
                    }
                    if (xqc_consumer_should_switch(video, &user_runtime)) {
                        goto NEXT_VIDEO;
                    }
                }

                if (xqc_player_is_stopping(xplayer)) goto CONSUMER_DONE;

                size_t bytes = frame->bytes;

                unsigned char *frame_buf = malloc(bytes);
                if (!frame_buf) {
                    goto CONSUMER_DONE;
                }

                size_t got = xqc_player_buffer_read(&chunk->data, frame_buf,
                                                    bytes);

                while (!xqc_player_is_stopping(xplayer) && got < bytes) {
                    got += xqc_player_buffer_read(&chunk->data, frame_buf,
                                                  bytes - got);
                    if (got == bytes) {
                        break;
                    }

                    xqc_consumer_wait_rebuffer(xplayer, video, 10 * 1000,
                                               !user_runtime.has_rendered_frame,
                                               !xqc_consumer_user_speed_active(
                                                   &user_runtime));

                    seek_chunk = xqc_consumer_maybe_start_user_op(
                        xplayer, video, video_index, &user_runtime);
                    if (seek_chunk >= 0 && seek_chunk != chunk_idx) {
                        free(frame_buf);
                        chunk_idx = seek_chunk;
                        goto RESTART_CHUNK;
                    }
                    if (xqc_consumer_should_switch(video, &user_runtime)) {
                        free(frame_buf);
                        goto NEXT_VIDEO;
                    }
                }

                if (xqc_player_is_stopping(xplayer)) {
                    free(frame_buf);
                    goto CONSUMER_DONE;
                }

                double frame_position_s = video->played_time + frame->start;
                if (user_runtime.seek_target_s >= 0.0
                    && frame_position_s + 1e-9
                       < user_runtime.seek_target_s)
                {
                    free(frame_buf);
                    tot_frame++;
                    continue;
                }
                user_runtime.seek_target_s = -1.0;

                video->played_ts = frame_position_s;
                xqc_video_refresh_buffered_time(video, xplayer->duration);
                xqc_player_update_allocation_on_buffer_drop(xplayer);
                xplayer->consume_size += bytes;
                video->stats.consume_size += bytes;
                int rep_idx = video->bitrates[chunk_idx];
                user_runtime.has_rendered_frame = 1;

                // if (tot_frame % interval == 0) {
                    char t_play[32], t_buf[32], t_rebuf[32], t_switch[32];
                    xqc_fmt_time_ms(video->played_ts, t_play,
                                    sizeof(t_play));
                    xqc_fmt_time_ms(video->video_ts, t_buf, sizeof(t_buf));
                    xqc_fmt_time_ms((double)xplayer->rebuffering_time / 1e3,
                                    t_rebuf, sizeof(t_rebuf));
                    xqc_fmt_time_ms(video->switch_model->t_switch, t_switch,
                                    sizeof(t_switch));

                    LOGI("Consumer",
                         "Video=%d|Timestamp=%s|Buffered=%s|Switch=%s|Rebuf=%s",
                         video_index, t_play, t_buf, t_switch,
                         t_rebuf);
                // }

                free(frame_buf);
                tot_frame++;

                if (xqc_consumer_play_frame(
                        xplayer, video, abr, video_index, rep_idx,
                        frame->dur, &user_runtime))
                {
                    goto NEXT_VIDEO;
                }
                xqc_consumer_notify_playback(
                    xplayer, video, video_index, chunk_idx, rep_idx, 0, 0);
            }

            uint32_t last = info->frame_count - 1;
            double chunk_dur = info->frames[last].start
                               + info->frames[last].dur;
            video->played_time += chunk_dur;

            if (xplayer->transfer_observer.chunk_state) {
                xplayer->transfer_observer.chunk_state(
                    xplayer->transfer_observer.opaque, video_index,
                    chunk_idx, video->bitrates ? video->bitrates[chunk_idx]
                                              : -1,
                    XQC_PLAYER_CACHE_CONSUMED);
            }

            xqc_video_chunk_free(video, chunk_idx);
            chunk_idx++;
        }

NEXT_VIDEO:;
        if (xqc_player_is_stopping(xplayer)) goto CONSUMER_DONE;
        int expected_forced_video = video_index + 1;
        (void)atomic_compare_exchange_strong_explicit(
            &xplayer->user_ops_forced_video, &expected_forced_video, 0,
            memory_order_acq_rel, memory_order_acquire);
        if (xqc_consumer_user_speed_active(&user_runtime)) {
            LOGI("UserOps",
                 "end video=%d type=speed-up media-exhausted remaining=%.3fs",
                 video_index, user_runtime.speed_wall_remaining_s);
        }
        int finished_video = video_index;
        xqc_fmt_time_ms(video->played_ts, t_played, sizeof(t_played));
        char t_rebuf[32];
        xqc_fmt_time_ms((double)xplayer->rebuffering_time / 1e3,
                        t_rebuf, sizeof(t_rebuf));
        LOGI("Consumer", "=== Video %d switches at %s | Rebuf=%s===",
             finished_video, t_played, t_rebuf);
        atomic_store_explicit(&video->state, XQC_VIDEO_FINISH,
                              memory_order_release);
        if (finished_video >= 0 && finished_video < VIDEO_SIZE) {
            atomic_store_explicit(
                &xplayer->video_cancelled_for_bw[finished_video],
                1, memory_order_release);
        }
        if (xqc_downloader_cancel_video(xplayer->downloader, finished_video) < 0) {
            LOGW("Consumer", "cancel video request failed: video=%d",
                 finished_video);
        }

        atomic_store_explicit(&xplayer->curr_index, finished_video + 1,
                              memory_order_release);
        xqc_player_post_one_pending_chunk(xplayer);
    }

CONSUMER_DONE:
    if (!xqc_player_is_stopping(xplayer)) {
        xqc_consumer_user_ops_summary(xplayer);
        xqc_log_qoe(xplayer);
        LOGI("XPlayer", "All video playback completed");
    } else {
        LOGI("XPlayer", "Playback stopped");
    }
    atomic_store_explicit(&xplayer->playback_completed, 1,
                          memory_order_release);
    if (xplayer->downloader) {
        (void)xqc_downloader_stop(xplayer->downloader);
    }
    return NULL;
}

int
xqc_player_start_consumer(void *arg)
{
    xqc_player_ctx_t *xplayer = (xqc_player_ctx_t *)arg;
    if (!xplayer || xqc_player_is_stopping(xplayer)) {
        return -1;
    }

    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &xplayer->consumer_thread_started, &expected, 1,
            memory_order_acq_rel, memory_order_acquire)) {
        return 0;
    }

    xqc_log_set_start_now();
    xqc_consumer_init_user_ops(xplayer);
    int create_rc = pthread_create(&xplayer->consumer_tid, NULL,
                                   xqc_player_consumer_thread, xplayer);
    if (create_rc != 0) {
        atomic_store_explicit(&xplayer->consumer_thread_started, 0,
                              memory_order_release);
        LOGE("Consumer", "pthread_create failed: %d", create_rc);
        return -1;
    }

#if defined(__linux__) && !defined(__ANDROID__)
    int main_cpu = sched_getcpu();
    if (main_cpu < 0) {
        perror("sched_getcpu");
        main_cpu = 0;
    }

    int ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int cons_cpu = (main_cpu + 1) % ncpu;

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cons_cpu, &cpuset);

    int s = pthread_setaffinity_np(xplayer->consumer_tid, sizeof(cpuset),
                                   &cpuset);
    if (s != 0) {
        LOGE("Consumer", "Pthread set affinity_np failed: %d", s);
    } else {
        LOGI("Consumer", "consumer thread pinned to cpu %d (main on %d)",
             cons_cpu, main_cpu);
    }
#endif
    return 0;
}

void
xqc_player_request_stop(xqc_player_ctx_t *xplayer)
{
    if (!xplayer) {
        return;
    }

    atomic_store_explicit(&xplayer->stop_requested, 1, memory_order_release);
    if (xplayer->downloader) {
        (void)xqc_downloader_stop(xplayer->downloader);
    }
}

int
xqc_player_join_consumer(xqc_player_ctx_t *xplayer)
{
    if (!xplayer
        || !atomic_load_explicit(&xplayer->consumer_thread_started,
                                 memory_order_acquire)) {
        return 0;
    }
    if (pthread_equal(pthread_self(), xplayer->consumer_tid)) {
        return -1;
    }

    int rc = pthread_join(xplayer->consumer_tid, NULL);
    if (rc == 0) {
        atomic_store_explicit(&xplayer->consumer_thread_started, 0,
                              memory_order_release);
    }
    return rc;
}
