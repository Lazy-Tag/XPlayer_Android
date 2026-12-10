#ifndef XPLAYER_CTX_H
#define XPLAYER_CTX_H

#include "xplayer_util.h"
#include "xplayer_types.h"
#include "xqc_abr_bandwidth_estimator.h"
#include "xqc_args.h"
#include "xqc_request_queue.h"
#include "xqc_smdp_allocation_worker.h"
#include "xqc_video_buffer.h"
#include "xplayer_user_ops.h"
#include "xplayer_transfer.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct xqc_abr_decision_s {
    int video_index;
    int chunk_index;
    int rep_index;
} xqc_abr_decision_t;

typedef struct xqc_abr_decision_trace_s {
    xqc_abr_decision_t *items;
    size_t count;
    int enabled;
} xqc_abr_decision_trace_t;

typedef struct xqc_gamora_policy_model_s xqc_gamora_policy_model_t;
typedef struct xqc_gamora_policy_executor_s xqc_gamora_policy_executor_t;

struct xqc_player_ctx_s {
    xqc_video_ctx_t *videos[VIDEO_SIZE];

    xqc_player_video_cfg_t config;

    xqc_abr_ctx_t    *abr;
    xqc_downloader_t *downloader;
    xqc_gamora_policy_model_t *gamora_policy;
    xqc_gamora_policy_executor_t *gamora_policy_executor;

    const char          *base_url;
    const char          *source_urls[VIDEO_SIZE];
    const char          *source_base_urls[VIDEO_SIZE];
    size_t               source_count;
    const xqc_player_http_header_t *source_headers[VIDEO_SIZE];
    size_t source_header_counts[VIDEO_SIZE];
    xqc_player_buffer_t  init_buffer;
    xqc_mpd_ctx_t       *mpd;
    xqc_player_buffer_t  source_mpd_buffers[VIDEO_SIZE];
    xqc_mpd_ctx_t       *source_mpds[VIDEO_SIZE];
    /* One fixed audio representation per physical source. Audio is fetched
     * only as a companion to an already selected video chunk and never enters
     * the preload/ABR request queue. -1 means the MPD has no audio track. */
    int                  audio_rep_indices[VIDEO_SIZE];
    int                  metadata_init_expected;
    int                  metadata_init_completed;

    xqc_request_queue_t    request_queue;
    xqc_allocation_async_t alloc_async;

    double           video_bw_allocation[VIDEO_SIZE];
    _Atomic size_t   total_bandwidth;
    _Atomic uint64_t last_allocation_update_key;
    _Atomic uint64_t last_allocation_buffer_msec;
    _Atomic uint64_t qoe_allocation_version;
    _Atomic uint64_t avg_response_header_rtt_usec;

    _Atomic int curr_index;
    double      duration;

    xqc_user_op_plan_t user_op_plans[XPLAYER_PLAY_VIDEO_COUNT];
    uint64_t           user_op_plan_signature;
    int                user_ops_scheduled;
    int                user_ops_executed;
    _Atomic int        user_ops_forced_video;

    int              inflight_chunks;
    _Atomic uint64_t next_request_seq;
    _Atomic uint64_t active_request_epoch;
    _Atomic int      first_chunk_completed;
    _Atomic uint64_t visit_epochs[VIDEO_SIZE];

    xqc_player_transfer_observer_t transfer_observer;
    _Atomic uint64_t telemetry_last_playback_us;
    _Atomic uint64_t telemetry_last_playback_key;

    size_t           amphi_abr_pos_recv_size[VIDEO_SIZE];
    double           amphi_abr_video_bw_mbps[VIDEO_SIZE];
    int              amphi_abr_video_bw_valid[VIDEO_SIZE];
    double           amphi_abr_pos_ratio_hist[XQC_ABR_TP_WIN_LEN][VIDEO_SIZE];
    double           amphi_abr_pos_ratio_avg[VIDEO_SIZE];
    int              amphi_abr_pos_ratio_valid[VIDEO_SIZE];
    int              amphi_abr_pos_ratio_len;
    xqc_usec_t       amphi_abr_video_last_ts;
    _Atomic int      video_cancelled_for_bw[VIDEO_SIZE];

    pthread_t        retry_tid;
    _Atomic int      retry_thread_started;
    _Atomic int      retry_thread_stop;
    _Atomic uint64_t idle_start_ts;
    _Atomic uint64_t idle_time_usec;

    pthread_t        consumer_tid;
    _Atomic int      consumer_thread_started;
    _Atomic int      stop_requested;
    _Atomic int      playback_completed;

    xqc_abr_decision_trace_t abr_decision_trace;

    double played_time;
    size_t rebuffering_time;
    size_t ttff_time;

    double task_finish_total_sec;
    int    task_finish_count;

    size_t consume_size;
    size_t recv_size;
};

#endif /* XPLAYER_CTX_H */
