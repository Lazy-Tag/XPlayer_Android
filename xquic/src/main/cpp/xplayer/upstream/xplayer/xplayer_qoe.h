#ifndef XPLAYER_QOE_H
#define XPLAYER_QOE_H

#include "xplayer_config.h"
#include "xplayer_types.h"

#include <stdint.h>

typedef struct xqc_player_reference_qoe_video_s {
    int video_index;
    int consumed_index;
    double qoe;
    double bitrate_mbps;
    double vmaf;
    double rebuffering_time_sec;
    double switch_penalty;
    double ttff_sec;
    double waste_rate;
    double consume_time_ms;
    double recv_video_time_ms;
    uint64_t consume_bytes;
    uint64_t recv_bytes;
} xqc_player_reference_qoe_video_t;

/*
 * Structured form of reference/player/xplayer/xplayer_consumer.c::
 * xqc_log_qoe(). Both the textual log and Android report serialization use
 * this snapshot so their formulas cannot drift apart.
 */
typedef struct xqc_player_reference_qoe_s {
    int video_count;
    double qoe;
    double avg_bitrate_mbps;
    double avg_vmaf;
    double switch_penalty;
    double rebuffering_time_sec;
    double ttff_sec;
    double played_time_sec;
    double waste_rate;
    double consume_time_ms;
    double recv_video_time_ms;
    uint64_t received_bytes;
    uint64_t consume_bytes;
    uint64_t recv_video_bytes;
    double idle_time_sec;
    double avg_task_time_sec;
    xqc_player_reference_qoe_video_t videos[XPLAYER_PLAY_VIDEO_COUNT];
} xqc_player_reference_qoe_t;

int xqc_player_collect_reference_qoe(
    xqc_player_ctx_t *player, xqc_player_reference_qoe_t *out);

#endif /* XPLAYER_QOE_H */
