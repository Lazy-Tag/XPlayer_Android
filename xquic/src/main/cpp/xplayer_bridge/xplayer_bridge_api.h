#ifndef XPLAYER_BRIDGE_API_H
#define XPLAYER_BRIDGE_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XPLAYER_BRIDGE_ABI_VERSION 1u

#if defined(__GNUC__)
#define XPLAYER_BRIDGE_EXPORT __attribute__((visibility("default")))
#else
#define XPLAYER_BRIDGE_EXPORT
#endif

typedef struct xplayer_segment_store_s xplayer_segment_store_t;

typedef enum xplayer_bridge_result_e {
    XPLAYER_BRIDGE_OK = 0,
    XPLAYER_BRIDGE_EOF = -1,
    XPLAYER_BRIDGE_INVALID_ARGUMENT = -2,
    XPLAYER_BRIDGE_NOT_FOUND = -3,
    XPLAYER_BRIDGE_CLOSED = -4,
    XPLAYER_BRIDGE_IO_ERROR = -5,
    XPLAYER_BRIDGE_INVALID_STATE = -6,
    XPLAYER_BRIDGE_NO_MEMORY = -7,
    XPLAYER_BRIDGE_CORE_UNAVAILABLE = -8,
    XPLAYER_BRIDGE_CANCELLED = -9,
    XPLAYER_BRIDGE_ABI_MISMATCH = -10,
} xplayer_bridge_result_t;

typedef enum xplayer_playback_mode_e {
    XPLAYER_PLAYBACK_SEEDED_SIMULATION = 0,
    XPLAYER_PLAYBACK_INTERACTIVE = 1,
} xplayer_playback_mode_t;

typedef enum xplayer_algorithm_e {
    XPLAYER_ALGORITHM_DASHLET = 0,
    XPLAYER_ALGORITHM_DELOAD = 1,
    XPLAYER_ALGORITHM_GAMORA = 2,
    XPLAYER_ALGORITHM_AMPHI = 3,
} xplayer_algorithm_t;

typedef enum xplayer_network_type_e {
    XPLAYER_NETWORK_WIFI = 0,
    XPLAYER_NETWORK_CELLULAR = 1,
    XPLAYER_NETWORK_OTHER = 2,
} xplayer_network_type_t;

typedef struct xplayer_http_header_s {
    const char *name;
    const char *value;
} xplayer_http_header_t;

typedef struct xplayer_video_source_s {
    const char *mpd_url;
    const char *base_url;
    const xplayer_http_header_t *headers;
    size_t header_count;
} xplayer_video_source_t;

/*
 * All pointed-to storage is owned by the bridge and remains valid until
 * provider destroy() returns. A provider may borrow it for that lifetime.
 */
typedef struct xplayer_bridge_config_s {
    size_t struct_size;
    xplayer_playback_mode_t playback_mode;
    xplayer_algorithm_t algorithm;
    uint64_t seed;
    int32_t reinjection;
    int32_t enable_synthetic_user_ops;
    int32_t simulation_video_count;
    int32_t simulation_play_count;
    const xplayer_video_source_t *sources;
    size_t source_count;
    const char *switch_model_dir;
    const char *cache_dir;
    const char *trace_path;
    const char *gamora_socket_path;
    xplayer_segment_store_t *segment_store;
    /* Optional v1 extension; Android requires it when algorithm=GAMORA. */
    const char *gamora_model_path;
} xplayer_bridge_config_t;

typedef enum xplayer_event_type_e {
    XPLAYER_EVENT_METADATA_READY = 1,
    XPLAYER_EVENT_PLAYBACK_SNAPSHOT = 2,
    XPLAYER_EVENT_DOWNLOAD_SNAPSHOT = 3,
    XPLAYER_EVENT_DECISION = 4,
    XPLAYER_EVENT_FINAL_METRICS = 5,
    XPLAYER_EVENT_COMPLETED = 6,
    XPLAYER_EVENT_ERROR = 7,
    XPLAYER_EVENT_LOG = 8,
    XPLAYER_EVENT_SEGMENT_AVAILABLE = 9,
} xplayer_event_type_t;

/*
 * XPLAYER_EVENT_PLAYBACK_SNAPSHOT payload (UTF-8 JSON, schemaVersion=1):
 *   videoIndex, visitEpoch, playedTimeSec, bufferedTimeSec,
 *   currentVideoTtffSec, totalTtffSec,
 *   rebufferingTimeSec, representationIndex, chunkIndex, consumedIndex,
 *   transIndex, buffering, paused.
 * arg0=videoIndex, arg1=visitEpoch, value=bufferedTimeSec.
 *
 * XPLAYER_EVENT_DOWNLOAD_SNAPSHOT payload (UTF-8 JSON, schemaVersion=1):
 *   snapshotSequence (strictly increasing when snapshots are constructed per
 *   session; callbacks from different producer threads may arrive out of
 *   order, so consumers must discard values <= the last accepted value),
 *   videoCount,
 *   chunkCount, currentVideoIndex, inflight, queueSize,
 *   receivedBytes (media body), transportReceivedBytes (all bodies),
 *   consumedBytes, qoe, qoeValid, wasteRate, wasteRateValid,
 *   activeVideoIndex, activeChunkIndex, activeRepresentationIndex and
 *   cacheSequence.  When cacheSequence changes, the same event also carries
 *   row-major chunkStates and chunkRepresentations arrays of exactly
 *   videoCount*chunkCount entries.  Array omission means "unchanged".
 * Cache states are 0=EMPTY, 1=QUEUED, 2=INFLIGHT, 3=DONE,
 * 4=CONSUMED, 5=FAILED; an unknown representation is -1.
 * arg0=receivedBytes, arg1=consumedBytes, value=wasteRate.
 * All uint64-backed JSON/event values saturate at INT64_MAX on this wire ABI;
 * provider-internal counters and epochs retain their full uint64 range.
 *
 * XPLAYER_EVENT_SEGMENT_AVAILABLE is emitted only for a successfully stored
 * media chunk; manifest and initialization transfers never use this event.
 */

/*
 * XPLAYER_EVENT_DECISION encoding:
 *   arg0    = visit_epoch
 *   arg1    = (uint32_t(video_index) << 32) | uint32_t(chunk_index)
 *   value   = representation_index
 *   payload = UTF-8 DASH Representation@id (not NUL-terminated)
 */
typedef struct xplayer_event_s {
    size_t struct_size;
    xplayer_event_type_t type;
    int64_t arg0;
    int64_t arg1;
    double value;
    const uint8_t *payload;
    size_t payload_size;
} xplayer_event_t;

typedef void (*xplayer_event_callback_fn)(void *opaque,
                                          const xplayer_event_t *event);

/*
 * on_event may be invoked by more than one provider-owned producer thread;
 * event and payload storage are valid only for the duration of the call.
 * The callback must copy/queue the event and return.  It must not synchronously
 * call this provider's playback_event(), request_stop(), join(), or destroy()
 * entry points.  The Android bridge follows this rule by posting to its main
 * Handler before invoking application code.
 */
typedef struct xplayer_bridge_callbacks_s {
    size_t struct_size;
    void *opaque;
    xplayer_event_callback_fn on_event;
} xplayer_bridge_callbacks_t;

typedef enum xplayer_playback_event_type_e {
    XPLAYER_PLAYBACK_EVENT_FIRST_FRAME = 1,
    XPLAYER_PLAYBACK_EVENT_POSITION = 2,
    XPLAYER_PLAYBACK_EVENT_BUFFERING_START = 3,
    XPLAYER_PLAYBACK_EVENT_BUFFERING_END = 4,
    XPLAYER_PLAYBACK_EVENT_PAUSE = 5,
    XPLAYER_PLAYBACK_EVENT_RESUME = 6,
    XPLAYER_PLAYBACK_EVENT_SEEK_TO = 7,
    XPLAYER_PLAYBACK_EVENT_SET_SPEED = 8,
    XPLAYER_PLAYBACK_EVENT_NAVIGATE = 9,
    XPLAYER_PLAYBACK_EVENT_ENDED = 10,
    XPLAYER_PLAYBACK_EVENT_BACKGROUND = 11,
    XPLAYER_PLAYBACK_EVENT_FOREGROUND = 12,
} xplayer_playback_event_type_t;

typedef struct xplayer_playback_event_s {
    size_t struct_size;
    xplayer_playback_event_type_t type;
    uint64_t visit_epoch;
    int32_t video_index;
    int32_t reserved;
    int64_t monotonic_time_us;
    int64_t media_position_us;
    double playback_speed;
} xplayer_playback_event_t;

/*
 * Provider ABI implemented by the native player port. request_stop() must be
 * non-destructive and idempotent. join() must wait until all provider-owned
 * callbacks and SegmentStore writers have stopped before returning.
 */
typedef struct xplayer_bridge_api_v1_s {
    uint32_t abi_version;
    size_t struct_size;
    int (*create)(const xplayer_bridge_config_t *config,
                  const xplayer_bridge_callbacks_t *callbacks,
                  void **out_session);
    int (*start_async)(void *session);
    int (*request_stop)(void *session);
    int (*join)(void *session);
    void (*destroy)(void *session);
    int (*update_network)(void *session,
                          xplayer_network_type_t network_type,
                          int available,
                          uint64_t network_handle);
    int (*playback_event)(void *session,
                          const xplayer_playback_event_t *event);
} xplayer_bridge_api_v1_t;

/*
 * This is intentionally a weak integration boundary in the JNI bridge. A
 * build without the core provider still compiles and returns
 * XPLAYER_BRIDGE_CORE_UNAVAILABLE from start/update/event calls.
 */
XPLAYER_BRIDGE_EXPORT const xplayer_bridge_api_v1_t *
xplayer_bridge_get_api_v1(void);

#ifdef __cplusplus
}
#endif

#endif /* XPLAYER_BRIDGE_API_H */
