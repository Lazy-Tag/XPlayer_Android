#include "xplayer_bridge_api.h"
#include "xplayer_segment_store.h"
#include "xplayer_android_transfer_policy.h"

#include "xplayer_consumer.h"
#include "xplayer_ctx.h"
#include "xplayer_idle_checker.h"
#include "xplayer_init.h"
#include "xplayer_request.h"
#include "xplayer_transfer.h"
#include "xqc_abr_amphi.h"
#include "xqc_abr_common.h"
#include "xqc_abr_dashlet_mpc.h"
#include "xqc_abr_deload.h"
#include "xqc_abr_gamora.h"
#include "xqc_abr_util.h"
#include "xqc_args.h"
#include "xqc_downloader.h"
#include "xqc_preload.h"
#include "xqc_smdp_allocation_worker.h"
#include "xqc_video_ctx.h"
#include "xplayer_log.h"
#include "xplayer_config.h"

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct xpa_writer_link_s {
    xplayer_segment_writer_t *writer;
    int video_index;
    uint64_t visit_epoch;
    struct xpa_writer_link_s *next;
} xpa_writer_link_t;

typedef struct xpa_generation_s {
    int video_index;
    uint64_t visit_epoch;
    struct xpa_generation_s *next;
} xpa_generation_t;

typedef struct xpa_transfer_s {
    xqc_player_transfer_kind_t kind;
    int video_index;
    int chunk_index;
    int representation_index;
    uint64_t visit_epoch;
    char *uri;
    char *representation_id;
    int64_t range_start;
    int64_t range_length;

    uint8_t *data;
    size_t size;
    size_t capacity;
    int terminal;
    int error_code;
    int cancelled;
    xpa_writer_link_t *writers;
    xpa_generation_t *generations;
    struct xpa_transfer_s *next;
} xpa_transfer_t;

#define XPA_NETWORK_SLOT_COUNT 3
#define XPA_MAX_PATH_BANDWIDTH_COUNT 8

/* Keep the Android experiment runtime aligned with the default invocation
 * built by reference/exp/qoe_test.py.  The Python runner explicitly passes
 * -J 3, -u 0.25, -c c, and -K 0.7, overriding the other C defaults. */
#define XPA_QOE_TEST_SMDP_K 3
#define XPA_QOE_TEST_AMPHI_MIN_PLAY_PROB 0.25
#define XPA_QOE_TEST_MP_ACK_K 0.7

typedef struct xpa_network_snapshot_s {
    int available[XPA_NETWORK_SLOT_COUNT];
    uint64_t handles[XPA_NETWORK_SLOT_COUNT];
    uint64_t generations[XPA_NETWORK_SLOT_COUNT];
} xpa_network_snapshot_t;

typedef struct xplayer_android_session_s {
    xplayer_bridge_config_t config;
    xplayer_bridge_callbacks_t callbacks;
    xqc_player_client_args_t args;
    xqc_player_ctx_t *player;

    pthread_t worker_tid;
    pthread_mutex_t lock;
    pthread_cond_t join_cond;
    pthread_mutex_t transfer_lock;
    pthread_mutex_t telemetry_lock;
    int worker_started;
    int worker_joining;
    int worker_joined;
    int worker_result;
    int playback_loop_ready;
    struct xpa_playback_task_s *pending_playback_tasks;
    _Atomic int stop_requested;
    _Atomic int callbacks_enabled;
    _Atomic int transfers_closed;

    xplayer_segment_store_t *segment_store;
    xpa_transfer_t *transfers;
    xqc_player_http_header_t *owned_source_headers[VIDEO_SIZE];
    size_t owned_source_header_counts[VIDEO_SIZE];
    char *owned_source_urls[VIDEO_SIZE];
    char *owned_source_base_urls[VIDEO_SIZE];

    int network_available[XPA_NETWORK_SLOT_COUNT];
    uint64_t network_handles[XPA_NETWORK_SLOT_COUNT];
    uint64_t network_generations[XPA_NETWORK_SLOT_COUNT];

    uint64_t current_visit_epoch;
    int current_video_index;
    uint64_t last_monotonic_time_us;
    int paused;
    int backgrounded;
    int buffering;
    int first_frame_seen;
    uint64_t buffering_active_start_us;
    uint64_t buffering_accumulated_us;
    int64_t media_positions_us[VIDEO_SIZE];
    double playback_speed;

    int telemetry_video_count;
    int telemetry_chunk_count;
    int *telemetry_chunk_states;
    int *telemetry_chunk_representations;
    uint64_t telemetry_cache_sequence;
    uint64_t telemetry_last_cache_emitted_sequence;
    uint64_t telemetry_snapshot_sequence;
    int telemetry_force_cache_pending;
    uint64_t telemetry_last_download_emit_us;
    uint64_t telemetry_last_playback_emit_us;
    uint64_t telemetry_transport_received_bytes;
    uint64_t telemetry_media_received_bytes;
    uint64_t telemetry_consumed_bytes;
    uint64_t telemetry_estimated_bandwidth_bps;
    size_t telemetry_path_bandwidth_count;
    uint64_t telemetry_path_ids[XPA_MAX_PATH_BANDWIDTH_COUNT];
    uint64_t telemetry_path_bandwidth_bps[XPA_MAX_PATH_BANDWIDTH_COUNT];
    uint64_t telemetry_allocation_version;
    size_t telemetry_allocation_count;
    double telemetry_bandwidth_allocation_ratios[VIDEO_SIZE];
    int telemetry_inflight;
    size_t telemetry_queue_size;
    int telemetry_current_video_index;
    int telemetry_active_video_index;
    int telemetry_active_chunk_index;
    int telemetry_active_representation_index;
    double telemetry_qoe;
    int telemetry_qoe_valid;
} xplayer_android_session_t;

typedef struct xpa_playback_task_s {
    xplayer_android_session_t *session;
    xplayer_playback_event_t event;
    pthread_mutex_t lock;
    pthread_cond_t done_cond;
    int done;
    int result;
    struct xpa_playback_task_s *next;
} xpa_playback_task_t;

static const char *
xpa_mode_name(xplayer_playback_mode_t mode)
{
    switch (mode) {
    case XPLAYER_PLAYBACK_SEEDED_SIMULATION: return "seeded_simulation";
    case XPLAYER_PLAYBACK_INTERACTIVE: return "interactive";
    default: return "unknown";
    }
}

static const char *
xpa_algorithm_name(xplayer_algorithm_t algorithm)
{
    switch (algorithm) {
    case XPLAYER_ALGORITHM_DASHLET: return "dashlet";
    case XPLAYER_ALGORITHM_DELOAD: return "deload";
    case XPLAYER_ALGORITHM_GAMORA: return "gamora";
    case XPLAYER_ALGORITHM_AMPHI: return "amphi";
    default: return "unknown";
    }
}

static const char *
xpa_network_kind_name(xplayer_network_type_t network_type)
{
    switch (network_type) {
    case XPLAYER_NETWORK_WIFI: return "wifi";
    case XPLAYER_NETWORK_CELLULAR: return "cellular";
    case XPLAYER_NETWORK_OTHER: return "other";
    default: return "unknown";
    }
}

static const char *
xpa_transfer_kind_name(xqc_player_transfer_kind_t kind)
{
    switch (kind) {
    case XQC_PLAYER_TRANSFER_MANIFEST: return "mpd";
    case XQC_PLAYER_TRANSFER_INITIALIZATION: return "init";
    case XQC_PLAYER_TRANSFER_MEDIA: return "media";
    case XQC_PLAYER_TRANSFER_AUDIO_INITIALIZATION: return "audio_init";
    case XQC_PLAYER_TRANSFER_AUDIO_MEDIA: return "audio_media";
    default: return "unknown";
    }
}

/* session->lock must be held. */
static void
xpa_unlink_playback_task_locked(xplayer_android_session_t *session,
                                xpa_playback_task_t *task)
{
    xpa_playback_task_t **link = &session->pending_playback_tasks;
    while (*link) {
        if (*link == task) {
            *link = task->next;
            task->next = NULL;
            return;
        }
        link = &(*link)->next;
    }
}

static void
xpa_finish_playback_task(xpa_playback_task_t *task, int result)
{
    if (!task || !task->session) return;
    xplayer_android_session_t *session = task->session;
    pthread_mutex_lock(&session->lock);
    xpa_unlink_playback_task_locked(session, task);
    pthread_mutex_lock(&task->lock);
    if (!task->done) {
        task->result = result;
        task->done = 1;
        pthread_cond_broadcast(&task->done_cond);
    }
    pthread_mutex_unlock(&task->lock);
    pthread_mutex_unlock(&session->lock);
}

static void
xpa_close_playback_loop(xplayer_android_session_t *session, int result)
{
    if (!session) return;
    pthread_mutex_lock(&session->lock);
    session->playback_loop_ready = 0;
    xpa_playback_task_t *task = session->pending_playback_tasks;
    session->pending_playback_tasks = NULL;
    while (task) {
        xpa_playback_task_t *next = task->next;
        task->next = NULL;
        pthread_mutex_lock(&task->lock);
        if (!task->done) {
            task->result = result;
            task->done = 1;
            pthread_cond_broadcast(&task->done_cond);
        }
        pthread_mutex_unlock(&task->lock);
        task = next;
    }
    pthread_mutex_unlock(&session->lock);
}

static char *
xpa_strdup(const char *source)
{
    if (!source) return NULL;
    size_t length = strlen(source);
    char *copy = (char *)malloc(length + 1);
    if (copy) memcpy(copy, source, length + 1);
    return copy;
}

static int
xpa_copy_string(char *destination, size_t capacity, const char *source)
{
    if (!destination || capacity == 0) return -1;
    if (!source) {
        destination[0] = '\0';
        return 0;
    }
    size_t length = strlen(source);
    if (length >= capacity) return -1;
    memcpy(destination, source, length + 1);
    return 0;
}

static void
xpa_emit(xplayer_android_session_t *session, xplayer_event_type_t type,
         int64_t arg0, int64_t arg1, double value, const char *payload)
{
    if (!session
        || !atomic_load_explicit(&session->callbacks_enabled,
                                 memory_order_acquire)
        || !session->callbacks.on_event) {
        return;
    }
    xplayer_event_t event;
    memset(&event, 0, sizeof(event));
    event.struct_size = sizeof(event);
    event.type = type;
    event.arg0 = arg0;
    event.arg1 = arg1;
    event.value = value;
    if (payload) {
        event.payload = (const uint8_t *)payload;
        event.payload_size = strlen(payload);
    }
    session->callbacks.on_event(session->callbacks.opaque, &event);
}

#define XPA_TELEMETRY_SCHEMA_VERSION 1
#define XPA_TELEMETRY_INTERVAL_US XQC_PLAYER_TELEMETRY_INTERVAL_US

static int64_t
xpa_u64_to_i64(uint64_t value)
{
    return value > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)value;
}

static size_t
xpa_u64_to_size(uint64_t value)
{
    return value > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)value;
}

static int
xpa_json_append(char *buffer, size_t capacity, size_t *offset,
                const char *format, ...)
{
    if (!buffer || !offset || *offset >= capacity) return -1;
    va_list arguments;
    va_start(arguments, format);
    int written = vsnprintf(buffer + *offset, capacity - *offset, format,
                            arguments);
    va_end(arguments);
    if (written < 0 || (size_t)written >= capacity - *offset) return -1;
    *offset += (size_t)written;
    return 0;
}

static char *
xpa_build_final_metrics_json(xqc_player_ctx_t *player,
                             uint64_t received_bytes,
                             uint64_t consumed_bytes)
{
    if (!player) return NULL;
    xqc_player_reference_qoe_t qoe;
    if (xqc_player_collect_reference_qoe(player, &qoe) != 0) return NULL;

    size_t bitrate_entries = 0;
    for (int i = 0; i < qoe.video_count; ++i) {
        int count = qoe.videos[i].consumed_index + 1;
        if (count > player->videos[i]->chunk_count) {
            count = player->videos[i]->chunk_count;
        }
        if (count > 0) bitrate_entries += (size_t)count;
    }
    if (bitrate_entries > (SIZE_MAX - 32768) / 32) return NULL;
    size_t capacity = 32768 + bitrate_entries * 32;
    char *metrics = (char *)malloc(capacity);
    if (!metrics) return NULL;
    size_t offset = 0;

    int failed = xpa_json_append(
        metrics, capacity, &offset,
        "{\"schemaVersion\":2,\"receivedBytes\":%" PRId64
        ",\"consumedBytes\":%" PRId64
        ",\"playedTimeSec\":%.6f,\"rebufferingTimeSec\":%.6f,"
        "\"referenceQoe\":{\"schemaVersion\":1,"
        "\"calculation\":\"reference_xqc_log_qoe\","
        "\"ttffPolicy\":\"video_0_zero_measure_videos_1_to_9\","
        "\"videoCount\":%d,\"qoe\":%.9f,"
        "\"avgBitrateMbps\":%.9f,\"avgVmaf\":%.9f,"
        "\"switchPenalty\":%.9f,\"rebufferingTimeSec\":%.9f,"
        "\"ttffSec\":%.9f,\"playedTimeSec\":%.9f,"
        "\"wasteRate\":%.9f,\"consumeTimeMs\":%.3f,"
        "\"recvVideoTimeMs\":%.3f,\"receivedBytes\":%" PRId64
        ",\"consumeBytes\":%" PRId64
        ",\"recvVideoBytes\":%" PRId64
        ",\"idleTimeSec\":%.9f,\"avgTaskTimeSec\":%.9f,"
        "\"qoeDetails\":[",
        xpa_u64_to_i64(received_bytes), xpa_u64_to_i64(consumed_bytes),
        player->played_time, (double)player->rebuffering_time / 1000.0,
        qoe.video_count, qoe.qoe, qoe.avg_bitrate_mbps, qoe.avg_vmaf,
        qoe.switch_penalty, qoe.rebuffering_time_sec, qoe.ttff_sec,
        qoe.played_time_sec, qoe.waste_rate, qoe.consume_time_ms,
        qoe.recv_video_time_ms, xpa_u64_to_i64(qoe.received_bytes),
        xpa_u64_to_i64(qoe.consume_bytes),
        xpa_u64_to_i64(qoe.recv_video_bytes), qoe.idle_time_sec,
        qoe.avg_task_time_sec);
    for (int i = 0; !failed && i < qoe.video_count; ++i) {
        const xqc_player_reference_qoe_video_t *detail = &qoe.videos[i];
        failed = xpa_json_append(
            metrics, capacity, &offset,
            "%s{\"video\":%d,\"qoe\":%.9f,"
            "\"bitrateMbps\":%.9f,\"vmaf\":%.9f,"
            "\"rebufferingTimeSec\":%.9f,\"switchPenalty\":%.9f,"
            "\"ttffSec\":%.9f}",
            i == 0 ? "" : ",", detail->video_index, detail->qoe,
            detail->bitrate_mbps, detail->vmaf,
            detail->rebuffering_time_sec, detail->switch_penalty,
            detail->ttff_sec);
    }
    if (!failed) {
        failed = xpa_json_append(metrics, capacity, &offset,
                                 "],\"wasteDetails\":[");
    }
    for (int i = 0; !failed && i < qoe.video_count; ++i) {
        const xqc_player_reference_qoe_video_t *detail = &qoe.videos[i];
        failed = xpa_json_append(
            metrics, capacity, &offset,
            "%s{\"video\":%d,\"wasteRate\":%.9f,"
            "\"consumeTimeMs\":%.3f,\"recvVideoTimeMs\":%.3f,"
            "\"consumeBytes\":%" PRId64 ",\"recvBytes\":%" PRId64
            ",\"consumeDataMiB\":%.9f,\"recvDataMiB\":%.9f}",
            i == 0 ? "" : ",", detail->video_index,
            detail->waste_rate, detail->consume_time_ms,
            detail->recv_video_time_ms,
            xpa_u64_to_i64(detail->consume_bytes),
            xpa_u64_to_i64(detail->recv_bytes),
            (double)detail->consume_bytes / (1024.0 * 1024.0),
            (double)detail->recv_bytes / (1024.0 * 1024.0));
    }
    if (!failed) {
        failed = xpa_json_append(metrics, capacity, &offset,
                                 "],\"bitratesMbps\":[");
    }
    for (int i = 0; !failed && i < qoe.video_count; ++i) {
        xqc_video_ctx_t *video = player->videos[i];
        failed = xpa_json_append(metrics, capacity, &offset,
                                 "%s[", i == 0 ? "" : ",");
        int limit = qoe.videos[i].consumed_index;
        if (limit >= video->chunk_count) limit = video->chunk_count - 1;
        int emitted = 0;
        for (int chunk = 0; !failed && chunk <= limit; ++chunk) {
            int rep = video->bitrates ? video->bitrates[chunk] : -1;
            if (rep < 0 || rep >= video->rep_count) {
                continue;
            }
            failed = xpa_json_append(
                metrics, capacity, &offset, "%s%.9f",
                emitted++ == 0 ? "" : ",",
                xqc_abr_video_rep_bitrate_kbps(player, i, rep) / 1000.0);
        }
        if (!failed) failed = xpa_json_append(metrics, capacity, &offset, "]");
    }
    if (!failed) {
        failed = xpa_json_append(metrics, capacity, &offset,
                                 "],\"videoConsumeTimeMs\":[");
    }
    for (int i = 0; !failed && i < qoe.video_count; ++i) {
        failed = xpa_json_append(
            metrics, capacity, &offset, "%s%.3f", i == 0 ? "" : ",",
            qoe.videos[i].consume_time_ms);
    }
    if (!failed) failed = xpa_json_append(metrics, capacity, &offset, "]}}");
    if (failed) {
        free(metrics);
        return NULL;
    }
    return metrics;
}

static int
xpa_telemetry_configure_cache(xplayer_android_session_t *session,
                              int video_count, int chunk_count)
{
    if (!session || video_count <= 0 || chunk_count <= 0
        || (size_t)video_count > SIZE_MAX / (size_t)chunk_count) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    size_t slots = (size_t)video_count * (size_t)chunk_count;
    if (slots > SIZE_MAX / sizeof(int)) return XPLAYER_BRIDGE_NO_MEMORY;
    int *states = (int *)calloc(slots, sizeof(*states));
    int *representations = (int *)malloc(slots * sizeof(*representations));
    if (!states || !representations) {
        free(states);
        free(representations);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    for (size_t i = 0; i < slots; ++i) representations[i] = -1;

    pthread_mutex_lock(&session->telemetry_lock);
    free(session->telemetry_chunk_states);
    free(session->telemetry_chunk_representations);
    session->telemetry_chunk_states = states;
    session->telemetry_chunk_representations = representations;
    session->telemetry_video_count = video_count;
    session->telemetry_chunk_count = chunk_count;
    session->telemetry_cache_sequence++;
    pthread_mutex_unlock(&session->telemetry_lock);
    return XPLAYER_BRIDGE_OK;
}

static void
xpa_emit_download_snapshot_internal(xplayer_android_session_t *session,
                                    int force, int force_cache)
{
    if (!session) return;
    uint64_t now_us = xplayer_now_usec();
    char *payload = NULL;
    int64_t arg0 = 0;
    int64_t arg1 = 0;
    double waste_rate = 0.0;
    uint64_t emitted_cache_sequence = 0;
    int included_cache = 0;

    pthread_mutex_lock(&session->telemetry_lock);
    /* Metadata defines the fixed row-major cache shape.  Suppress MPD/init
     * progress callbacks until then so the first DOWNLOAD_SNAPSHOT always
     * carries a complete, usable cache image. */
    if (session->telemetry_video_count <= 0
        || session->telemetry_chunk_count <= 0
        || !session->telemetry_chunk_states
        || !session->telemetry_chunk_representations) {
        pthread_mutex_unlock(&session->telemetry_lock);
        return;
    }
    if (!force && session->telemetry_last_download_emit_us != 0
        && now_us >= session->telemetry_last_download_emit_us
        && now_us - session->telemetry_last_download_emit_us
               < XPA_TELEMETRY_INTERVAL_US) {
        pthread_mutex_unlock(&session->telemetry_lock);
        return;
    }
    session->telemetry_last_download_emit_us = now_us;
    if (force_cache) {
        /* Keep the cache image pending until a full snapshot callback returns.
         * Any higher snapshotSequence constructed concurrently must also carry
         * arrays, otherwise a consumer could accept that scalar snapshot first
         * and reject this older full image. */
        session->telemetry_force_cache_pending = 1;
    }
    uint64_t media_received = session->telemetry_media_received_bytes;
    uint64_t consumed = session->telemetry_consumed_bytes;
    if (media_received > 0 && consumed < media_received) {
        waste_rate = 1.0 - (double)consumed / (double)media_received;
    }
    int include_cache = session->telemetry_chunk_states
        && session->telemetry_chunk_representations
        && (session->telemetry_force_cache_pending
            || session->telemetry_cache_sequence
               != session->telemetry_last_cache_emitted_sequence);
    size_t slots = include_cache
        ? (size_t)session->telemetry_video_count
              * (size_t)session->telemetry_chunk_count
        : 0;
    size_t allocation_count = session->telemetry_allocation_count;
    if (allocation_count > (size_t)session->telemetry_video_count) {
        allocation_count = (size_t)session->telemetry_video_count;
    }
    size_t path_bandwidth_count = session->telemetry_path_bandwidth_count;
    if (path_bandwidth_count > XPA_MAX_PATH_BANDWIDTH_COUNT) {
        path_bandwidth_count = XPA_MAX_PATH_BANDWIDTH_COUNT;
    }
    size_t capacity = 1024;
    if (slots > (SIZE_MAX - capacity) / 28) {
        pthread_mutex_unlock(&session->telemetry_lock);
        return;
    }
    capacity += slots * 28;
    if (allocation_count > (SIZE_MAX - capacity) / 32) {
        pthread_mutex_unlock(&session->telemetry_lock);
        return;
    }
    capacity += allocation_count * 32;
    if (path_bandwidth_count > (SIZE_MAX - capacity) / 96) {
        pthread_mutex_unlock(&session->telemetry_lock);
        return;
    }
    capacity += path_bandwidth_count * 96;
    payload = (char *)malloc(capacity);
    if (!payload) {
        pthread_mutex_unlock(&session->telemetry_lock);
        return;
    }
    size_t offset = 0;
    uint64_t snapshot_sequence = session->telemetry_snapshot_sequence + 1;
    int failed = xpa_json_append(
        payload, capacity, &offset,
        "{\"schemaVersion\":%d,\"snapshotSequence\":%" PRId64
        ",\"videoCount\":%d,\"chunkCount\":%d,"
        "\"currentVideoIndex\":%d,\"inflight\":%d,\"queueSize\":%zu,"
        "\"receivedBytes\":%" PRId64 ",\"transportReceivedBytes\":%" PRId64
        ",\"estimatedBandwidthBps\":%" PRId64
        ",\"consumedBytes\":%" PRId64 ",\"qoe\":%.9f,"
        "\"qoeValid\":%s,\"wasteRate\":%.9f,"
        "\"wasteRateValid\":%s,\"activeVideoIndex\":%d,"
        "\"activeChunkIndex\":%d,\"activeRepresentationIndex\":%d,"
        "\"cacheSequence\":%" PRId64 ",\"allocationVersion\":%" PRId64
        ",\"videoBandwidthAllocationRatios\":[",
        XPA_TELEMETRY_SCHEMA_VERSION, xpa_u64_to_i64(snapshot_sequence),
        session->telemetry_video_count,
        session->telemetry_chunk_count,
        session->telemetry_current_video_index, session->telemetry_inflight,
        session->telemetry_queue_size, xpa_u64_to_i64(media_received),
        xpa_u64_to_i64(session->telemetry_transport_received_bytes),
        xpa_u64_to_i64(session->telemetry_estimated_bandwidth_bps),
        xpa_u64_to_i64(consumed),
        isfinite(session->telemetry_qoe) ? session->telemetry_qoe : 0.0,
        session->telemetry_qoe_valid ? "true" : "false", waste_rate,
        media_received > 0 ? "true" : "false",
        session->telemetry_active_video_index,
        session->telemetry_active_chunk_index,
        session->telemetry_active_representation_index,
        xpa_u64_to_i64(session->telemetry_cache_sequence),
        xpa_u64_to_i64(session->telemetry_allocation_version));
    for (size_t i = 0; !failed && i < allocation_count; ++i) {
        failed = xpa_json_append(
            payload, capacity, &offset, "%s%.9f", i == 0 ? "" : ",",
            session->telemetry_bandwidth_allocation_ratios[i]);
    }
    if (!failed) failed = xpa_json_append(payload, capacity, &offset, "]");
    if (!failed) {
        failed = xpa_json_append(payload, capacity, &offset,
                                 ",\"pathBandwidths\":[");
    }
    for (size_t i = 0; !failed && i < path_bandwidth_count; ++i) {
        failed = xpa_json_append(
            payload, capacity, &offset,
            "%s{\"pathId\":%" PRId64 ",\"bandwidthBps\":%" PRId64 "}",
            i == 0 ? "" : ",",
            xpa_u64_to_i64(session->telemetry_path_ids[i]),
            xpa_u64_to_i64(session->telemetry_path_bandwidth_bps[i]));
    }
    if (!failed) failed = xpa_json_append(payload, capacity, &offset, "]");
    if (!failed && include_cache) {
        failed = xpa_json_append(payload, capacity, &offset,
                                 ",\"chunkStates\":[");
        for (size_t i = 0; !failed && i < slots; ++i) {
            failed = xpa_json_append(payload, capacity, &offset, "%s%d",
                                     i == 0 ? "" : ",",
                                     session->telemetry_chunk_states[i]);
        }
        if (!failed) {
            failed = xpa_json_append(payload, capacity, &offset,
                                     "],\"chunkRepresentations\":[");
        }
        for (size_t i = 0; !failed && i < slots; ++i) {
            failed = xpa_json_append(
                payload, capacity, &offset, "%s%d", i == 0 ? "" : ",",
                session->telemetry_chunk_representations[i]);
        }
        if (!failed) failed = xpa_json_append(payload, capacity, &offset, "]");
    }
    if (!failed) failed = xpa_json_append(payload, capacity, &offset, "}");
    if (!failed) {
        session->telemetry_snapshot_sequence = snapshot_sequence;
        if (include_cache) {
            included_cache = 1;
            emitted_cache_sequence = session->telemetry_cache_sequence;
        }
    }
    arg0 = xpa_u64_to_i64(media_received);
    arg1 = xpa_u64_to_i64(consumed);
    pthread_mutex_unlock(&session->telemetry_lock);

    if (!failed) {
        xpa_emit(session, XPLAYER_EVENT_DOWNLOAD_SNAPSHOT, arg0, arg1,
                 waste_rate, payload);
        if (included_cache) {
            /* Mark a cache image delivered only after its synchronous event
             * callback returns.  A newer concurrently constructed snapshot
             * therefore also carries the arrays, so rejecting an older
             * snapshotSequence can never discard the only cache image. */
            pthread_mutex_lock(&session->telemetry_lock);
            if (session->telemetry_last_cache_emitted_sequence
                < emitted_cache_sequence) {
                session->telemetry_last_cache_emitted_sequence =
                    emitted_cache_sequence;
            }
            session->telemetry_force_cache_pending = 0;
            pthread_mutex_unlock(&session->telemetry_lock);
        }
    }
    free(payload);
}

static void
xpa_emit_download_snapshot(xplayer_android_session_t *session, int force)
{
    xpa_emit_download_snapshot_internal(session, force, 0);
}

static void
xpa_emit_full_download_snapshot(xplayer_android_session_t *session)
{
    xpa_emit_download_snapshot_internal(session, 1, 1);
}

static int
xpa_telemetry_set_chunk_locked(xplayer_android_session_t *session,
                               int video_index, int chunk_index,
                               int representation_index, int state)
{
    if (!session->telemetry_chunk_states
        || video_index < 0 || video_index >= session->telemetry_video_count
        || chunk_index < 0 || chunk_index >= session->telemetry_chunk_count
        || state < XQC_PLAYER_CACHE_EMPTY
        || state > XQC_PLAYER_CACHE_FAILED) {
        return 0;
    }
    size_t slot = (size_t)video_index
                      * (size_t)session->telemetry_chunk_count
                  + (size_t)chunk_index;
    int changed = session->telemetry_chunk_states[slot] != state;
    session->telemetry_chunk_states[slot] = state;
    if (state == XQC_PLAYER_CACHE_EMPTY) {
        if (session->telemetry_chunk_representations[slot] != -1) {
            session->telemetry_chunk_representations[slot] = -1;
            changed = 1;
        }
    } else if (representation_index >= 0
               && session->telemetry_chunk_representations[slot]
                  != representation_index) {
        session->telemetry_chunk_representations[slot] =
            representation_index;
        changed = 1;
    }
    if (changed) session->telemetry_cache_sequence++;
    return changed;
}

static void
xpa_telemetry_chunk_state(void *opaque, int video_index, int chunk_index,
                          int representation_index, int state)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session) return;
    pthread_mutex_lock(&session->telemetry_lock);
    int changed = xpa_telemetry_set_chunk_locked(
        session, video_index, chunk_index, representation_index, state);
    if (state == XQC_PLAYER_CACHE_INFLIGHT) {
        session->telemetry_active_video_index = video_index;
        session->telemetry_active_chunk_index = chunk_index;
        session->telemetry_active_representation_index =
            representation_index;
    } else if (session->telemetry_active_video_index == video_index
               && session->telemetry_active_chunk_index == chunk_index) {
        session->telemetry_active_video_index = -1;
        session->telemetry_active_chunk_index = -1;
        session->telemetry_active_representation_index = -1;
        size_t slots = (size_t)session->telemetry_video_count
                       * (size_t)session->telemetry_chunk_count;
        for (size_t i = 0; session->telemetry_chunk_states && i < slots; ++i) {
            if (session->telemetry_chunk_states[i]
                != XQC_PLAYER_CACHE_INFLIGHT) {
                continue;
            }
            session->telemetry_active_video_index = (int)(
                i / (size_t)session->telemetry_chunk_count);
            session->telemetry_active_chunk_index = (int)(
                i % (size_t)session->telemetry_chunk_count);
            session->telemetry_active_representation_index =
                session->telemetry_chunk_representations[i];
            break;
        }
    }
    pthread_mutex_unlock(&session->telemetry_lock);
    if (changed) xpa_emit_download_snapshot(session, 1);
}

static void
xpa_telemetry_mark_consumed_range(xplayer_android_session_t *session,
                                  int video_index, int first_chunk,
                                  int through_chunk)
{
    if (!session || through_chunk < first_chunk || through_chunk < 0) return;
    pthread_mutex_lock(&session->telemetry_lock);
    int changed = 0;
    int first = first_chunk > 0 ? first_chunk : 0;
    int limit = through_chunk;
    if (limit >= session->telemetry_chunk_count) {
        limit = session->telemetry_chunk_count - 1;
    }
    for (int chunk_index = first; chunk_index <= limit; ++chunk_index) {
        changed |= xpa_telemetry_set_chunk_locked(
            session, video_index, chunk_index, -1,
            XQC_PLAYER_CACHE_CONSUMED);
    }
    pthread_mutex_unlock(&session->telemetry_lock);
    if (changed) xpa_emit_download_snapshot(session, 1);
}

static void
xpa_telemetry_finish_session(xplayer_android_session_t *session)
{
    if (!session) return;
    pthread_mutex_lock(&session->telemetry_lock);
    session->telemetry_inflight = 0;
    session->telemetry_queue_size = 0;
    session->telemetry_active_video_index = -1;
    session->telemetry_active_chunk_index = -1;
    session->telemetry_active_representation_index = -1;

    size_t slots = (size_t)session->telemetry_video_count
                   * (size_t)session->telemetry_chunk_count;
    for (size_t i = 0; session->telemetry_chunk_states && i < slots; ++i) {
        int state = session->telemetry_chunk_states[i];
        if (state == XQC_PLAYER_CACHE_QUEUED
            || state == XQC_PLAYER_CACHE_INFLIGHT) {
            session->telemetry_chunk_states[i] = XQC_PLAYER_CACHE_EMPTY;
            session->telemetry_chunk_representations[i] = -1;
        }
    }
    /* A terminal snapshot is self-contained even when no cache cell needed
     * repair, so a fresh reducer can render the final state deterministically. */
    if (session->telemetry_chunk_states
        && session->telemetry_chunk_representations && slots > 0) {
        session->telemetry_cache_sequence++;
    }
    pthread_mutex_unlock(&session->telemetry_lock);
}

static int
xpa_uses_segment_store_consumption(
    const xplayer_android_session_t *session)
{
    return session
           && session->config.playback_mode == XPLAYER_PLAYBACK_INTERACTIVE
           && session->segment_store != NULL;
}

static void
xpa_telemetry_bandwidth_allocation(
    void *opaque, uint64_t allocation_version,
    const double *ratios, size_t ratio_count)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session || allocation_version == 0 || !ratios) return;

    if (ratio_count > VIDEO_SIZE) ratio_count = VIDEO_SIZE;
    pthread_mutex_lock(&session->telemetry_lock);
    session->telemetry_allocation_version = allocation_version;
    session->telemetry_allocation_count = ratio_count;
    for (size_t i = 0; i < VIDEO_SIZE; ++i) {
        double ratio = i < ratio_count ? ratios[i] : 0.0;
        session->telemetry_bandwidth_allocation_ratios[i] =
            isfinite(ratio) && ratio >= 0.0 && ratio <= 1.0 ? ratio : 0.0;
    }
    pthread_mutex_unlock(&session->telemetry_lock);

    /* Allocation may update faster than the UI can render. Reuse the normal
     * 100 ms telemetry throttle while guaranteeing the latest immutable
     * snapshot is retained for the next emission. */
    xpa_emit_download_snapshot(session, 0);
}

static void
xpa_telemetry_path_bandwidths(
    void *opaque, const uint64_t *path_ids,
    const uint64_t *bandwidth_bps, size_t path_count)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session || (path_count > 0 && (!path_ids || !bandwidth_bps))) return;

    if (path_count > XPA_MAX_PATH_BANDWIDTH_COUNT) {
        path_count = XPA_MAX_PATH_BANDWIDTH_COUNT;
    }
    pthread_mutex_lock(&session->telemetry_lock);
    session->telemetry_path_bandwidth_count = path_count;
    for (size_t i = 0; i < path_count; ++i) {
        session->telemetry_path_ids[i] = path_ids[i];
        session->telemetry_path_bandwidth_bps[i] = bandwidth_bps[i];
    }
    pthread_mutex_unlock(&session->telemetry_lock);

    /* Path samples arrive at ACK cadence. The existing download-snapshot
     * throttle keeps UI/JNI traffic bounded while retaining the latest set. */
    xpa_emit_download_snapshot(session, 0);
}

static void
xpa_telemetry_scheduler_state(
    void *opaque, int inflight,
    const xqc_player_queue_telemetry_t *queue, size_t queue_size)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session) return;
    pthread_mutex_lock(&session->telemetry_lock);
    int changed = session->telemetry_inflight != inflight
                  || session->telemetry_queue_size != queue_size;
    int cleared_queued = 0;
    uint64_t cache_sequence_before = session->telemetry_cache_sequence;
    session->telemetry_inflight = inflight > 0 ? inflight : 0;
    session->telemetry_queue_size = queue_size;
    size_t slots = (size_t)session->telemetry_video_count
                   * (size_t)session->telemetry_chunk_count;
    for (size_t i = 0; session->telemetry_chunk_states && i < slots; ++i) {
        if (session->telemetry_chunk_states[i] == XQC_PLAYER_CACHE_QUEUED) {
            int video_index = (int)(i
                / (size_t)session->telemetry_chunk_count);
            int chunk_index = (int)(i
                % (size_t)session->telemetry_chunk_count);
            int still_queued = 0;
            for (size_t j = 0; queue && j < queue_size; ++j) {
                if (queue[j].video_index == video_index
                    && queue[j].chunk_index == chunk_index) {
                    still_queued = 1;
                    break;
                }
            }
            if (!still_queued) {
                session->telemetry_chunk_states[i] = XQC_PLAYER_CACHE_EMPTY;
                session->telemetry_chunk_representations[i] = -1;
                cleared_queued = 1;
            }
        }
    }
    for (size_t i = 0; queue && i < queue_size; ++i) {
        if (queue[i].video_index < 0
            || queue[i].video_index >= session->telemetry_video_count
            || queue[i].chunk_index < 0
            || queue[i].chunk_index >= session->telemetry_chunk_count) {
            continue;
        }
        size_t slot = (size_t)queue[i].video_index
                          * (size_t)session->telemetry_chunk_count
                      + (size_t)queue[i].chunk_index;
        int state = session->telemetry_chunk_states[slot];
        if (state == XQC_PLAYER_CACHE_EMPTY
            || state == XQC_PLAYER_CACHE_QUEUED
            || state == XQC_PLAYER_CACHE_FAILED) {
            changed |= xpa_telemetry_set_chunk_locked(
                session, queue[i].video_index, queue[i].chunk_index,
                queue[i].representation_index, XQC_PLAYER_CACHE_QUEUED);
        }
    }
    if (cleared_queued
        && session->telemetry_cache_sequence == cache_sequence_before) {
        session->telemetry_cache_sequence++;
    }
    if (cleared_queued
        || session->telemetry_cache_sequence != cache_sequence_before) {
        changed = 1;
    }
    pthread_mutex_unlock(&session->telemetry_lock);
    if (changed) xpa_emit_download_snapshot(session, 1);
}

static void
xpa_emit_playback_telemetry(
    xplayer_android_session_t *session,
    const xqc_player_playback_telemetry_t *telemetry,
    int paused, int force)
{
    if (!session || !telemetry) return;
    uint64_t now_us = xplayer_now_usec();
    double played_time_sec = isfinite(telemetry->played_time_sec)
        ? telemetry->played_time_sec : 0.0;
    double buffered_time_sec = isfinite(telemetry->buffered_time_sec)
        ? telemetry->buffered_time_sec : 0.0;
    double rebuffering_time_sec = isfinite(telemetry->rebuffering_time_sec)
        ? telemetry->rebuffering_time_sec : 0.0;
    double current_video_ttff_sec =
        isfinite(telemetry->current_video_ttff_sec)
        && telemetry->current_video_ttff_sec >= 0.0
        ? telemetry->current_video_ttff_sec : 0.0;
    double total_ttff_sec = isfinite(telemetry->total_ttff_sec)
        && telemetry->total_ttff_sec >= 0.0
        ? telemetry->total_ttff_sec : 0.0;
    int qoe_finite = isfinite(telemetry->qoe);
    double qoe = qoe_finite ? telemetry->qoe : 0.0;
    int qoe_valid = played_time_sec > 0.0 && qoe_finite;
    pthread_mutex_lock(&session->telemetry_lock);
    if (!force && session->telemetry_last_playback_emit_us != 0
        && now_us >= session->telemetry_last_playback_emit_us
        && now_us - session->telemetry_last_playback_emit_us
               < XPA_TELEMETRY_INTERVAL_US) {
        session->telemetry_consumed_bytes = telemetry->consumed_bytes;
        session->telemetry_estimated_bandwidth_bps =
            telemetry->estimated_bandwidth_bps;
        session->telemetry_qoe = qoe;
        session->telemetry_qoe_valid = qoe_valid;
        pthread_mutex_unlock(&session->telemetry_lock);
        xpa_emit_download_snapshot(session, 0);
        return;
    }
    session->telemetry_last_playback_emit_us = now_us;
    session->telemetry_consumed_bytes = telemetry->consumed_bytes;
    session->telemetry_estimated_bandwidth_bps =
        telemetry->estimated_bandwidth_bps;
    session->telemetry_current_video_index = telemetry->video_index;
    session->telemetry_qoe = qoe;
    session->telemetry_qoe_valid = qoe_valid;
    pthread_mutex_unlock(&session->telemetry_lock);

    char payload[640];
    int written = snprintf(
        payload, sizeof(payload),
        "{\"schemaVersion\":%d,\"videoIndex\":%d,"
        "\"visitEpoch\":%" PRId64 ",\"playedTimeSec\":%.6f,"
        "\"bufferedTimeSec\":%.6f,\"rebufferingTimeSec\":%.6f,"
        "\"currentVideoTtffSec\":%.6f,\"totalTtffSec\":%.6f,"
        "\"representationIndex\":%d,\"chunkIndex\":%d,"
        "\"consumedIndex\":%d,\"transIndex\":%d,"
        "\"buffering\":%s,\"paused\":%s}",
        XPA_TELEMETRY_SCHEMA_VERSION, telemetry->video_index,
        xpa_u64_to_i64(telemetry->visit_epoch), played_time_sec,
        buffered_time_sec,
        rebuffering_time_sec, current_video_ttff_sec, total_ttff_sec,
        telemetry->representation_index,
        telemetry->chunk_index, telemetry->consumed_index,
        telemetry->trans_index, telemetry->buffering ? "true" : "false",
        paused ? "true" : "false");
    if (written >= 0 && (size_t)written < sizeof(payload)) {
        xpa_emit(session, XPLAYER_EVENT_PLAYBACK_SNAPSHOT,
                 telemetry->video_index,
                 xpa_u64_to_i64(telemetry->visit_epoch),
                 buffered_time_sec, payload);
    } else {
        LOGE("XPlayerTelemetry",
             "event=playback_snapshot_dropped reason=json_truncated "
             "video=%d chunk=%d",
             telemetry->video_index, telemetry->chunk_index);
    }
    xpa_emit_download_snapshot(session, force);
}

static void
xpa_telemetry_playback_progress(
    void *opaque, const xqc_player_playback_telemetry_t *telemetry)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    /* The synthetic consumer is the owner of the sampled fields and already
     * rate-limits unchanged progress while forcing video/chunk/representation
     * and buffering transitions.  Do not apply a second adapter throttle,
     * otherwise a transition delivered inside the previous 100 ms window can
     * disappear from the UI. */
    xpa_emit_playback_telemetry(session, telemetry, 0, 1);
}

static int
xpa_configure_algorithm(xplayer_android_session_t *session)
{
    xqc_player_video_cfg_t *video = &session->args.video_cfg;
    xqc_player_quic_config_t *quic = &session->args.quic_cfg;
    video->enable_smdp_allocation = 0;
    switch (session->config.algorithm) {
    case XPLAYER_ALGORITHM_DASHLET:
        video->preload_select = xqc_preload_select_dashlet;
        video->abr_select = xqc_abr_select_mpc;
        break;
    case XPLAYER_ALGORITHM_DELOAD:
        video->preload_select = xqc_preload_select_deload;
        video->abr_select = xqc_abr_select_deload;
        break;
    case XPLAYER_ALGORITHM_GAMORA:
        video->preload_select = xqc_preload_select_gamora;
        video->abr_select = xqc_abr_select_gamora;
        break;
    case XPLAYER_ALGORITHM_AMPHI:
        video->preload_select = xqc_preload_select_amphi;
        video->abr_select = xqc_abr_select_amphi;
        video->enable_smdp_allocation = 1;
        quic->mp_scheduler_t = 1;
        quic->mp_ack_on_any_path = 1;
        quic->mp_ack_schedule = 1;
        break;
    default:
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    return XPLAYER_BRIDGE_OK;
}

static void
xpa_apply_qoe_test_runtime_defaults(xqc_player_client_args_t *args)
{
    if (!args) return;

    args->video_cfg.smdp_k = XPA_QOE_TEST_SMDP_K;
    args->video_cfg.amphi_min_play_prob =
        XPA_QOE_TEST_AMPHI_MIN_PLAY_PROB;
    args->net_cfg.cc = CC_TYPE_CUBIC;
    args->quic_cfg.mp_ack_k = XPA_QOE_TEST_MP_ACK_K;
}

static int
xpa_configured_download_video_count(
    const xplayer_android_session_t *session)
{
    if (!session) return XPLAYER_PLAY_VIDEO_COUNT;
    if (session->config.playback_mode == XPLAYER_PLAYBACK_INTERACTIVE) {
        int count = (int)session->config.source_count;
        if (count < 1) count = 1;
        return count > VIDEO_SIZE ? VIDEO_SIZE : count;
    }

    /* qoe_test.py uses PLAY_VIDEO_COUNT + K - 1 for every seeded baseline.
     * With the fixed experiment K=3 this is 12, not the full 15-video model
     * capacity.  Keeping the same horizon is especially important to Gamora:
     * otherwise the policy is offered three out-of-training future videos. */
    int k = session->args.video_cfg.smdp_k;
    if (k < 1) k = 1;
    int count = XPLAYER_PLAY_VIDEO_COUNT + k - 1;
    if (count < XPLAYER_PLAY_VIDEO_COUNT) count = XPLAYER_PLAY_VIDEO_COUNT;
    return count > VIDEO_SIZE ? VIDEO_SIZE : count;
}

static void
xpa_free_source_headers(xplayer_android_session_t *session)
{
    if (!session) return;
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xqc_player_http_header_t *headers = session->owned_source_headers[i];
        for (size_t j = 0; j < session->owned_source_header_counts[i]; ++j) {
            free((void *)headers[j].name);
            free((void *)headers[j].value);
        }
        free(headers);
        session->owned_source_headers[i] = NULL;
        session->owned_source_header_counts[i] = 0;
        session->args.source_headers[i] = NULL;
        session->args.source_header_counts[i] = 0;
        free(session->owned_source_urls[i]);
        session->owned_source_urls[i] = NULL;
        session->args.source_urls[i] = NULL;
        free(session->owned_source_base_urls[i]);
        session->owned_source_base_urls[i] = NULL;
        session->args.source_base_urls[i] = NULL;
    }
    session->args.source_count = 0;
}

static int
xpa_copy_source_headers(xplayer_android_session_t *session)
{
    for (size_t i = 0; i < session->config.source_count; ++i) {
        const xplayer_video_source_t *source = &session->config.sources[i];
        const char *url = source->mpd_url && source->mpd_url[0]
            ? source->mpd_url : source->base_url;
        session->owned_source_urls[i] = xpa_strdup(url);
        if (!session->owned_source_urls[i]) return -1;
        session->args.source_urls[i] = session->owned_source_urls[i];
        const char *base_url = source->base_url && source->base_url[0]
            ? source->base_url : url;
        session->owned_source_base_urls[i] = xpa_strdup(base_url);
        if (!session->owned_source_base_urls[i]) return -1;
        session->args.source_base_urls[i] =
            session->owned_source_base_urls[i];
        if (source->header_count == 0) continue;
        if (!source->headers) return -1;
        xqc_player_http_header_t *headers =
            (xqc_player_http_header_t *)calloc(source->header_count,
                                               sizeof(*headers));
        if (!headers) return -1;
        session->owned_source_headers[i] = headers;
        session->owned_source_header_counts[i] = source->header_count;
        for (size_t j = 0; j < source->header_count; ++j) {
            if (!source->headers[j].name || !source->headers[j].name[0]
                || !source->headers[j].value) return -1;
            headers[j].name = xpa_strdup(source->headers[j].name);
            headers[j].value = xpa_strdup(source->headers[j].value);
            if (!headers[j].name || !headers[j].value) return -1;
        }
        session->args.source_headers[i] = headers;
        session->args.source_header_counts[i] = source->header_count;
    }
    session->args.source_count = session->config.source_count;
    return 0;
}

static int
xpa_prepare_args(xplayer_android_session_t *session)
{
    if (!session || !session->config.sources
        || session->config.source_count == 0
        || session->config.source_count > VIDEO_SIZE) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    const xplayer_video_source_t *source = &session->config.sources[0];
    const char *mpd_url = source->mpd_url && source->mpd_url[0]
        ? source->mpd_url : source->base_url;
    const char *gamora_model_path =
        session->config.struct_size
            >= offsetof(xplayer_bridge_config_t, gamora_model_path)
               + sizeof(session->config.gamora_model_path)
        ? session->config.gamora_model_path : NULL;
    if (!mpd_url || !mpd_url[0] || !session->config.switch_model_dir
        || !session->config.switch_model_dir[0]
        || (session->config.algorithm == XPLAYER_ALGORITHM_GAMORA
            && (!gamora_model_path || !gamora_model_path[0]))) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }

    xqc_player_init_args(&session->args);
    xpa_apply_qoe_test_runtime_defaults(&session->args);
    if (xpa_copy_source_headers(session) < 0) {
        xpa_free_source_headers(session);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (xpa_copy_string(session->args.net_cfg.base_url,
                        sizeof(session->args.net_cfg.base_url), mpd_url) < 0
        || xpa_copy_string(session->args.video_cfg.switch_models_path,
                           sizeof(session->args.video_cfg.switch_models_path),
                           session->config.switch_model_dir) < 0
        || xpa_copy_string(session->args.video_cfg.gamora_socket_path,
                           sizeof(session->args.video_cfg.gamora_socket_path),
                           session->config.gamora_socket_path) < 0
        || xpa_copy_string(session->args.video_cfg.gamora_model_path,
                           sizeof(session->args.video_cfg.gamora_model_path),
                           gamora_model_path) < 0) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }

    session->args.video_cfg.rand_seed = (int)(uint32_t)session->config.seed;
    session->args.video_cfg.enable_user_ops =
        session->config.playback_mode == XPLAYER_PLAYBACK_SEEDED_SIMULATION
        && session->config.enable_synthetic_user_ops;
    session->args.video_cfg.download_video_count =
        xpa_configured_download_video_count(session);
    session->args.quic_cfg.reinjection = 2;
    session->args.quic_cfg.multipath = 1;
    session->args.quic_cfg.init_max_path_id = 2;
    (void)xpa_copy_string(session->args.quic_cfg.mp_sched,
                          sizeof(session->args.quic_cfg.mp_sched), "minrtt");
    return xpa_configure_algorithm(session);
}

static char *
xpa_uri_for_video(const xplayer_android_session_t *session,
                  const xpa_transfer_t *transfer, int video_index)
{
    (void)session;
    (void)video_index;
    if (!transfer || !transfer->uri) return NULL;
    return xpa_strdup(transfer->uri);
}

static int
xpa_generation_exists(const xpa_transfer_t *transfer, int video_index,
                      uint64_t visit_epoch)
{
    for (const xpa_generation_t *g = transfer->generations; g; g = g->next) {
        if (g->video_index == video_index && g->visit_epoch == visit_epoch) {
            return 1;
        }
    }
    return 0;
}

/* transfer_lock must be held. */
static int
xpa_publish_generation_locked(xplayer_android_session_t *session,
                              xpa_transfer_t *transfer, int video_index,
                              uint64_t visit_epoch)
{
    if (!session->segment_store || !transfer || visit_epoch == 0
        || xpa_generation_exists(transfer, video_index, visit_epoch)) {
        return XPLAYER_BRIDGE_OK;
    }

    char *mapped_uri = xpa_uri_for_video(session, transfer, video_index);
    if (!mapped_uri) return XPLAYER_BRIDGE_NO_MEMORY;
    xplayer_segment_descriptor_t descriptor;
    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.struct_size = sizeof(descriptor);
    descriptor.kind = (xplayer_segment_kind_t)transfer->kind;
    descriptor.video_index = video_index;
    descriptor.chunk_index = transfer->chunk_index;
    descriptor.representation_index = transfer->representation_index;
    descriptor.visit_epoch = visit_epoch;
    descriptor.uri = mapped_uri;
    descriptor.range_start = transfer->range_start;
    descriptor.range_length = transfer->range_length;

    xplayer_segment_writer_t *writer = NULL;
    int rc = xplayer_segment_store_begin(session->segment_store, &descriptor,
                                         &writer);
    free(mapped_uri);
    if (rc != XPLAYER_BRIDGE_OK) return rc;

    xpa_generation_t *generation =
        (xpa_generation_t *)calloc(1, sizeof(*generation));
    if (!generation) {
        (void)xplayer_segment_writer_cancel(writer);
        xplayer_segment_writer_release(writer);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    generation->video_index = video_index;
    generation->visit_epoch = visit_epoch;

    if (transfer->size > 0) {
        rc = xplayer_segment_writer_append(writer, transfer->data,
                                           transfer->size);
    }
    if (rc != XPLAYER_BRIDGE_OK) {
        (void)xplayer_segment_writer_fail(writer, rc);
        xplayer_segment_writer_release(writer);
        free(generation);
        return rc;
    }
    if (transfer->terminal) {
        if (transfer->cancelled) {
            rc = xplayer_segment_writer_cancel(writer);
        } else if (transfer->error_code != 0) {
            rc = xplayer_segment_writer_fail(writer,
                                              XPLAYER_BRIDGE_IO_ERROR);
        } else {
            rc = xplayer_segment_writer_finish(writer);
        }
        xplayer_segment_writer_release(writer);
        if (rc != XPLAYER_BRIDGE_OK) {
            free(generation);
            return rc;
        }
        generation->next = transfer->generations;
        transfer->generations = generation;
        return rc;
    }

    xpa_writer_link_t *link = (xpa_writer_link_t *)calloc(1, sizeof(*link));
    if (!link) {
        (void)xplayer_segment_writer_cancel(writer);
        xplayer_segment_writer_release(writer);
        free(generation);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    link->writer = writer;
    link->video_index = video_index;
    link->visit_epoch = visit_epoch;
    link->next = transfer->writers;
    transfer->writers = link;
    generation->next = transfer->generations;
    transfer->generations = generation;
    return XPLAYER_BRIDGE_OK;
}

/*
 * Seeded simulation downloads metadata for one physical source, then clones
 * that metadata into the ten logical videos consumed by the reference run.
 * SegmentStore keys include the logical video and visit epoch, so publish the
 * already-complete shared MPD/init bodies under those same logical identities
 * before a renderer is allowed to mirror the simulation.  Media remains tied
 * to the scheduler's actual (video, chunk, representation) decision.
 */
static int
xpa_publish_seeded_metadata_aliases(xplayer_android_session_t *session)
{
    if (!session) return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    if (session->config.playback_mode
            != XPLAYER_PLAYBACK_SEEDED_SIMULATION
        || session->config.source_count != 1 || !session->segment_store) {
        return XPLAYER_BRIDGE_OK;
    }

    int result = XPLAYER_BRIDGE_OK;
    int eligible_transfers = 0;
    int published_aliases = 0;
    pthread_mutex_lock(&session->transfer_lock);
    for (xpa_transfer_t *transfer = session->transfers; transfer;
         transfer = transfer->next) {
        if ((transfer->kind != XQC_PLAYER_TRANSFER_MANIFEST
             && transfer->kind != XQC_PLAYER_TRANSFER_INITIALIZATION
             && transfer->kind
                    != XQC_PLAYER_TRANSFER_AUDIO_INITIALIZATION)
            || transfer->video_index != 0 || transfer->visit_epoch != 1
            || !transfer->terminal || transfer->cancelled
            || transfer->error_code != 0) {
            continue;
        }
        eligible_transfers++;
        for (int video_index = 0;
             video_index < XPLAYER_PLAY_VIDEO_COUNT; ++video_index) {
            int existed = xpa_generation_exists(transfer, video_index, 1);
            result = xpa_publish_generation_locked(session, transfer,
                                                   video_index, 1);
            if (result != XPLAYER_BRIDGE_OK) break;
            if (!existed) published_aliases++;
        }
        if (result != XPLAYER_BRIDGE_OK) break;
    }
    pthread_mutex_unlock(&session->transfer_lock);

    if (result != XPLAYER_BRIDGE_OK) {
        LOGE("XPlayerTransfer",
             "event=seeded_metadata_alias_failed session=%p "
             "eligible_transfers=%d published_aliases=%d error=%d",
             (void *)session, eligible_transfers, published_aliases, result);
        return result;
    }
    LOGI("XPlayerTransfer",
         "event=seeded_metadata_alias_complete session=%p videos=%d epoch=1 "
         "eligible_transfers=%d published_aliases=%d",
         (void *)session, XPLAYER_PLAY_VIDEO_COUNT, eligible_transfers,
         published_aliases);
    return XPLAYER_BRIDGE_OK;
}

static void *
xpa_transfer_begin(void *opaque, const xqc_player_transfer_info_t *info)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session || !info || !info->uri
        || atomic_load_explicit(&session->transfers_closed,
                                memory_order_acquire)) return NULL;

    xpa_transfer_t *transfer =
        (xpa_transfer_t *)calloc(1, sizeof(*transfer));
    if (!transfer) {
        LOGE("XPlayerTransfer",
             "event=transfer_begin_failed session=%p reason=no_memory",
             (void *)session);
        return NULL;
    }
    transfer->kind = info->kind;
    transfer->video_index = info->video_index;
    transfer->chunk_index = info->chunk_index;
    transfer->representation_index = info->representation_index;
    transfer->visit_epoch = info->visit_epoch ? info->visit_epoch : 1;
    transfer->uri = xpa_strdup(info->uri);
    transfer->representation_id = xpa_strdup(info->representation_id);
    transfer->range_start = info->range_start;
    transfer->range_length = info->range_length;
    if (!transfer->uri) {
        LOGE("XPlayerTransfer",
             "event=transfer_begin_failed session=%p kind=%s video=%d "
             "chunk=%d rep=%d epoch=%" PRIu64 " reason=no_memory",
             (void *)session, xpa_transfer_kind_name(transfer->kind),
             transfer->video_index, transfer->chunk_index,
             transfer->representation_index, transfer->visit_epoch);
        free(transfer->representation_id);
        free(transfer);
        return NULL;
    }

    LOGI("XPlayerTransfer",
         "event=transfer_begin_requested session=%p kind=%s video=%d "
         "chunk=%d rep=%d epoch=%" PRIu64 " range_start=%" PRId64
         " range_length=%" PRId64,
         (void *)session, xpa_transfer_kind_name(transfer->kind),
         transfer->video_index, transfer->chunk_index,
         transfer->representation_index, transfer->visit_epoch,
         transfer->range_start, transfer->range_length);

    pthread_mutex_lock(&session->transfer_lock);
    transfer->next = session->transfers;
    session->transfers = transfer;
    int rc = xpa_publish_generation_locked(session, transfer,
                                            transfer->video_index,
                                            transfer->visit_epoch);
    pthread_mutex_unlock(&session->transfer_lock);
    if (rc != XPLAYER_BRIDGE_OK) {
        LOGE("XPlayerTransfer",
             "event=transfer_begin_failed session=%p transfer=%p kind=%s "
             "video=%d chunk=%d rep=%d epoch=%" PRIu64 " error=%d",
             (void *)session, (void *)transfer,
             xpa_transfer_kind_name(transfer->kind), transfer->video_index,
             transfer->chunk_index, transfer->representation_index,
             transfer->visit_epoch, rc);
        xpa_emit(session, XPLAYER_EVENT_LOG, rc, 0, 0.0,
                 "SegmentStore begin failed");
    } else {
        LOGI("XPlayerTransfer",
             "event=transfer_started session=%p transfer=%p kind=%s "
             "video=%d chunk=%d rep=%d epoch=%" PRIu64,
             (void *)session, (void *)transfer,
             xpa_transfer_kind_name(transfer->kind), transfer->video_index,
             transfer->chunk_index, transfer->representation_index,
             transfer->visit_epoch);
    }

    if (rc == XPLAYER_BRIDGE_OK
        && transfer->kind == XQC_PLAYER_TRANSFER_MEDIA) {
        uint64_t packed = ((uint64_t)(uint32_t)transfer->video_index << 32)
                          | (uint32_t)transfer->chunk_index;
        xpa_emit(session, XPLAYER_EVENT_DECISION,
                 (int64_t)transfer->visit_epoch, (int64_t)packed,
                 (double)transfer->representation_index,
                 transfer->representation_id ? transfer->representation_id
                                             : "");
        xpa_telemetry_chunk_state(session, transfer->video_index,
                                  transfer->chunk_index,
                                  transfer->representation_index,
                                  XQC_PLAYER_CACHE_INFLIGHT);
    }
    return transfer;
}

static int
xpa_fail_transfer_locked(xpa_transfer_t *transfer, int error_code)
{
    if (!transfer || transfer->terminal) return -1;
    transfer->terminal = 1;
    transfer->error_code = error_code;
    xpa_writer_link_t *link = transfer->writers;
    transfer->writers = NULL;
    while (link) {
        xpa_writer_link_t *next = link->next;
        (void)xplayer_segment_writer_fail(link->writer,
                                          XPLAYER_BRIDGE_IO_ERROR);
        xplayer_segment_writer_release(link->writer);
        free(link);
        link = next;
    }
    return -1;
}

static int
xpa_transfer_append(void *opaque, void *handle, const uint8_t *data,
                    size_t length)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    xpa_transfer_t *transfer = (xpa_transfer_t *)handle;
    if (!session || !transfer || (!data && length != 0)) return -1;

    pthread_mutex_lock(&session->transfer_lock);
    if (atomic_load_explicit(&session->transfers_closed,
                             memory_order_acquire)
        || transfer->terminal) {
        pthread_mutex_unlock(&session->transfer_lock);
        return -1;
    }
    if (length == 0) {
        pthread_mutex_unlock(&session->transfer_lock);
        return 0;
    }
    if (length > SIZE_MAX - transfer->size) {
        (void)xpa_fail_transfer_locked(transfer, XPLAYER_BRIDGE_IO_ERROR);
        pthread_mutex_unlock(&session->transfer_lock);
        LOGE("XPlayerTransfer",
             "event=transfer_append_failed session=%p transfer=%p kind=%s "
             "video=%d chunk=%d reason=size_overflow",
             (void *)session, (void *)transfer,
             xpa_transfer_kind_name(transfer->kind), transfer->video_index,
             transfer->chunk_index);
        return -1;
    }
    size_t required = transfer->size + length;
    if (required > transfer->capacity) {
        size_t capacity = transfer->capacity ? transfer->capacity : 4096;
        while (capacity < required && capacity <= SIZE_MAX / 2) capacity *= 2;
        if (capacity < required) capacity = required;
        uint8_t *resized = (uint8_t *)realloc(transfer->data, capacity);
        if (!resized) {
            (void)xpa_fail_transfer_locked(transfer,
                                           XPLAYER_BRIDGE_NO_MEMORY);
            pthread_mutex_unlock(&session->transfer_lock);
            LOGE("XPlayerTransfer",
                 "event=transfer_append_failed session=%p transfer=%p "
                 "kind=%s video=%d chunk=%d reason=no_memory required=%zu",
                 (void *)session, (void *)transfer,
                 xpa_transfer_kind_name(transfer->kind),
                 transfer->video_index, transfer->chunk_index, required);
            return -1;
        }
        transfer->data = resized;
        transfer->capacity = capacity;
    }
    memcpy(transfer->data + transfer->size, data, length);
    transfer->size += length;

    xpa_writer_link_t **linkp = &transfer->writers;
    while (*linkp) {
        xpa_writer_link_t *link = *linkp;
        int rc = xplayer_segment_writer_append(link->writer, data, length);
        if (rc == XPLAYER_BRIDGE_OK) {
            linkp = &link->next;
            continue;
        }
        LOGE("XPlayerTransfer",
             "event=transfer_store_append_failed session=%p transfer=%p "
             "kind=%s video=%d chunk=%d epoch=%" PRIu64 " error=%d",
             (void *)session, (void *)transfer,
             xpa_transfer_kind_name(transfer->kind), transfer->video_index,
             transfer->chunk_index, link->visit_epoch, rc);
        (void)xplayer_segment_writer_fail(link->writer, rc);
        xplayer_segment_writer_release(link->writer);
        *linkp = link->next;
        free(link);
    }
    pthread_mutex_unlock(&session->transfer_lock);
    pthread_mutex_lock(&session->telemetry_lock);
    if ((uint64_t)length
        > UINT64_MAX - session->telemetry_transport_received_bytes) {
        session->telemetry_transport_received_bytes = UINT64_MAX;
    } else {
        session->telemetry_transport_received_bytes += (uint64_t)length;
    }
    if (transfer->kind == XQC_PLAYER_TRANSFER_MEDIA) {
        if ((uint64_t)length
            > UINT64_MAX - session->telemetry_media_received_bytes) {
            session->telemetry_media_received_bytes = UINT64_MAX;
        } else {
            session->telemetry_media_received_bytes += (uint64_t)length;
        }
    }
    pthread_mutex_unlock(&session->telemetry_lock);
    xpa_emit_download_snapshot(session, 0);
    return 0;
}

static void
xpa_transfer_complete(void *opaque, void *handle, int error_code,
                      int cancelled)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    xpa_transfer_t *transfer = (xpa_transfer_t *)handle;
    if (!session || !transfer) return;

    int store_result = XPLAYER_BRIDGE_OK;
    pthread_mutex_lock(&session->transfer_lock);
    if (!transfer->terminal) {
        transfer->terminal = 1;
        transfer->error_code = error_code;
        transfer->cancelled = cancelled ? 1 : 0;
        xpa_writer_link_t *link = transfer->writers;
        transfer->writers = NULL;
        while (link) {
            xpa_writer_link_t *next = link->next;
            if (cancelled) {
                int rc = xplayer_segment_writer_cancel(link->writer);
                if (rc != XPLAYER_BRIDGE_OK
                    && store_result == XPLAYER_BRIDGE_OK) store_result = rc;
            } else if (error_code != 0) {
                int rc = xplayer_segment_writer_fail(
                    link->writer, XPLAYER_BRIDGE_IO_ERROR);
                if (rc != XPLAYER_BRIDGE_OK
                    && store_result == XPLAYER_BRIDGE_OK) store_result = rc;
            } else {
                int rc = xplayer_segment_writer_finish(link->writer);
                if (rc != XPLAYER_BRIDGE_OK
                    && store_result == XPLAYER_BRIDGE_OK) store_result = rc;
            }
            xplayer_segment_writer_release(link->writer);
            free(link);
            link = next;
        }
        if (!cancelled && error_code == 0
            && store_result != XPLAYER_BRIDGE_OK) {
            transfer->error_code = XPLAYER_BRIDGE_IO_ERROR;
        }
    }
    pthread_mutex_unlock(&session->transfer_lock);

    if (transfer->cancelled || transfer->error_code != 0
        || store_result != XPLAYER_BRIDGE_OK) {
        LOGW("XPlayerTransfer",
             "event=transfer_complete outcome=%s session=%p transfer=%p "
             "kind=%s video=%d chunk=%d rep=%d epoch=%" PRIu64
             " bytes=%zu error=%d store_error=%d",
             transfer->cancelled ? "cancelled" : "failure",
             (void *)session, (void *)transfer,
             xpa_transfer_kind_name(transfer->kind), transfer->video_index,
             transfer->chunk_index, transfer->representation_index,
             transfer->visit_epoch, transfer->size, transfer->error_code,
             store_result);
    } else {
        LOGI("XPlayerTransfer",
             "event=transfer_complete outcome=success session=%p transfer=%p "
             "kind=%s video=%d chunk=%d rep=%d epoch=%" PRIu64
             " bytes=%zu error=0 store_error=0",
             (void *)session, (void *)transfer,
             xpa_transfer_kind_name(transfer->kind), transfer->video_index,
             transfer->chunk_index, transfer->representation_index,
             transfer->visit_epoch, transfer->size);
    }

    if (transfer->kind == XQC_PLAYER_TRANSFER_MEDIA
        && !transfer->cancelled && transfer->error_code == 0) {
        xpa_emit(session, XPLAYER_EVENT_SEGMENT_AVAILABLE,
                 (int64_t)transfer->visit_epoch,
                 ((int64_t)(uint32_t)transfer->video_index << 32)
                     | (uint32_t)transfer->chunk_index,
                 (double)transfer->representation_index, transfer->uri);
    }
    if (transfer->kind == XQC_PLAYER_TRANSFER_MEDIA) {
        int cache_state = XQC_PLAYER_CACHE_FAILED;
        int cache_representation = transfer->representation_index;
        if (transfer->cancelled) {
            cache_state = XQC_PLAYER_CACHE_EMPTY;
            cache_representation = -1;
        } else if (transfer->error_code == 0
                   && store_result == XPLAYER_BRIDGE_OK) {
            cache_state = XQC_PLAYER_CACHE_DONE;
        }
        xpa_telemetry_chunk_state(
            session, transfer->video_index, transfer->chunk_index,
            cache_representation, cache_state);
    }
}

static void
xpa_close_all_transfers(xplayer_android_session_t *session)
{
    if (!session) return;
    atomic_store_explicit(&session->transfers_closed, 1, memory_order_release);
    pthread_mutex_lock(&session->transfer_lock);
    for (xpa_transfer_t *transfer = session->transfers; transfer;
         transfer = transfer->next) {
        xpa_writer_link_t *link = transfer->writers;
        transfer->writers = NULL;
        while (link) {
            xpa_writer_link_t *next = link->next;
            (void)xplayer_segment_writer_cancel(link->writer);
            xplayer_segment_writer_release(link->writer);
            free(link);
            link = next;
        }
        if (!transfer->terminal) {
            transfer->terminal = 1;
            transfer->cancelled = 1;
            transfer->error_code = XPLAYER_BRIDGE_CANCELLED;
        }
    }
    pthread_mutex_unlock(&session->transfer_lock);
}

static void
xpa_free_transfers(xplayer_android_session_t *session)
{
    xpa_transfer_t *transfer = session->transfers;
    session->transfers = NULL;
    while (transfer) {
        xpa_transfer_t *next = transfer->next;
        xpa_generation_t *generation = transfer->generations;
        while (generation) {
            xpa_generation_t *generation_next = generation->next;
            free(generation);
            generation = generation_next;
        }
        free(transfer->uri);
        free(transfer->representation_id);
        free(transfer->data);
        free(transfer);
        transfer = next;
    }
}

static void
xpa_publish_visit(xplayer_android_session_t *session, int video_index,
                  uint64_t visit_epoch)
{
    pthread_mutex_lock(&session->transfer_lock);
    for (xpa_transfer_t *transfer = session->transfers; transfer;
         transfer = transfer->next) {
        if (!xpa_transfer_should_republish(
                transfer->video_index, video_index, transfer->terminal,
                transfer->cancelled, transfer->error_code)) {
            continue;
        }
        int rc = xpa_publish_generation_locked(session, transfer, video_index,
                                               visit_epoch);
        if (rc == XPLAYER_BRIDGE_OK
            && transfer->kind == XQC_PLAYER_TRANSFER_MEDIA) {
            uint64_t packed = ((uint64_t)(uint32_t)video_index << 32)
                              | (uint32_t)transfer->chunk_index;
            xpa_emit(session, XPLAYER_EVENT_DECISION, (int64_t)visit_epoch,
                     (int64_t)packed,
                     (double)transfer->representation_index,
                     transfer->representation_id
                         ? transfer->representation_id : "");
        }
    }
    pthread_mutex_unlock(&session->transfer_lock);
}

static void
xpa_cancel_visit_writers(xplayer_android_session_t *session, int video_index,
                         uint64_t visit_epoch)
{
    pthread_mutex_lock(&session->transfer_lock);
    for (xpa_transfer_t *transfer = session->transfers; transfer;
         transfer = transfer->next) {
        xpa_writer_link_t **linkp = &transfer->writers;
        while (*linkp) {
            xpa_writer_link_t *link = *linkp;
            if (link->video_index != video_index
                || link->visit_epoch != visit_epoch) {
                linkp = &link->next;
                continue;
            }
            (void)xplayer_segment_writer_cancel(link->writer);
            xplayer_segment_writer_release(link->writer);
            *linkp = link->next;
            free(link);
        }
    }
    pthread_mutex_unlock(&session->transfer_lock);
}

static void
xpa_emit_playback_snapshot(xplayer_android_session_t *session,
                           xqc_player_ctx_t *player, int video_index,
                           int force)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE
        || !player->videos[video_index]) return;
    xqc_video_ctx_t *video = player->videos[video_index];
    int chunk_index = player->duration > 0.0
        ? (int)(video->played_ts / player->duration) : 0;
    if (chunk_index < 0) chunk_index = 0;
    if (chunk_index >= video->chunk_count) chunk_index = video->chunk_count - 1;
    int representation_index = video->last_rep_index;
    if (video->bitrates && chunk_index >= 0
        && chunk_index < video->chunk_count
        && video->bitrates[chunk_index] >= 0) {
        representation_index = video->bitrates[chunk_index];
    }

    uint64_t consumed_bytes = 0;
    if (session->segment_store) {
        xplayer_segment_store_stats_t stats = { .struct_size = sizeof(stats) };
        if (xplayer_segment_store_get_stats(session->segment_store, &stats)
            == XPLAYER_BRIDGE_OK) {
            consumed_bytes = stats.media_bytes_read;
        }
    } else {
        pthread_mutex_lock(&session->telemetry_lock);
        consumed_bytes = session->telemetry_consumed_bytes;
        pthread_mutex_unlock(&session->telemetry_lock);
    }

    double qoe = 0.0;
    if (video->rep_count > 0) {
        double rebuffer_penalty = xqc_abr_video_max_bitrate_mbps(
            player, video_index, 1.0);
        qoe = video->stats.bitrate_sum / XQC_NORM_DURATION
              - rebuffer_penalty
                    * ((double)(video->stats.rebuffering_time
                                + video->stats.ttff_time) / 1000.0)
              - SMOOTH_PEN * video->stats.user_ops_switch_penalty;
    }
    xqc_player_playback_telemetry_t telemetry = {
        .video_index = video_index,
        .chunk_index = chunk_index,
        .representation_index = representation_index,
        .consumed_index = atomic_load_explicit(&video->consumed_index,
                                               memory_order_acquire),
        .trans_index = atomic_load_explicit(&video->trans_index,
                                            memory_order_acquire),
        .buffering = session->buffering,
        .visit_epoch = session->current_visit_epoch,
        .consumed_bytes = consumed_bytes,
        .estimated_bandwidth_bps = (uint64_t)atomic_load_explicit(
            &player->total_bandwidth, memory_order_acquire),
        .played_time_sec = video->played_ts,
        .buffered_time_sec = video->buffered_time,
        .rebuffering_time_sec = (double)player->rebuffering_time / 1000.0,
        .current_video_ttff_sec =
            (double)video->stats.ttff_time / 1000.0,
        .total_ttff_sec = (double)player->ttff_time / 1000.0,
        .qoe = qoe,
    };
    xpa_emit_playback_telemetry(session, &telemetry, session->paused, force);
}

static void
xpa_apply_position(xplayer_android_session_t *session,
                   xqc_player_ctx_t *player,
                   const xplayer_playback_event_t *event)
{
    int video_index = event->video_index;
    if (video_index < 0 || video_index >= VIDEO_SIZE
        || !player->videos[video_index]) return;
    xqc_video_ctx_t *video = player->videos[video_index];

    if (session->last_monotonic_time_us != 0
        && event->monotonic_time_us > 0
        && (uint64_t)event->monotonic_time_us
              > session->last_monotonic_time_us
        && !session->paused && !session->backgrounded) {
        video->wall_ts +=
            ((uint64_t)event->monotonic_time_us
             - session->last_monotonic_time_us) / 1000000.0;
    }
    if (event->monotonic_time_us > 0) {
        session->last_monotonic_time_us =
            (uint64_t)event->monotonic_time_us;
    }
    if (event->media_position_us >= 0) {
        if ((event->type == XPLAYER_PLAYBACK_EVENT_POSITION
             || event->type == XPLAYER_PLAYBACK_EVENT_FIRST_FRAME
             || event->type == XPLAYER_PLAYBACK_EVENT_ENDED)
            && event->media_position_us
               > session->media_positions_us[video_index]) {
            double delta = (double)(event->media_position_us
                           - session->media_positions_us[video_index])
                           / 1000000.0;
            player->played_time += delta;
            video->stats.played_time += delta;
            int chunk_index = player->duration > 0.0
                ? (int)((double)event->media_position_us / 1000000.0
                        / player->duration)
                : 0;
            if (chunk_index >= video->chunk_count) {
                chunk_index = video->chunk_count - 1;
            }
            if (chunk_index >= 0) {
                int consumed = atomic_load_explicit(
                    &video->consumed_index, memory_order_acquire);
                if (chunk_index > consumed) {
                    atomic_store_explicit(&video->consumed_index,
                                          chunk_index,
                                          memory_order_release);
                }
            }
            int rep_index = video->last_rep_index;
            if (video->bitrates && chunk_index >= 0
                && chunk_index < video->chunk_count
                && video->bitrates[chunk_index] >= 0) {
                rep_index = video->bitrates[chunk_index];
            }
            if (rep_index >= 0 && rep_index < video->rep_count) {
                double bitrate_mbps = xqc_abr_video_rep_bitrate_kbps(
                    player, video_index, rep_index) / 1000.0;
                video->stats.bitrate_sum += bitrate_mbps * delta;
                video->stats.vmaf_sum += xqc_abr_vmaf_for_bitrate_mbps(
                    bitrate_mbps) * delta;
                if (video->stats.user_ops_has_last_rep
                    && video->stats.user_ops_last_rep != rep_index
                    && video->stats.user_ops_last_rep >= 0
                    && video->stats.user_ops_last_rep < video->rep_count) {
                    double previous_mbps = xqc_abr_video_rep_bitrate_kbps(
                        player, video_index,
                        video->stats.user_ops_last_rep) / 1000.0;
                    video->stats.user_ops_switch_penalty +=
                        xqc_abr_switch_penalty_mbps(
                            bitrate_mbps - previous_mbps);
                }
                video->stats.user_ops_last_rep = rep_index;
                video->stats.user_ops_has_last_rep = 1;
            }
        }
        session->media_positions_us[video_index] = event->media_position_us;
        video->played_ts = (double)event->media_position_us / 1000000.0;
        video->played_time = video->played_ts;
        (void)xqc_video_refresh_buffered_time(video, player->duration);
        xqc_player_update_allocation_on_buffer_drop(player);
    }
}

static void
xpa_buffering_freeze(xplayer_android_session_t *session, int64_t event_time_us)
{
    if (!session || !session->buffering
        || session->buffering_active_start_us == 0) {
        return;
    }
    if (event_time_us > 0
        && (uint64_t)event_time_us > session->buffering_active_start_us) {
        session->buffering_accumulated_us +=
            (uint64_t)event_time_us - session->buffering_active_start_us;
    }
    session->buffering_active_start_us = 0;
}

static void
xpa_buffering_thaw(xplayer_android_session_t *session, int64_t event_time_us)
{
    if (!session || !session->buffering || session->paused
        || session->backgrounded || event_time_us <= 0) {
        return;
    }
    session->buffering_active_start_us = (uint64_t)event_time_us;
}

static void
xpa_finish_buffering(xplayer_android_session_t *session,
                     xqc_player_ctx_t *player,
                     xqc_video_ctx_t *video,
                     int64_t event_time_us)
{
    if (!session || !player || !video) return;
    xpa_buffering_freeze(session, event_time_us);
    if (session->buffering && session->buffering_accumulated_us > 0) {
        size_t elapsed_ms = (size_t)(
            (session->buffering_accumulated_us + 500) / 1000);
        player->rebuffering_time += elapsed_ms;
        video->stats.rebuffering_time += elapsed_ms;
        if (!session->first_frame_seen
            && session->current_video_index > 0) {
            player->ttff_time += elapsed_ms;
            video->stats.ttff_time += elapsed_ms;
        }
    }
    session->buffering = 0;
    session->buffering_active_start_us = 0;
    session->buffering_accumulated_us = 0;
}

static void
xpa_record_first_frame(xplayer_android_session_t *session,
                       xqc_player_ctx_t *player,
                       xqc_video_ctx_t *video,
                       int64_t event_time_us)
{
    if (!session || !player || !video) return;
    if (!session->first_frame_seen && session->buffering) {
        /* Freeze for every video so the pre-first-frame interval remains part
         * of rebuffering. Only videos after the warm-up contribute TTFF. */
        xpa_buffering_freeze(session, event_time_us);
        if (session->current_video_index > 0) {
            size_t elapsed_ms = (size_t)(
                (session->buffering_accumulated_us + 500) / 1000);
            player->ttff_time += elapsed_ms;
            video->stats.ttff_time += elapsed_ms;
        }
    }
    session->paused = 0;
    session->first_frame_seen = 1;
    xpa_buffering_thaw(session, event_time_us);
}

static void
xpa_reset_visit_renderer_state(xplayer_android_session_t *session)
{
    if (!session) return;
    session->first_frame_seen = 0;
    session->buffering = 0;
    session->buffering_active_start_us = 0;
    session->buffering_accumulated_us = 0;
}

/* Called only after the owner loop synchronously cancelled matching streams. */
static void
xpa_discard_cancelled_chunks(xqc_video_ctx_t *video, int before_chunk)
{
    if (!video || !video->chunks) return;
    int limit = before_chunk < 0 || before_chunk > video->chunk_count
        ? video->chunk_count : before_chunk;
    for (int chunk_index = 0; chunk_index < limit; ++chunk_index) {
        if (!video->chunks[chunk_index]) continue;
        xqc_chunk_state_t state =
            xqc_video_get_chunk_state(video, chunk_index);
        if (xqc_chunk_state_is_inflight(state)) {
            xqc_video_chunk_free(video, (uint32_t)chunk_index);
        }
    }
    video->trans_index = xqc_video_next_pending_chunk_index(video);
    if (video->trans_index < 0) video->trans_index = 0;
}

static int
xpa_reposition_video(xqc_player_ctx_t *player, xqc_video_ctx_t *video,
                     int video_index, int64_t media_position_us)
{
    if (!player || !video || video_index < 0 || video_index >= VIDEO_SIZE) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    double duration = player->duration > 0.0
        ? player->duration : XPLAYER_DURATION;
    double position_s = media_position_us > 0
        ? (double)media_position_us / 1000000.0 : 0.0;
    int target_chunk = (int)(position_s / duration);
    if (target_chunk < 0) target_chunk = 0;
    if (target_chunk > video->chunk_count) target_chunk = video->chunk_count;

    /* Interactive renderer position is authoritative and may move backward. */
    video->consumed_index = target_chunk - 1;
    if (xqc_downloader_cancel_video_before_chunk_now(
            player->downloader, video_index, target_chunk) < 0) {
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    xpa_discard_cancelled_chunks(video, target_chunk);
    return XPLAYER_BRIDGE_OK;
}

static void
xpa_playback_task_run(void *opaque)
{
    xpa_playback_task_t *task = (xpa_playback_task_t *)opaque;
    xplayer_android_session_t *session = task ? task->session : NULL;
    xqc_player_ctx_t *player = session ? session->player : NULL;
    int result = XPLAYER_BRIDGE_INVALID_STATE;
    if (!task || !session || !player) goto done;

    const xplayer_playback_event_t *event = &task->event;
    int video_index = event->video_index;
    int limit = xqc_player_download_video_count(player);
    if (video_index < 0 || video_index >= limit) {
        result = XPLAYER_BRIDGE_INVALID_ARGUMENT;
        goto done;
    }
    if (event->type == XPLAYER_PLAYBACK_EVENT_ENDED
        && atomic_load_explicit(&player->playback_completed,
                                memory_order_acquire)) {
        result = XPLAYER_BRIDGE_OK;
        goto done;
    }
    int64_t previous_media_position_us =
        session->media_positions_us[video_index];

    if (event->type == XPLAYER_PLAYBACK_EVENT_NAVIGATE) {
        int old_index = atomic_load_explicit(&player->curr_index,
                                             memory_order_acquire);
        if (old_index >= 0 && old_index < VIDEO_SIZE
            && player->videos[old_index]) {
            xplayer_playback_event_t old_event = *event;
            old_event.video_index = old_index;
            old_event.media_position_us = -1;
            xpa_apply_position(session, player, &old_event);
            xpa_finish_buffering(session, player, player->videos[old_index],
                                 event->monotonic_time_us);
            xpa_cancel_visit_writers(session, old_index,
                                     session->current_visit_epoch);
            atomic_store_explicit(&player->videos[old_index]->state,
                                  XQC_VIDEO_FINISH, memory_order_release);
            atomic_store_explicit(&player->video_cancelled_for_bw[old_index],
                                  1, memory_order_release);
            if (xqc_downloader_cancel_video_now(player->downloader,
                                                old_index) < 0) {
                result = XPLAYER_BRIDGE_IO_ERROR;
                goto done;
            }
            xpa_discard_cancelled_chunks(player->videos[old_index], -1);
        }
        xqc_video_ctx_t *target = player->videos[video_index];
        if (!target->chunks && target->chunk_count > 0) {
            target->chunks = (xqc_chunk_t **)calloc(
                (size_t)target->chunk_count, sizeof(*target->chunks));
            if (!target->chunks) {
                result = XPLAYER_BRIDGE_NO_MEMORY;
                goto done;
            }
            target->trans_index = target->consumed_index + 1;
        }
        atomic_store_explicit(&target->state, XQC_VIDEO_FINISH,
                              memory_order_release);
        atomic_store_explicit(&player->video_cancelled_for_bw[video_index], 1,
                              memory_order_release);
        int64_t restored_position = event->media_position_us >= 0
            ? event->media_position_us
            : session->media_positions_us[video_index];
        result = xpa_reposition_video(player, target, video_index,
                                      restored_position);
        if (result != XPLAYER_BRIDGE_OK) goto done;
        xqc_video_state_t reopened_state =
            xqc_video_get_inflight_chunk_index(target) >= 0
            ? XQC_VIDEO_TRANSMITTING : XQC_VIDEO_PAUSING;
        atomic_store_explicit(&target->state, reopened_state,
                              memory_order_release);
        atomic_store_explicit(&player->video_cancelled_for_bw[video_index], 0,
                              memory_order_release);
        atomic_store_explicit(&player->curr_index, video_index,
                              memory_order_release);
        session->current_video_index = video_index;
        session->current_visit_epoch = event->visit_epoch;
        xpa_reset_visit_renderer_state(session);
        atomic_store_explicit(&player->visit_epochs[video_index],
                              event->visit_epoch, memory_order_release);
        xpa_publish_visit(session, video_index, event->visit_epoch);
        atomic_fetch_add_explicit(&player->active_request_epoch, 1,
                                  memory_order_acq_rel);
        atomic_store_explicit(&player->last_allocation_update_key, UINT64_MAX,
                              memory_order_release);
    }

    xpa_apply_position(session, player, event);
    xqc_video_ctx_t *video = player->videos[video_index];
    switch (event->type) {
    case XPLAYER_PLAYBACK_EVENT_PAUSE:
        xpa_buffering_freeze(session, event->monotonic_time_us);
        session->paused = 1;
        break;
    case XPLAYER_PLAYBACK_EVENT_RESUME:
        session->paused = 0;
        xpa_buffering_thaw(session, event->monotonic_time_us);
        break;
    case XPLAYER_PLAYBACK_EVENT_FIRST_FRAME:
        xpa_record_first_frame(session, player, video,
                               event->monotonic_time_us);
        break;
    case XPLAYER_PLAYBACK_EVENT_BUFFERING_START:
        session->buffering = 1;
        session->buffering_accumulated_us = 0;
        session->buffering_active_start_us = 0;
        xpa_buffering_thaw(session, event->monotonic_time_us);
        break;
    case XPLAYER_PLAYBACK_EVENT_BUFFERING_END:
        xpa_finish_buffering(session, player, video,
                             event->monotonic_time_us);
        break;
    case XPLAYER_PLAYBACK_EVENT_BACKGROUND:
        xpa_buffering_freeze(session, event->monotonic_time_us);
        session->backgrounded = 1;
        break;
    case XPLAYER_PLAYBACK_EVENT_FOREGROUND:
        session->backgrounded = 0;
        xpa_buffering_thaw(session, event->monotonic_time_us);
        break;
    case XPLAYER_PLAYBACK_EVENT_SET_SPEED:
        if (event->playback_speed > 0.0 && isfinite(event->playback_speed)) {
            session->playback_speed = event->playback_speed;
        }
        break;
    case XPLAYER_PLAYBACK_EVENT_SEEK_TO: {
        if (event->visit_epoch != session->current_visit_epoch) {
            xpa_cancel_visit_writers(session, video_index,
                                     session->current_visit_epoch);
        }
        atomic_store_explicit(&video->state, XQC_VIDEO_FINISH,
                              memory_order_release);
        atomic_store_explicit(&player->video_cancelled_for_bw[video_index], 1,
                              memory_order_release);
        result = xpa_reposition_video(player, video, video_index,
                                      event->media_position_us);
        if (result != XPLAYER_BRIDGE_OK) goto done;
        xqc_video_state_t reopened_state =
            xqc_video_get_inflight_chunk_index(video) >= 0
            ? XQC_VIDEO_TRANSMITTING : XQC_VIDEO_PAUSING;
        atomic_store_explicit(&video->state, reopened_state,
                              memory_order_release);
        atomic_store_explicit(&player->video_cancelled_for_bw[video_index], 0,
                              memory_order_release);
        if (event->visit_epoch != session->current_visit_epoch) {
            session->current_visit_epoch = event->visit_epoch;
            atomic_store_explicit(&player->visit_epochs[video_index],
                                  event->visit_epoch, memory_order_release);
            xpa_publish_visit(session, video_index, event->visit_epoch);
        }
        atomic_fetch_add_explicit(&player->active_request_epoch, 1,
                                  memory_order_acq_rel);
        break;
    }
    case XPLAYER_PLAYBACK_EVENT_ENDED:
        atomic_store_explicit(&video->state, XQC_VIDEO_FINISH,
                              memory_order_release);
        atomic_store_explicit(&player->video_cancelled_for_bw[video_index], 1,
                              memory_order_release);
        if (xqc_downloader_cancel_video_now(player->downloader,
                                            video_index) < 0) {
            result = XPLAYER_BRIDGE_IO_ERROR;
            goto done;
        }
        xpa_discard_cancelled_chunks(video, -1);
        break;
    default:
        break;
    }

    if ((event->type == XPLAYER_PLAYBACK_EVENT_POSITION
         || event->type == XPLAYER_PLAYBACK_EVENT_FIRST_FRAME)
        && event->media_position_us >= 0 && player->duration > 0.0) {
        int previous_chunk = (int)(
            ((double)previous_media_position_us / 1000000.0)
            / player->duration);
        int current_chunk = (int)(
            ((double)event->media_position_us / 1000000.0)
            / player->duration);
        if (event->media_position_us >= previous_media_position_us) {
            xpa_telemetry_mark_consumed_range(
                session, video_index, previous_chunk, current_chunk - 1);
        }
    } else if (event->type == XPLAYER_PLAYBACK_EVENT_ENDED) {
        int previous_chunk = player->duration > 0.0
            ? (int)(((double)previous_media_position_us / 1000000.0)
                    / player->duration)
            : 0;
        xpa_telemetry_mark_consumed_range(
            session, video_index, previous_chunk, video->chunk_count - 1);
    }

    atomic_store_explicit(&player->last_allocation_update_key, UINT64_MAX,
                          memory_order_release);
    xqc_player_update_allocation(player);
    if (event->type != XPLAYER_PLAYBACK_EVENT_ENDED) {
        (void)xqc_player_send_pending_chunks(player);
    }
    xpa_emit_playback_snapshot(
        session, player, video_index,
        event->type != XPLAYER_PLAYBACK_EVENT_POSITION);
    if (event->type == XPLAYER_PLAYBACK_EVENT_ENDED
        && xqc_downloader_stop(player->downloader) < 0) {
        result = XPLAYER_BRIDGE_IO_ERROR;
        goto done;
    }
    if (event->type == XPLAYER_PLAYBACK_EVENT_ENDED) {
        atomic_store_explicit(&player->playback_completed, 1,
                              memory_order_release);
    }
    result = XPLAYER_BRIDGE_OK;

done:
    xpa_finish_playback_task(task, result);
}

/* Publish the newly created player and take the initial network snapshot in the
 * same critical section used by request_stop() and update_network().  A stop
 * that arrived while xqc_player_create() was running must be applied to this
 * player before any blocking MPD request starts. */
static int
xpa_publish_player_and_snapshot(xplayer_android_session_t *session,
                                xqc_player_ctx_t *player,
                                xpa_network_snapshot_t *snapshot)
{
    if (!session || !player || !snapshot) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }

    pthread_mutex_lock(&session->lock);
    session->player = player;
    int stop_requested = atomic_load_explicit(&session->stop_requested,
                                              memory_order_acquire);
    for (int i = 0; i < XPA_NETWORK_SLOT_COUNT; ++i) {
        snapshot->available[i] = session->network_available[i];
        snapshot->handles[i] = session->network_handles[i];
        snapshot->generations[i] = session->network_generations[i];
    }
    pthread_mutex_unlock(&session->lock);

    if (stop_requested) {
        LOGI("XPlayerSession",
             "event=worker_run_cancelled session=%p player=%p "
             "stage=player_publish",
             (void *)session, (void *)player);
        xqc_player_request_stop(player);
        return XPLAYER_BRIDGE_CANCELLED;
    }
    return XPLAYER_BRIDGE_OK;
}

/* update_network() queues downloader work while holding session->lock.  Check
 * each cached slot's generation and queue the initial value under that same
 * lock, which establishes one total order: either the initial value is queued
 * first and a newer update follows it, or the stale initial value is skipped. */
static void
xpa_apply_initial_network_snapshot(xplayer_android_session_t *session,
                                   xqc_player_ctx_t *player,
                                   const xpa_network_snapshot_t *snapshot)
{
    if (!session || !player || !player->downloader || !snapshot) return;

    for (int i = 0; i < XPA_NETWORK_SLOT_COUNT; ++i) {
        if (!snapshot->available[i]) continue;

        pthread_mutex_lock(&session->lock);
        uint64_t current_generation = session->network_generations[i];
        int current = session->player == player
            && !atomic_load_explicit(&session->stop_requested,
                                     memory_order_acquire)
            && current_generation == snapshot->generations[i]
            && session->network_available[i] == snapshot->available[i]
            && session->network_handles[i] == snapshot->handles[i];
        int rc = 0;
        if (current) {
            rc = xqc_downloader_update_network(
                player->downloader, i, snapshot->available[i],
                snapshot->handles[i]);
        }
        pthread_mutex_unlock(&session->lock);

        if (!current) {
            LOGD("XPlayerNet",
                 "event=initial_network_skipped session=%p player=%p kind=%s "
                 "snapshot_generation=%" PRIu64
                 " current_generation=%" PRIu64 " reason=superseded_or_stopped",
                 (void *)session, (void *)player,
                 xpa_network_kind_name((xplayer_network_type_t)i),
                 snapshot->generations[i], current_generation);
        } else if (rc < 0) {
            LOGW("XPlayerNet",
                 "event=initial_network_enqueue_failed session=%p player=%p "
                 "kind=%s generation=%" PRIu64 " handle=0x%016" PRIx64,
                 (void *)session, (void *)player,
                 xpa_network_kind_name((xplayer_network_type_t)i),
                 snapshot->generations[i], snapshot->handles[i]);
        }
    }
}

static int
xpa_playback_loop_outcome(const xplayer_android_session_t *session,
                          const xqc_player_ctx_t *player, int loop_result)
{
    if (!session || !player) return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        return XPLAYER_BRIDGE_CANCELLED;
    }
    if (loop_result < 0) return XPLAYER_BRIDGE_IO_ERROR;
    if (session->config.playback_mode == XPLAYER_PLAYBACK_INTERACTIVE
        && !atomic_load_explicit(&player->playback_completed,
                                 memory_order_acquire)) {
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    return XPLAYER_BRIDGE_OK;
}

static int
xpa_run_player(xplayer_android_session_t *session)
{
    LOGI("XPlayerSession",
         "event=worker_run_begin session=%p mode=%s algorithm=%s seed=%" PRIu64
         " r=%d",
         (void *)session, xpa_mode_name(session->config.playback_mode),
         xpa_algorithm_name(session->config.algorithm), session->config.seed,
         session->config.reinjection);
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        LOGI("XPlayerSession",
             "event=worker_run_cancelled session=%p stage=before_player_create",
             (void *)session);
        return XPLAYER_BRIDGE_CANCELLED;
    }
    xqc_player_ctx_t *player = xqc_player_create(&session->args);
    if (!player) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p stage=player_create error=%d",
             (void *)session, XPLAYER_BRIDGE_IO_ERROR);
        return XPLAYER_BRIDGE_IO_ERROR;
    }

    xpa_network_snapshot_t initial_networks;
    memset(&initial_networks, 0, sizeof(initial_networks));
    int publish_result = xpa_publish_player_and_snapshot(
        session, player, &initial_networks);
    if (publish_result != XPLAYER_BRIDGE_OK) return publish_result;
    LOGI("XPlayerSession",
         "event=player_ready session=%p player=%p dl=%p",
         (void *)session, (void *)player, (void *)player->downloader);

    xqc_player_transfer_observer_t observer = {
        .opaque = session,
        .begin = xpa_transfer_begin,
        .append = xpa_transfer_append,
        .complete = xpa_transfer_complete,
        .playback_progress = xpa_telemetry_playback_progress,
        .chunk_state = xpa_telemetry_chunk_state,
        .scheduler_state = xpa_telemetry_scheduler_state,
        .bandwidth_allocation = xpa_telemetry_bandwidth_allocation,
        .path_bandwidths = xpa_telemetry_path_bandwidths,
    };
    xqc_player_set_transfer_observer(player, &observer);

    xpa_apply_initial_network_snapshot(session, player, &initial_networks);
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        xqc_player_request_stop(player);
        return XPLAYER_BRIDGE_CANCELLED;
    }
    if (xqc_player_mpd_init(player) < 0 || !player->mpd) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p dl=%p stage=mpd_init "
             "error=%d",
             (void *)session, (void *)player, (void *)player->downloader,
             XPLAYER_BRIDGE_IO_ERROR);
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        return XPLAYER_BRIDGE_CANCELLED;
    }
    if (xqc_player_video_init(player) < 0 || !player->videos[0]
        || player->videos[0]->rep_count <= 0
        || player->videos[0]->chunk_count <= 0
        || !player->videos[0]->switch_model) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p dl=%p "
             "stage=video_init error=%d",
             (void *)session, (void *)player, (void *)player->downloader,
             XPLAYER_BRIDGE_IO_ERROR);
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        return XPLAYER_BRIDGE_CANCELLED;
    }

    int metadata_alias_rc = xpa_publish_seeded_metadata_aliases(session);
    if (metadata_alias_rc != XPLAYER_BRIDGE_OK) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p "
             "stage=seeded_metadata_alias error=%d",
             (void *)session, (void *)player, metadata_alias_rc);
        return metadata_alias_rc;
    }

    int video_count = session->config.playback_mode
        == XPLAYER_PLAYBACK_SEEDED_SIMULATION
        ? VIDEO_SIZE : (int)session->config.source_count;
    int telemetry_rc = xpa_telemetry_configure_cache(
        session, video_count, player->videos[0]->chunk_count);
    if (telemetry_rc != XPLAYER_BRIDGE_OK) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p stage=telemetry_init "
             "error=%d", (void *)session, (void *)player, telemetry_rc);
        return telemetry_rc;
    }

    if (player->config.enable_smdp_allocation
        && xqc_allocation_async_start(&player->alloc_async,
                                      XQC_SMDP_RUN_INTERVAL_MS) < 0) {
        xpa_emit(session, XPLAYER_EVENT_LOG, 0, 0, 0.0,
                 "SMDP allocation worker could not start");
    }
    xqc_downloader_set_break_on_idle(player->downloader, 0);
    if (xqc_player_start_retry_thread(player) < 0) {
        xpa_emit(session, XPLAYER_EVENT_LOG, 0, 0, 0.0,
                 "request retry worker could not start");
    }
    if (session->config.playback_mode == XPLAYER_PLAYBACK_SEEDED_SIMULATION
        && xqc_player_start_consumer(player) < 0) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p stage=consumer_start "
             "error=%d",
             (void *)session, (void *)player, XPLAYER_BRIDGE_IO_ERROR);
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    xqc_player_idle_begin(player);
    if (xqc_player_send_pending_chunks(player) != 0) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p stage=initial_send "
             "error=%d",
             (void *)session, (void *)player, XPLAYER_BRIDGE_IO_ERROR);
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        return XPLAYER_BRIDGE_CANCELLED;
    }

    pthread_mutex_lock(&session->lock);
    session->playback_loop_ready = 1;
    pthread_mutex_unlock(&session->lock);
    LOGI("XPlayerSession",
         "event=metadata_ready session=%p player=%p video_count=%d "
         "chunk_count=%d representation_count=%d duration_sec=%.6f",
         (void *)session, (void *)player, video_count,
         player->videos[0]->chunk_count, player->videos[0]->rep_count,
         player->duration);
    xpa_emit(session, XPLAYER_EVENT_METADATA_READY, video_count,
             player->videos[0]->chunk_count, player->duration, NULL);
    /* Initial request callbacks may already have published a full cache image.
     * Emit a self-contained image at the metadata boundary as a bridge-level
     * guarantee for every consumer, including one that starts reducing events
     * at METADATA_READY.  The Android reducer also preserves a same-shape
     * pre-metadata image, but correctness must not depend on that app policy. */
    xpa_emit_full_download_snapshot(session);

    LOGI("XPlayerSession",
         "event=playback_loop_enter session=%p player=%p dl=%p",
         (void *)session, (void *)player, (void *)player->downloader);
    int loop_result = xqc_downloader_run(player->downloader);
    LOGI("XPlayerSession",
         "event=playback_loop_exit session=%p player=%p dl=%p result=%d "
         "stop_requested=%d",
         (void *)session, (void *)player, (void *)player->downloader,
         loop_result,
         atomic_load_explicit(&session->stop_requested,
                              memory_order_acquire));
    int stop_requested = atomic_load_explicit(&session->stop_requested,
                                              memory_order_acquire);
    if (stop_requested || loop_result < 0) {
        xqc_player_request_stop(player);
    }
    (void)xqc_player_join_consumer(player);
    int outcome = xpa_playback_loop_outcome(session, player, loop_result);
    if (outcome == XPLAYER_BRIDGE_IO_ERROR) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p player=%p dl=%p "
             "stage=playback_loop error=%d downloader_result=%d "
             "playback_completed=%d",
             (void *)session, (void *)player, (void *)player->downloader,
             XPLAYER_BRIDGE_IO_ERROR, loop_result,
             atomic_load_explicit(&player->playback_completed,
                                  memory_order_acquire));
    }
    return outcome;
}

static void *
xpa_worker(void *opaque)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    int result = xpa_run_player(session);
    xpa_close_playback_loop(session, XPLAYER_BRIDGE_CLOSED);
    xpa_close_all_transfers(session);
    xpa_telemetry_finish_session(session);

    xqc_player_ctx_t *player = NULL;
    pthread_mutex_lock(&session->lock);
    player = session->player;
    session->worker_result = result;
    pthread_mutex_unlock(&session->lock);
    if (player) {
        uint64_t received_bytes;
        uint64_t consumed_bytes;
        pthread_mutex_lock(&session->telemetry_lock);
        received_bytes = session->telemetry_media_received_bytes;
        consumed_bytes = session->telemetry_consumed_bytes;
        pthread_mutex_unlock(&session->telemetry_lock);
        if (xpa_uses_segment_store_consumption(session)) {
            xplayer_segment_store_stats_t store_stats = {
                .struct_size = sizeof(store_stats),
            };
            if (xplayer_segment_store_get_stats(session->segment_store,
                                                &store_stats)
                == XPLAYER_BRIDGE_OK) {
                consumed_bytes = store_stats.media_bytes_read;
                pthread_mutex_lock(&session->telemetry_lock);
                session->telemetry_consumed_bytes = consumed_bytes;
                pthread_mutex_unlock(&session->telemetry_lock);
                for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT
                                && i < XPLAYER_SEGMENT_STORE_MAX_VIDEO_COUNT;
                     ++i) {
                    if (player->videos[i]) {
                        player->videos[i]->stats.consume_size =
                            xpa_u64_to_size(
                                store_stats.media_bytes_read_by_video[i]);
                    }
                }
            }
        }
        xpa_emit_download_snapshot(session, 1);
        char *metrics = xpa_build_final_metrics_json(
            player, received_bytes, consumed_bytes);
        if (metrics) {
            xpa_emit(session, XPLAYER_EVENT_FINAL_METRICS,
                     xpa_u64_to_i64(received_bytes),
                     xpa_u64_to_i64(consumed_bytes),
                     (double)player->rebuffering_time / 1000.0, metrics);
            free(metrics);
        } else {
            LOGE("XPlayerTelemetry",
                 "event=final_metrics_dropped reason=reference_qoe_invalid");
            result = XPLAYER_BRIDGE_IO_ERROR;
        }
    }
    pthread_mutex_lock(&session->lock);
    session->worker_result = result;
    pthread_mutex_unlock(&session->lock);
    if (result != XPLAYER_BRIDGE_OK && result != XPLAYER_BRIDGE_CANCELLED) {
        LOGE("XPlayerSession",
             "event=session_fatal session=%p stage=worker_complete result=%d",
             (void *)session, result);
        xpa_emit(session, XPLAYER_EVENT_ERROR, result, 0, 0.0,
                 "native XPlayer failed");
    }
    LOGI("XPlayerSession",
         "event=worker_complete session=%p result=%d player=%p",
         (void *)session, result, (void *)player);
    xpa_emit(session, XPLAYER_EVENT_COMPLETED, result, 0, 0.0, NULL);
    return NULL;
}

static int
xpa_create(const xplayer_bridge_config_t *config,
           const xplayer_bridge_callbacks_t *callbacks,
           void **out_session)
{
    const size_t config_min = offsetof(xplayer_bridge_config_t, segment_store)
                              + sizeof(config->segment_store);
    if (!config || !out_session || config->struct_size < config_min
        || !config->sources || config->source_count == 0
        || config->source_count > VIDEO_SIZE || config->reinjection != 2
        || (config->playback_mode != XPLAYER_PLAYBACK_SEEDED_SIMULATION
            && config->playback_mode != XPLAYER_PLAYBACK_INTERACTIVE)
        || (config->playback_mode == XPLAYER_PLAYBACK_INTERACTIVE
            && !config->segment_store)
        || (config->playback_mode == XPLAYER_PLAYBACK_SEEDED_SIMULATION
            && ((config->simulation_video_count != 0
                 && config->simulation_video_count != VIDEO_SIZE)
                || (config->simulation_play_count != 0
                    && config->simulation_play_count
                       != XPLAYER_PLAY_VIDEO_COUNT)))) {
        LOGE("XPlayerSession",
             "event=session_create_failed reason=invalid_config config=%p",
             (const void *)config);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    if (callbacks
        && callbacks->struct_size
           < offsetof(xplayer_bridge_callbacks_t, on_event)
             + sizeof(callbacks->on_event)) {
        LOGE("XPlayerSession",
             "event=session_create_failed reason=callback_abi_mismatch "
             "config=%p callbacks=%p",
             (const void *)config, (const void *)callbacks);
        return XPLAYER_BRIDGE_ABI_MISMATCH;
    }

    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    if (!session) {
        LOGE("XPlayerSession",
             "event=session_create_failed reason=no_memory");
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    session->config = *config;
    if (callbacks) session->callbacks = *callbacks;
    session->worker_result = XPLAYER_BRIDGE_INVALID_STATE;
    session->current_visit_epoch = 1;
    session->current_video_index = 0;
    session->playback_speed = 1.0;
    session->telemetry_current_video_index = 0;
    session->telemetry_active_video_index = -1;
    session->telemetry_active_chunk_index = -1;
    session->telemetry_active_representation_index = -1;
    atomic_init(&session->stop_requested, 0);
    atomic_init(&session->callbacks_enabled, 1);
    atomic_init(&session->transfers_closed, 0);
    if (pthread_mutex_init(&session->lock, NULL) != 0) {
        LOGE("XPlayerSession",
             "event=session_create_failed session=%p stage=session_mutex",
             (void *)session);
        free(session);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (pthread_cond_init(&session->join_cond, NULL) != 0) {
        LOGE("XPlayerSession",
             "event=session_create_failed session=%p stage=join_condition",
             (void *)session);
        pthread_mutex_destroy(&session->lock);
        free(session);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (pthread_mutex_init(&session->transfer_lock, NULL) != 0) {
        LOGE("XPlayerSession",
             "event=session_create_failed session=%p stage=transfer_mutex",
             (void *)session);
        pthread_cond_destroy(&session->join_cond);
        pthread_mutex_destroy(&session->lock);
        free(session);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (pthread_mutex_init(&session->telemetry_lock, NULL) != 0) {
        LOGE("XPlayerSession",
             "event=session_create_failed session=%p stage=telemetry_mutex",
             (void *)session);
        pthread_mutex_destroy(&session->transfer_lock);
        pthread_cond_destroy(&session->join_cond);
        pthread_mutex_destroy(&session->lock);
        free(session);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (config->segment_store) {
        session->segment_store = config->segment_store;
        xplayer_segment_store_retain(session->segment_store);
    }
    int rc = xpa_prepare_args(session);
    if (rc != XPLAYER_BRIDGE_OK) {
        LOGE("XPlayerSession",
             "event=session_create_failed session=%p stage=prepare_args "
             "error=%d",
             (void *)session, rc);
        if (session->segment_store) {
            xplayer_segment_store_release(session->segment_store);
        }
        pthread_mutex_destroy(&session->telemetry_lock);
        pthread_mutex_destroy(&session->transfer_lock);
        pthread_cond_destroy(&session->join_cond);
        pthread_mutex_destroy(&session->lock);
        xpa_free_source_headers(session);
        free(session);
        return rc;
    }
    *out_session = session;
    LOGI("XPlayerSession",
         "event=session_created session=%p mode=%s algorithm=%s seed=%" PRIu64
         " r=%d sources=%zu simulation_videos=%d "
         "simulation_plays=%d synthetic_user_ops=%d scheduler=%s "
         "smdp_k=%d amphi_min_play_prob=%.3f client_cc=%d mp_ack_k=%.3f",
         (void *)session, xpa_mode_name(config->playback_mode),
         xpa_algorithm_name(config->algorithm), config->seed,
         config->reinjection, config->source_count,
         config->simulation_video_count, config->simulation_play_count,
         config->enable_synthetic_user_ops, session->args.quic_cfg.mp_sched,
         session->args.video_cfg.smdp_k,
         session->args.video_cfg.amphi_min_play_prob,
         (int)session->args.net_cfg.cc, session->args.quic_cfg.mp_ack_k);
    return XPLAYER_BRIDGE_OK;
}

static int
xpa_start_async(void *opaque)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session) return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    LOGI("XPlayerSession", "event=session_start_requested session=%p",
         (void *)session);
    pthread_mutex_lock(&session->lock);
    if (session->worker_started || session->worker_joined
        || atomic_load_explicit(&session->stop_requested,
                                memory_order_acquire)) {
        pthread_mutex_unlock(&session->lock);
        LOGW("XPlayerSession",
             "event=session_start_rejected session=%p reason=invalid_state",
             (void *)session);
        return XPLAYER_BRIDGE_INVALID_STATE;
    }
    session->worker_started = 1;
    int rc = pthread_create(&session->worker_tid, NULL, xpa_worker, session);
    if (rc != 0) session->worker_started = 0;
    pthread_mutex_unlock(&session->lock);
    if (rc == 0) {
        LOGI("XPlayerSession", "event=session_started session=%p",
             (void *)session);
    } else {
        LOGE("XPlayerSession",
             "event=session_start_failed session=%p pthread_error=%d",
             (void *)session, rc);
    }
    return rc == 0 ? XPLAYER_BRIDGE_OK : XPLAYER_BRIDGE_IO_ERROR;
}

static int
xpa_request_stop(void *opaque)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session) return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    pthread_mutex_lock(&session->lock);
    int already_requested = atomic_load_explicit(&session->stop_requested,
                                                  memory_order_acquire);
    xqc_player_ctx_t *player = session->player;
    atomic_store_explicit(&session->stop_requested, 1, memory_order_release);
    if (player) xqc_player_request_stop(player);
    pthread_mutex_unlock(&session->lock);
    LOGI("XPlayerSession",
         "event=session_stop_requested session=%p repeated=%d player=%p dl=%p",
         (void *)session, already_requested, (void *)player,
         player ? (void *)player->downloader : NULL);
    return XPLAYER_BRIDGE_OK;
}

static int
xpa_join(void *opaque)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session) return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    LOGI("XPlayerSession", "event=session_join_requested session=%p",
         (void *)session);
    pthread_mutex_lock(&session->lock);
    if (!session->worker_started || session->worker_joined) {
        pthread_mutex_unlock(&session->lock);
        return XPLAYER_BRIDGE_OK;
    }
    if (pthread_equal(pthread_self(), session->worker_tid)) {
        pthread_mutex_unlock(&session->lock);
        return XPLAYER_BRIDGE_INVALID_STATE;
    }
    if (session->worker_joining) {
        while (!session->worker_joined) {
            pthread_cond_wait(&session->join_cond, &session->lock);
        }
        pthread_mutex_unlock(&session->lock);
        return XPLAYER_BRIDGE_OK;
    }
    session->worker_joining = 1;
    pthread_t worker = session->worker_tid;
    pthread_mutex_unlock(&session->lock);
    int rc = pthread_join(worker, NULL);
    pthread_mutex_lock(&session->lock);
    if (rc == 0) session->worker_joined = 1;
    session->worker_joining = 0;
    pthread_cond_broadcast(&session->join_cond);
    pthread_mutex_unlock(&session->lock);
    LOGI("XPlayerSession",
         "event=session_join_complete session=%p outcome=%s pthread_error=%d",
         (void *)session, rc == 0 ? "success" : "failure", rc);
    return rc == 0 ? XPLAYER_BRIDGE_OK : XPLAYER_BRIDGE_IO_ERROR;
}

static void
xpa_destroy(void *opaque)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session) return;
    LOGI("XPlayerSession", "event=session_destroy_begin session=%p",
         (void *)session);
    (void)xpa_request_stop(session);
    (void)xpa_join(session);
    atomic_store_explicit(&session->callbacks_enabled, 0,
                          memory_order_release);
    if (session->player) {
        xqc_player_set_transfer_observer(session->player, NULL);
        xqc_player_destroy(session->player);
        session->player = NULL;
    }
    xpa_free_transfers(session);
    xpa_free_source_headers(session);
    if (session->segment_store) {
        xplayer_segment_store_release(session->segment_store);
    }
    free(session->telemetry_chunk_states);
    free(session->telemetry_chunk_representations);
    pthread_mutex_destroy(&session->telemetry_lock);
    pthread_mutex_destroy(&session->transfer_lock);
    pthread_cond_destroy(&session->join_cond);
    pthread_mutex_destroy(&session->lock);
    LOGI("XPlayerSession", "event=session_destroy_complete session=%p",
         (void *)session);
    free(session);
}

static int
xpa_update_network(void *opaque, xplayer_network_type_t network_type,
                   int available, uint64_t network_handle)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session || network_type < XPLAYER_NETWORK_WIFI
        || network_type > XPLAYER_NETWORK_OTHER
        || (available && network_handle == 0)) {
        LOGE("XPlayerNet",
             "event=network_update_rejected session=%p kind=%s available=%d "
             "handle=0x%016" PRIx64 " reason=invalid_argument",
             (void *)session, xpa_network_kind_name(network_type), available,
             network_handle);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    LOGI("XPlayerNet",
         "event=network_update_requested session=%p kind=%s available=%d "
         "handle=0x%016" PRIx64,
         (void *)session, xpa_network_kind_name(network_type), available,
         network_handle);
    pthread_mutex_lock(&session->lock);
    session->network_available[network_type] = available ? 1 : 0;
    session->network_handles[network_type] = available ? network_handle : 0;
    session->network_generations[network_type]++;
    if (session->network_generations[network_type] == 0) {
        /* Reserve zero for the untouched initial state. */
        session->network_generations[network_type] = 1;
    }
    uint64_t generation = session->network_generations[network_type];
    int rc = XPLAYER_BRIDGE_OK;
    xqc_downloader_t *downloader = session->player
        ? session->player->downloader : NULL;
    if (downloader
        && xqc_downloader_update_network(downloader,
                                         network_type, available,
                                         network_handle) < 0) {
        rc = XPLAYER_BRIDGE_IO_ERROR;
    }
    pthread_mutex_unlock(&session->lock);
    if (!downloader) {
        LOGI("XPlayerNet",
             "event=network_update_cached session=%p kind=%s available=%d "
             "handle=0x%016" PRIx64 " generation=%" PRIu64
             " reason=downloader_not_ready",
             (void *)session, xpa_network_kind_name(network_type), available,
             network_handle, generation);
    } else if (rc == XPLAYER_BRIDGE_OK) {
        LOGI("XPlayerNet",
             "event=network_update_forwarded session=%p dl=%p kind=%s "
             "available=%d handle=0x%016" PRIx64 " generation=%" PRIu64,
             (void *)session, (void *)downloader,
             xpa_network_kind_name(network_type), available, network_handle,
             generation);
    } else {
        LOGE("XPlayerNet",
             "event=network_update_forward_failed session=%p dl=%p kind=%s "
             "available=%d handle=0x%016" PRIx64
             " generation=%" PRIu64 " error=%d",
             (void *)session, (void *)downloader,
             xpa_network_kind_name(network_type), available, network_handle,
             generation, rc);
    }
    return rc;
}

static int
xpa_playback_event(void *opaque, const xplayer_playback_event_t *event)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    if (!session || !event || event->struct_size < sizeof(*event)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    if (session->config.playback_mode != XPLAYER_PLAYBACK_INTERACTIVE) {
        return XPLAYER_BRIDGE_INVALID_STATE;
    }
    if (event->type < XPLAYER_PLAYBACK_EVENT_FIRST_FRAME
        || event->type > XPLAYER_PLAYBACK_EVENT_FOREGROUND
        || event->video_index < 0
        || (size_t)event->video_index >= session->config.source_count
        || ((event->type == XPLAYER_PLAYBACK_EVENT_NAVIGATE
             || event->type == XPLAYER_PLAYBACK_EVENT_SEEK_TO)
            && event->visit_epoch == 0)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    xpa_playback_task_t *task =
        (xpa_playback_task_t *)calloc(1, sizeof(*task));
    if (!task) return XPLAYER_BRIDGE_NO_MEMORY;
    task->session = session;
    task->event = *event;
    task->result = XPLAYER_BRIDGE_INVALID_STATE;
    if (pthread_mutex_init(&task->lock, NULL) != 0) {
        free(task);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (pthread_cond_init(&task->done_cond, NULL) != 0) {
        pthread_mutex_destroy(&task->lock);
        free(task);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }

    pthread_mutex_lock(&session->lock);
    xqc_player_ctx_t *player = session->player;
    if (event->type == XPLAYER_PLAYBACK_EVENT_ENDED && player
        && atomic_load_explicit(&player->playback_completed,
                                memory_order_acquire)) {
        pthread_mutex_unlock(&session->lock);
        pthread_cond_destroy(&task->done_cond);
        pthread_mutex_destroy(&task->lock);
        free(task);
        return XPLAYER_BRIDGE_OK;
    }
    if (atomic_load_explicit(&session->stop_requested,
                             memory_order_acquire)) {
        pthread_mutex_unlock(&session->lock);
        pthread_cond_destroy(&task->done_cond);
        pthread_mutex_destroy(&task->lock);
        free(task);
        return XPLAYER_BRIDGE_CLOSED;
    }
    if (!player || !player->downloader || !session->playback_loop_ready) {
        pthread_mutex_unlock(&session->lock);
        pthread_cond_destroy(&task->done_cond);
        pthread_mutex_destroy(&task->lock);
        free(task);
        return XPLAYER_BRIDGE_INVALID_STATE;
    }
    int on_owner_thread = session->worker_started
        && pthread_equal(pthread_self(), session->worker_tid);
    if (on_owner_thread) {
        pthread_mutex_unlock(&session->lock);
        xpa_playback_task_run(task);
    } else {
        task->next = session->pending_playback_tasks;
        session->pending_playback_tasks = task;
        if (xqc_downloader_post(player->downloader, xpa_playback_task_run,
                                task) < 0) {
            xpa_unlink_playback_task_locked(session, task);
            pthread_mutex_unlock(&session->lock);
            pthread_cond_destroy(&task->done_cond);
            pthread_mutex_destroy(&task->lock);
            free(task);
            return XPLAYER_BRIDGE_IO_ERROR;
        }
        pthread_mutex_unlock(&session->lock);
    }

    pthread_mutex_lock(&task->lock);
    while (!task->done) pthread_cond_wait(&task->done_cond, &task->lock);
    int result = task->result;
    pthread_mutex_unlock(&task->lock);
    pthread_cond_destroy(&task->done_cond);
    pthread_mutex_destroy(&task->lock);
    free(task);
    return result;
}

static const xplayer_bridge_api_v1_t g_xpa_api_v1 = {
    .abi_version = XPLAYER_BRIDGE_ABI_VERSION,
    .struct_size = sizeof(xplayer_bridge_api_v1_t),
    .create = xpa_create,
    .start_async = xpa_start_async,
    .request_stop = xpa_request_stop,
    .join = xpa_join,
    .destroy = xpa_destroy,
    .update_network = xpa_update_network,
    .playback_event = xpa_playback_event,
};

XPLAYER_BRIDGE_EXPORT const xplayer_bridge_api_v1_t *
xplayer_bridge_get_api_v1(void)
{
    return &g_xpa_api_v1;
}
