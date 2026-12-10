#ifndef XPLAYER_TRANSFER_H
#define XPLAYER_TRANSFER_H

#include <stddef.h>
#include <stdint.h>

typedef enum xqc_player_transfer_kind_e {
    XQC_PLAYER_TRANSFER_MANIFEST = 0,
    XQC_PLAYER_TRANSFER_INITIALIZATION = 1,
    XQC_PLAYER_TRANSFER_MEDIA = 2,
    XQC_PLAYER_TRANSFER_AUDIO_INITIALIZATION = 3,
    XQC_PLAYER_TRANSFER_AUDIO_MEDIA = 4,
} xqc_player_transfer_kind_t;

/*
 * Immutable description of one HTTP response body.  String storage is only
 * valid for the duration of begin(); observers that need it later must copy
 * it.  Byte ranges use an absolute, half-open [start, start + length) form.
 */
typedef struct xqc_player_transfer_info_s {
    xqc_player_transfer_kind_t kind;
    int video_index;
    int chunk_index;
    int representation_index;
    uint64_t visit_epoch;
    const char *uri;
    const char *representation_id;
    int64_t range_start;
    int64_t range_length;
} xqc_player_transfer_info_t;

/*
 * A compact, immutable progress sample produced by the synthetic renderer.
 * The Android adapter consumes this directly instead of sampling the mutable
 * player/video graph from another thread.  Samples are rate limited by the
 * producer to XQC_PLAYER_TELEMETRY_INTERVAL_US, except for video/chunk and
 * buffering transitions which are delivered immediately.
 */
#define XQC_PLAYER_TELEMETRY_INTERVAL_US 100000u

typedef enum xqc_player_cache_state_e {
    XQC_PLAYER_CACHE_EMPTY = 0,
    XQC_PLAYER_CACHE_QUEUED = 1,
    XQC_PLAYER_CACHE_INFLIGHT = 2,
    XQC_PLAYER_CACHE_DONE = 3,
    XQC_PLAYER_CACHE_CONSUMED = 4,
    XQC_PLAYER_CACHE_FAILED = 5,
} xqc_player_cache_state_t;

typedef struct xqc_player_playback_telemetry_s {
    int video_index;
    int chunk_index;
    int representation_index;
    int consumed_index;
    int trans_index;
    int buffering;
    uint64_t visit_epoch;
    uint64_t consumed_bytes;
    uint64_t estimated_bandwidth_bps;
    double played_time_sec;
    double buffered_time_sec;
    double rebuffering_time_sec;
    /** Exact TTFF accumulated for the active logical video. */
    double current_video_ttff_sec;
    /** Exact run-cumulative TTFF before the final report's video-count average. */
    double total_ttff_sec;
    double qoe;
} xqc_player_playback_telemetry_t;

typedef struct xqc_player_queue_telemetry_s {
    int video_index;
    int chunk_index;
    int representation_index;
} xqc_player_queue_telemetry_t;

typedef struct xqc_player_transfer_observer_s {
    void *opaque;
    void *(*begin)(void *opaque, const xqc_player_transfer_info_t *info);
    int (*append)(void *opaque, void *transfer, const uint8_t *data,
                  size_t length);
    void (*complete)(void *opaque, void *transfer, int error_code,
                     int cancelled);
    void (*playback_progress)(
        void *opaque, const xqc_player_playback_telemetry_t *telemetry);
    void (*chunk_state)(void *opaque, int video_index, int chunk_index,
                        int representation_index, int state);
    void (*scheduler_state)(
        void *opaque, int inflight,
        const xqc_player_queue_telemetry_t *queue, size_t queue_size);
    /**
     * Immutable snapshot of the bandwidth ratios that are also serialized
     * into the connection QoE state. The callback runs only after a complete
     * allocation result has been published.
     */
    void (*bandwidth_allocation)(
        void *opaque, uint64_t allocation_version,
        const double *ratios, size_t ratio_count);
    /** Smoothed application-byte receive rate for every active QUIC path. */
    void (*path_bandwidths)(
        void *opaque, const uint64_t *path_ids,
        const uint64_t *bandwidth_bps, size_t path_count);
} xqc_player_transfer_observer_t;

#endif /* XPLAYER_TRANSFER_H */
