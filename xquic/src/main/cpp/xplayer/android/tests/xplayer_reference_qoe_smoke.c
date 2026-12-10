#include "xplayer_qoe.h"

#include "xplayer_ctx.h"
#include "xplayer_idle_checker.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xqc_video_ctx.h"

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>

double
xqc_abr_max_bitrate_mbps(const double *bitrates_kbps,
                         int rates_count,
                         double fallback_mbps)
{
    double result = fallback_mbps;
    for (int i = 0; bitrates_kbps && i < rates_count; ++i) {
        double candidate = bitrates_kbps[i] / 1000.0;
        if (candidate > result) result = candidate;
    }
    return result;
}

double
xqc_abr_switch_penalty_mbps(double bitrate_delta_mbps)
{
    return fabs(bitrate_delta_mbps);
}

double
xqc_player_get_idle_time_s(xqc_player_ctx_t *player)
{
    (void)player;
    return 1.25;
}

static void
assert_close(double expected, double actual)
{
    assert(fabs(expected - actual) < 1e-9);
}

int
main(void)
{
    xqc_player_ctx_t player;
    xqc_abr_ctx_t abr;
    xqc_video_ctx_t videos[XPLAYER_PLAY_VIDEO_COUNT];
    int bitrates[XPLAYER_PLAY_VIDEO_COUNT][2];
    memset(&player, 0, sizeof(player));
    memset(&abr, 0, sizeof(abr));
    memset(videos, 0, sizeof(videos));

    abr.bitrate_nums = 2;
    abr.bitrates[0] = 1000.0;
    abr.bitrates[1] = 3000.0;
    player.abr = &abr;
    player.played_time = 2.0;
    player.recv_size = 1234;
    player.task_finish_total_sec = 4.0;
    player.task_finish_count = 2;

    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; ++i) {
        bitrates[i][0] = -1;
        bitrates[i][1] = -1;
        videos[i].rep_count = 2;
        videos[i].rep_bitrates_kbps[0] = 1000.0;
        videos[i].rep_bitrates_kbps[1] = 3000.0;
        videos[i].chunk_count = 2;
        videos[i].bitrates = bitrates[i];
        atomic_init(&videos[i].consumed_index, -1);
        player.videos[i] = &videos[i];
    }
    /* Video 1 has a different ladder maximum. Its TTFF penalty must use 5.5
     * Mbps without changing video 0's 3.0 Mbps rebuffer penalty. */
    videos[1].rep_bitrates_kbps[1] = 5500.0;

    bitrates[0][0] = 0;
    bitrates[0][1] = 1;
    atomic_store_explicit(&videos[0].consumed_index, 1,
                          memory_order_release);
    videos[0].video_ts = 4.0;
    videos[0].stats.played_time = 2.0;
    videos[0].stats.bitrate_sum = 4.0;
    videos[0].stats.vmaf_sum = 160.0;
    videos[0].stats.rebuffering_time = 500;
    /* A stale first-video sample must be suppressed by the final collector. */
    videos[0].stats.ttff_time = 250;
    videos[0].stats.consume_size = 750;
    videos[0].stats.recv_size = 1000;
    /* TTFF begins with the second logical video. */
    videos[1].stats.ttff_time = 250;

    xqc_player_reference_qoe_t qoe;
    assert(xqc_player_collect_reference_qoe(&player, &qoe) == 0);
    assert(qoe.video_count == XPLAYER_PLAY_VIDEO_COUNT);
    assert_close(-0.2875, qoe.qoe);
    assert_close(0.2, qoe.avg_bitrate_mbps);
    assert_close(8.0, qoe.avg_vmaf);
    assert_close(0.2, qoe.switch_penalty);
    assert_close(0.05, qoe.rebuffering_time_sec);
    assert_close(0.025, qoe.ttff_sec);
    assert_close(2.0, qoe.played_time_sec);
    assert_close(0.25, qoe.waste_rate);
    assert_close(2000.0, qoe.consume_time_ms);
    assert_close(4000.0, qoe.recv_video_time_ms);
    assert(qoe.received_bytes == 1234);
    assert(qoe.consume_bytes == 750);
    assert(qoe.recv_video_bytes == 1000);
    assert_close(1.25, qoe.idle_time_sec);
    assert_close(2.0, qoe.avg_task_time_sec);

    assert(qoe.videos[0].video_index == 0);
    assert(qoe.videos[0].consumed_index == 1);
    assert_close(-1.5, qoe.videos[0].qoe);
    assert_close(2.0, qoe.videos[0].bitrate_mbps);
    assert_close(80.0, qoe.videos[0].vmaf);
    assert_close(2.0, qoe.videos[0].switch_penalty);
    assert_close(0.0, qoe.videos[0].ttff_sec);
    assert_close(0.25, qoe.videos[0].waste_rate);
    assert_close(-1.375, qoe.videos[1].qoe);
    assert_close(0.25, qoe.videos[1].ttff_sec);

    /* Reference uses the synthetic user-op penalty instead of bitrate deltas. */
    player.config.enable_user_ops = 1;
    videos[0].stats.user_ops_switch_penalty = 0.75;
    assert(xqc_player_collect_reference_qoe(&player, &qoe) == 0);
    assert_close(-0.1625, qoe.qoe);
    assert_close(0.075, qoe.switch_penalty);
    assert_close(-0.25, qoe.videos[0].qoe);
    assert_close(0.75, qoe.videos[0].switch_penalty);

    videos[0].stats.vmaf_sum = NAN;
    assert(xqc_player_collect_reference_qoe(&player, &qoe) != 0);
    return 0;
}
