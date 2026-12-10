#ifndef XQC_VIDEO_CTX_H
#define XQC_VIDEO_CTX_H

#include <stdatomic.h>
#include <pthread.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdbool.h>
#include <math.h>
#include <xquic/xquic_typedef.h>

#include "xplayer_types.h"
#include "xplayer_config.h"

#include "xqc_video_buffer.h"

/* ---- 一些宏定义 ---- */
#define META_LEN           4096
#define DASH_MAX_REQ       2
#define VIDEO_SOURCE_INDEX 0
#define MIN_MOOF_DATA      8192
struct xqc_chunk_info_s;
typedef struct xqc_chunk_info_s xqc_chunk_info_t;

typedef enum xqc_chunk_state_s {
    /* not requested/downloaded */
    XQC_CHUNK_PENDING,
    /* request body is in flight, but media metadata is not initialized yet */
    XQC_CHUNK_INFLIGHT,
    /* request body is in flight, metadata initialized and frames can stream */
    XQC_CHUNK_INIT_FINISH,
    /* request body has been fully received */
    XQC_CHUNK_DOWNLOADED,
} xqc_chunk_state_t;

typedef enum xqc_video_state_s {
    XQC_VIDEO_PAUSING,
    XQC_VIDEO_TRANSMITTING,
    XQC_VIDEO_FINISH,
} xqc_video_state_t;

typedef struct xqc_chunk_s {
    xqc_player_buffer_t       data;
    xqc_chunk_info_t         *chunk_info;
    xqc_mpd_representation_t *rep;

    _Atomic xqc_chunk_state_t state;

    size_t                    next_frame_thr;
    size_t                    next_frame_idx;

    size_t                    request_size;
    size_t                    recv_size;
    uint64_t                  request_seq;
    /* Six-action ABR decision, distinct from rep's per-video local index. */
    int                       abr_rep_index;
    _Atomic int               first_frame_ready;
    _Atomic int               pipeline_triggered;
} xqc_chunk_t;

typedef struct xqc_video_stats_s {
    size_t recv_size;
    size_t consume_size;

    double bitrate_sum;
    double vmaf_sum;
    double played_time;
    double user_ops_switch_penalty;
    int    user_ops_last_rep;
    int    user_ops_has_last_rep;
    size_t rebuffering_time;
    size_t ttff_time;
} xqc_video_stats_t;

typedef struct xqc_video_ctx_s {
    xqc_chunk_t                 **chunks;
    xqc_player_ctx_t             *player;

    double                        wall_ts;
    double                        video_ts;
    double                        played_ts;

    double                        buffered_time;
    double                        played_time;

    _Atomic int                   consumed_index;
    _Atomic int                   trans_index;
    uint64_t                      stream_id;

    int                           rep_init_size;
    int                           rep_count;
    int                           chunk_count;
    double                        rep_bitrates_kbps[
                                      XPLAYER_MAX_VIDEO_REPRESENTATIONS];

    int                          *bitrates;
    xqc_switch_model_t           *switch_model;
    xqc_switch_model_t           *smdp_switch_model;
    _Atomic xqc_video_state_t     state;

    int                           last_rep_index;
    xqc_video_stats_t             stats;
} xqc_video_ctx_t;

void xqc_video_chunk_free(xqc_video_ctx_t *video_ctx, uint32_t chunk_idx);
int  xqc_video_update(xqc_video_ctx_t *video_ctx, size_t chunk_idx);
double xqc_video_refresh_buffered_time(xqc_video_ctx_t *video_ctx,
                                       double chunk_duration_s);
void xqc_video_clone(const xqc_video_ctx_t *src, xqc_video_ctx_t *dst);
void xqc_video_chunks_free(xqc_video_ctx_t *video_ctx);
void xqc_video_free(xqc_video_ctx_t *video_ctx);
bool xqc_video_should_switch(const xqc_video_ctx_t *video_ctx, double t_video);
xqc_chunk_state_t xqc_video_get_chunk_state(const xqc_video_ctx_t *video_ctx,
                                            int chunk_idx);
int xqc_chunk_state_is_inflight(xqc_chunk_state_t state);
int xqc_chunk_state_is_playable(xqc_chunk_state_t state);
int xqc_chunk_state_is_downloaded(xqc_chunk_state_t state);
int xqc_video_update_first_frame_ready(xqc_video_ctx_t *video_ctx,
                                       int chunk_idx);
int xqc_video_chunk_first_frame_ready(const xqc_video_ctx_t *video_ctx,
                                      int chunk_idx);
int xqc_video_next_pending_chunk_index(const xqc_video_ctx_t *video_ctx);
int xqc_video_get_inflight_chunk_index(const xqc_video_ctx_t *video_ctx);

#endif /* XQC_VIDEO_CTX_H */
