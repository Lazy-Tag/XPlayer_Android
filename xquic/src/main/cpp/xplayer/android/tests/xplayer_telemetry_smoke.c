/*
 * Exact Android-provider telemetry contract without a JVM or live server.
 * The provider TU is included so this locks the JSON field names, cache
 * flattening order, state codes, validity flags, and progress throttling that
 * cross JNI in production.
 */
#include "../xplayer_android_provider.c"

#include <assert.h>
#include <string.h>

/* This focused provider test intentionally does not link xplayer_init.c.
 * Variable-ladder helpers reference the production per-video MPD accessor in
 * functions that are outside the telemetry paths under test, so satisfy that
 * seam explicitly instead of pulling the downloader/parser graph into this
 * small host binary. */
xqc_mpd_ctx_t *
xqc_player_mpd_for_video(const xqc_player_ctx_t *player, int video_index)
{
    (void)player;
    (void)video_index;
    return NULL;
}

int
xqc_player_collect_reference_qoe(
    xqc_player_ctx_t *player, xqc_player_reference_qoe_t *out)
{
    (void)player;
    memset(out, 0, sizeof(*out));
    out->video_count = XPLAYER_PLAY_VIDEO_COUNT;
    out->qoe = 1.25;
    out->avg_bitrate_mbps = 2.5;
    out->avg_vmaf = 82.0;
    out->switch_penalty = 0.2;
    out->rebuffering_time_sec = 0.05;
    out->ttff_sec = 0.02;
    out->played_time_sec = 20.0;
    out->waste_rate = 0.1;
    out->consume_time_ms = 20000.0;
    out->recv_video_time_ms = 40000.0;
    out->received_bytes = 12000;
    out->consume_bytes = 9000;
    out->recv_video_bytes = 10000;
    out->idle_time_sec = 0.25;
    out->avg_task_time_sec = 0.01;
    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; ++i) {
        out->videos[i].video_index = i;
        out->videos[i].consumed_index = -1;
        out->videos[i].qoe = 1.25;
        out->videos[i].bitrate_mbps = 2.5;
        out->videos[i].vmaf = 82.0;
        out->videos[i].rebuffering_time_sec = 0.05;
        out->videos[i].switch_penalty = 0.2;
        out->videos[i].ttff_sec = 0.02;
        out->videos[i].waste_rate = 0.1;
        out->videos[i].consume_time_ms = 2000.0;
        out->videos[i].recv_video_time_ms = 4000.0;
        out->videos[i].consume_bytes = 900;
        out->videos[i].recv_bytes = 1000;
    }
    return 0;
}

typedef struct telemetry_capture_s {
    xplayer_android_session_t *session;
    int playback_count;
    int download_count;
    int segment_available_count;
    int event_count;
    xplayer_event_type_t previous_event_type;
    xplayer_event_type_t last_event_type;
    int snapshot_sequence_contiguous;
    uint64_t last_snapshot_sequence;
    double playback_value;
    int64_t playback_arg1;
    int reenter_download_once;
    int reentrant_full_saw_metadata_before;
    char playback[2048];
    char download[32768];
} telemetry_capture_t;

static void
capture_event(void *opaque, const xplayer_event_t *event)
{
    telemetry_capture_t *capture = (telemetry_capture_t *)opaque;
    if (!capture || !event) return;
    capture->event_count++;
    capture->previous_event_type = capture->last_event_type;
    capture->last_event_type = event->type;
    if (event->type == XPLAYER_EVENT_SEGMENT_AVAILABLE) {
        capture->segment_available_count++;
        return;
    }
    if (!event->payload) return;
    char *target = NULL;
    size_t capacity = 0;
    if (event->type == XPLAYER_EVENT_PLAYBACK_SNAPSHOT) {
        capture->playback_count++;
        capture->playback_value = event->value;
        capture->playback_arg1 = event->arg1;
        target = capture->playback;
        capacity = sizeof(capture->playback);
    } else if (event->type == XPLAYER_EVENT_DOWNLOAD_SNAPSHOT) {
        capture->download_count++;
        target = capture->download;
        capacity = sizeof(capture->download);
    } else {
        return;
    }
    size_t length = event->payload_size < capacity - 1
        ? event->payload_size : capacity - 1;
    memcpy(target, event->payload, length);
    target[length] = '\0';
    if (event->type == XPLAYER_EVENT_DOWNLOAD_SNAPSHOT) {
        const char *marker = strstr(target, "\"snapshotSequence\":");
        uint64_t sequence = 0;
        if (!marker
            || sscanf(marker, "\"snapshotSequence\":%" SCNu64,
                      &sequence) != 1
            || sequence != capture->last_snapshot_sequence + 1) {
            capture->snapshot_sequence_contiguous = 0;
        }
        capture->last_snapshot_sequence = sequence;
        if (capture->reenter_download_once) {
            capture->reenter_download_once = 0;
            capture->reentrant_full_saw_metadata_before =
                capture->previous_event_type
                == XPLAYER_EVENT_METADATA_READY;
            xpa_emit_download_snapshot(capture->session, 1);
        }
    }
}

static void
assert_contains(const char *payload, const char *fragment)
{
    assert(payload != NULL);
    assert(fragment != NULL);
    assert(strstr(payload, fragment) != NULL);
}

typedef struct full_snapshot_race_s {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int callback_entries;
    int first_blocked;
    int release_first;
    char newer_payload[32768];
} full_snapshot_race_t;

static void
capture_full_snapshot_race(void *opaque, const xplayer_event_t *event)
{
    full_snapshot_race_t *race = (full_snapshot_race_t *)opaque;
    if (!race || !event || event->type != XPLAYER_EVENT_DOWNLOAD_SNAPSHOT
        || !event->payload) {
        return;
    }

    pthread_mutex_lock(&race->lock);
    race->callback_entries++;
    if (race->callback_entries == 1) {
        race->first_blocked = 1;
        pthread_cond_broadcast(&race->changed);
        while (!race->release_first) {
            pthread_cond_wait(&race->changed, &race->lock);
        }
    } else if (race->callback_entries == 2) {
        size_t length = event->payload_size < sizeof(race->newer_payload) - 1
            ? event->payload_size : sizeof(race->newer_payload) - 1;
        memcpy(race->newer_payload, event->payload, length);
        race->newer_payload[length] = '\0';
        pthread_cond_broadcast(&race->changed);
    }
    pthread_mutex_unlock(&race->lock);
}

static void *
emit_blocked_full_snapshot(void *opaque)
{
    xpa_emit_full_download_snapshot((xplayer_android_session_t *)opaque);
    return NULL;
}

static void
full_snapshot_pending_until_callback(void)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    full_snapshot_race_t *race =
        (full_snapshot_race_t *)calloc(1, sizeof(*race));
    assert(session != NULL && race != NULL);
    assert(pthread_mutex_init(&session->telemetry_lock, NULL) == 0);
    assert(pthread_mutex_init(&session->transfer_lock, NULL) == 0);
    assert(pthread_mutex_init(&race->lock, NULL) == 0);
    assert(pthread_cond_init(&race->changed, NULL) == 0);
    atomic_init(&session->callbacks_enabled, 1);
    session->callbacks.struct_size = sizeof(session->callbacks);
    session->callbacks.opaque = race;
    session->callbacks.on_event = capture_full_snapshot_race;
    session->telemetry_active_video_index = -1;
    session->telemetry_active_chunk_index = -1;
    session->telemetry_active_representation_index = -1;
    assert(xpa_telemetry_configure_cache(session, 1, 2)
           == XPLAYER_BRIDGE_OK);

    /* Simulate a full pre-metadata image that already returned, then change one
     * cell and mark that generation delivered.  A metadata-boundary force-full
     * is the only reason the next image initially needs arrays. */
    pthread_mutex_lock(&session->telemetry_lock);
    assert(xpa_telemetry_set_chunk_locked(
               session, 0, 0, 3, XQC_PLAYER_CACHE_INFLIGHT));
    session->telemetry_last_cache_emitted_sequence =
        session->telemetry_cache_sequence;
    pthread_mutex_unlock(&session->telemetry_lock);

    pthread_t older_full;
    assert(pthread_create(&older_full, NULL, emit_blocked_full_snapshot,
                          session) == 0);
    pthread_mutex_lock(&race->lock);
    while (!race->first_blocked) {
        pthread_cond_wait(&race->changed, &race->lock);
    }
    pthread_mutex_unlock(&race->lock);

    /* Deliver a higher snapshotSequence while the forced full callback is
     * blocked.  It must also be self-contained so a stale-event reducer may
     * safely reject the older callback. */
    xpa_emit_download_snapshot(session, 1);
    pthread_mutex_lock(&race->lock);
    assert(race->callback_entries == 2);
    assert_contains(race->newer_payload, "\"snapshotSequence\":2");
    assert_contains(race->newer_payload, "\"chunkStates\":[2,0]");
    assert_contains(race->newer_payload,
                    "\"chunkRepresentations\":[3,-1]");
    race->release_first = 1;
    pthread_cond_broadcast(&race->changed);
    pthread_mutex_unlock(&race->lock);
    assert(pthread_join(older_full, NULL) == 0);

    pthread_mutex_lock(&session->telemetry_lock);
    assert(!session->telemetry_force_cache_pending);
    assert(session->telemetry_last_cache_emitted_sequence
           == session->telemetry_cache_sequence);
    pthread_mutex_unlock(&session->telemetry_lock);

    free(session->telemetry_chunk_states);
    free(session->telemetry_chunk_representations);
    pthread_cond_destroy(&race->changed);
    pthread_mutex_destroy(&race->lock);
    pthread_mutex_destroy(&session->transfer_lock);
    pthread_mutex_destroy(&session->telemetry_lock);
    free(race);
    free(session);
}

static void
assert_not_contains(const char *payload, const char *fragment)
{
    assert(payload != NULL);
    assert(fragment != NULL);
    assert(strstr(payload, fragment) == NULL);
}

static void
final_metrics_contains_complete_reference_breakdown(void)
{
    xqc_player_ctx_t player;
    xqc_abr_ctx_t abr;
    xqc_video_ctx_t videos[XPLAYER_PLAY_VIDEO_COUNT];
    memset(&player, 0, sizeof(player));
    memset(&abr, 0, sizeof(abr));
    memset(videos, 0, sizeof(videos));
    player.abr = &abr;
    player.played_time = 20.0;
    player.rebuffering_time = 500;
    for (int i = 0; i < XPLAYER_PLAY_VIDEO_COUNT; ++i) {
        videos[i].chunk_count = 1;
        player.videos[i] = &videos[i];
    }

    char *payload = xpa_build_final_metrics_json(&player, 12000, 9000);
    assert(payload != NULL);
    assert_contains(payload, "\"schemaVersion\":2");
    assert_contains(payload, "\"calculation\":\"reference_xqc_log_qoe\"");
    assert_contains(payload,
                    "\"ttffPolicy\":\"video_0_zero_measure_videos_1_to_9\"");
    assert_contains(payload, "\"videoCount\":10");
    assert_contains(payload, "\"avgBitrateMbps\":2.500000000");
    assert_contains(payload, "\"avgVmaf\":82.000000000");
    assert_contains(payload, "\"switchPenalty\":0.200000000");
    assert_contains(payload, "\"qoeDetails\":[{\"video\":0");
    assert_contains(payload, "{\"video\":9,\"qoe\":1.250000000");
    assert_contains(payload, "\"wasteDetails\":[{\"video\":0");
    assert_contains(payload, "\"consumeBytes\":900");
    assert_contains(payload, "\"bitratesMbps\":[[],[],[],[],[],[],[],[],[],[]]");
    assert_contains(payload,
                    "\"videoConsumeTimeMs\":[2000.000,2000.000,2000.000,");
    free(payload);
}

int
main(void)
{
    final_metrics_contains_complete_reference_breakdown();
    full_snapshot_pending_until_callback();
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    telemetry_capture_t *capture =
        (telemetry_capture_t *)calloc(1, sizeof(*capture));
    assert(session != NULL && capture != NULL);
    capture->session = session;
    capture->snapshot_sequence_contiguous = 1;
    assert(pthread_mutex_init(&session->telemetry_lock, NULL) == 0);
    assert(pthread_mutex_init(&session->transfer_lock, NULL) == 0);
    atomic_init(&session->callbacks_enabled, 1);
    session->callbacks.struct_size = sizeof(session->callbacks);
    session->callbacks.opaque = capture;
    session->callbacks.on_event = capture_event;
    session->telemetry_active_video_index = -1;
    session->telemetry_active_chunk_index = -1;
    session->telemetry_active_representation_index = -1;

    /* SegmentStore bytes are renderer consumption only in interactive mode.
     * A seeded session owns a store too, but its consumer telemetry is the
     * authoritative consumed-byte source. */
    session->segment_store = (xplayer_segment_store_t *)(uintptr_t)1;
    session->config.playback_mode = XPLAYER_PLAYBACK_SEEDED_SIMULATION;
    assert(!xpa_uses_segment_store_consumption(session));
    session->config.playback_mode = XPLAYER_PLAYBACK_INTERACTIVE;
    assert(xpa_uses_segment_store_consumption(session));
    session->segment_store = NULL;

    assert(xpa_telemetry_configure_cache(session, 2, 3)
           == XPLAYER_BRIDGE_OK);
    xpa_emit_download_snapshot(session, 1);
    assert(capture->download_count == 1);
    assert_contains(capture->download, "\"schemaVersion\":1");
    assert_contains(capture->download, "\"snapshotSequence\":1");
    assert_contains(capture->download, "\"videoCount\":2");
    assert_contains(capture->download, "\"chunkCount\":3");
    assert_contains(capture->download, "\"qoeValid\":false");
    assert_contains(capture->download, "\"wasteRateValid\":false");
    assert_contains(capture->download, "\"allocationVersion\":0");
    assert_contains(capture->download,
                    "\"videoBandwidthAllocationRatios\":[]");
    assert_contains(capture->download, "\"pathBandwidths\":[]");
    assert(strstr(capture->download, "\"wasteValid\"") == NULL);
    assert_contains(capture->download, "\"chunkStates\":[0,0,0,0,0,0]");
    assert_contains(capture->download,
                    "\"chunkRepresentations\":[-1,-1,-1,-1,-1,-1]");

    /* Initial sends can publish before metadata.  The bridge still emits a
     * self-contained full image at the metadata boundary, so other consumers
     * need not depend on pre-metadata delivery or Android reducer retention. */
    xpa_emit_download_snapshot(session, 1);
    assert_not_contains(capture->download, "\"chunkStates\"");
    xpa_emit(session, XPLAYER_EVENT_METADATA_READY, 2, 3, 1.0, NULL);
    capture->reenter_download_once = 1;
    xpa_emit_full_download_snapshot(session);
    assert(capture->reentrant_full_saw_metadata_before);
    assert(capture->last_event_type == XPLAYER_EVENT_DOWNLOAD_SNAPSHOT);
    assert_contains(capture->download, "\"chunkStates\":[0,0,0,0,0,0]");
    assert_contains(capture->download,
                    "\"chunkRepresentations\":[-1,-1,-1,-1,-1,-1]");

    xqc_player_queue_telemetry_t queued = {
        .video_index = 1,
        .chunk_index = 2,
        .representation_index = 4,
    };
    xpa_telemetry_scheduler_state(session, 0, &queued, 1);
    assert_contains(capture->download, "\"queueSize\":1");
    assert_contains(capture->download, "\"chunkStates\":[0,0,0,0,0,1]");
    assert_contains(capture->download,
                    "\"chunkRepresentations\":[-1,-1,-1,-1,-1,4]");

    double allocation[VIDEO_SIZE] = {0};
    allocation[0] = 0.25;
    allocation[1] = 0.75;
    xpa_telemetry_bandwidth_allocation(
        session, 7, allocation, VIDEO_SIZE);
    xpa_emit_download_snapshot(session, 1);
    assert_contains(capture->download, "\"allocationVersion\":7");
    assert_contains(capture->download,
                    "\"videoBandwidthAllocationRatios\":[0.250000000,"
                    "0.750000000]");

    uint64_t path_ids[2] = {0, 1};
    uint64_t path_bandwidth_bps[2] = {2500000, 975000};
    xpa_telemetry_path_bandwidths(
        session, path_ids, path_bandwidth_bps, 2);
    xpa_emit_download_snapshot(session, 1);
    assert_contains(capture->download,
                    "\"pathBandwidths\":[{\"pathId\":0,"
                    "\"bandwidthBps\":2500000},{\"pathId\":1,"
                    "\"bandwidthBps\":975000}]");

    xpa_telemetry_chunk_state(session, 1, 2, 4,
                              XQC_PLAYER_CACHE_INFLIGHT);
    assert_contains(capture->download, "\"chunkStates\":[0,0,0,0,0,2]");
    assert_contains(capture->download, "\"activeVideoIndex\":1");
    assert_contains(capture->download, "\"activeChunkIndex\":2");

    pthread_mutex_lock(&session->telemetry_lock);
    session->telemetry_media_received_bytes = 1000;
    session->telemetry_transport_received_bytes = 1200;
    pthread_mutex_unlock(&session->telemetry_lock);
    xqc_player_playback_telemetry_t playback = {
        .video_index = 1,
        .chunk_index = 2,
        .representation_index = 4,
        .consumed_index = 1,
        .trans_index = 3,
        .buffering = 0,
        .visit_epoch = 7,
        .consumed_bytes = 250,
        .estimated_bandwidth_bps = 12345678,
        .played_time_sec = 1.5,
        .buffered_time_sec = 2.25,
        .rebuffering_time_sec = 0.125,
        .current_video_ttff_sec = 0.375,
        .total_ttff_sec = 0.625,
        .qoe = -0.75,
    };
    xpa_emit_playback_telemetry(session, &playback, 0, 1);
    assert(capture->playback_count == 1);
    assert_contains(capture->playback, "\"videoIndex\":1");
    assert_contains(capture->playback, "\"visitEpoch\":7");
    assert_contains(capture->playback, "\"chunkIndex\":2");
    assert_contains(capture->playback, "\"consumedIndex\":1");
    assert_contains(capture->playback, "\"transIndex\":3");
    assert_contains(capture->playback, "\"buffering\":false");
    assert_contains(capture->playback, "\"paused\":false");
    assert_contains(capture->playback,
                    "\"currentVideoTtffSec\":0.375000");
    assert_contains(capture->playback, "\"totalTtffSec\":0.625000");
    assert_contains(capture->download, "\"receivedBytes\":1000");
    assert_contains(capture->download, "\"transportReceivedBytes\":1200");
    assert_contains(capture->download,
                    "\"estimatedBandwidthBps\":12345678");
    assert_contains(capture->download, "\"consumedBytes\":250");
    assert_contains(capture->download, "\"qoe\":-0.750000000");
    assert_contains(capture->download, "\"qoeValid\":true");
    assert_contains(capture->download, "\"wasteRate\":0.750000000");
    assert_contains(capture->download, "\"wasteRateValid\":true");

    /* QoE validity is per sample, not sticky across a video/visit change. */
    xqc_player_playback_telemetry_t new_visit = playback;
    new_visit.video_index = 0;
    new_visit.visit_epoch = 8;
    new_visit.played_time_sec = 0.0;
    new_visit.qoe = 12.0;
    xpa_emit_playback_telemetry(session, &new_visit, 0, 1);
    assert_contains(capture->download, "\"qoeValid\":false");

    /* Non-finite producer values are normalized before either JSON or the
     * event's numeric value crosses JNI. */
    xqc_player_playback_telemetry_t nonfinite = playback;
    nonfinite.played_time_sec = NAN;
    nonfinite.buffered_time_sec = INFINITY;
    nonfinite.rebuffering_time_sec = -INFINITY;
    nonfinite.current_video_ttff_sec = NAN;
    nonfinite.total_ttff_sec = -INFINITY;
    nonfinite.qoe = NAN;
    xpa_emit_playback_telemetry(session, &nonfinite, 0, 1);
    assert_contains(capture->playback, "\"playedTimeSec\":0.000000");
    assert_contains(capture->playback, "\"bufferedTimeSec\":0.000000");
    assert_contains(capture->playback,
                    "\"rebufferingTimeSec\":0.000000");
    assert_contains(capture->playback,
                    "\"currentVideoTtffSec\":0.000000");
    assert_contains(capture->playback, "\"totalTtffSec\":0.000000");
    assert(capture->playback_value == 0.0);
    assert_contains(capture->download, "\"qoe\":0.000000000");
    assert_contains(capture->download, "\"qoeValid\":false");

    /* Producer-owned simulation samples must not be throttled a second time
     * in the provider: a transition delivered inside 100 ms is observable. */
    int playback_before_transition = capture->playback_count;
    playback.chunk_index = 1;
    playback.buffering = 1;
    xpa_telemetry_playback_progress(session, &playback);
    assert(capture->playback_count == playback_before_transition + 1);
    assert_contains(capture->playback, "\"chunkIndex\":1");
    assert_contains(capture->playback, "\"buffering\":true");

    int downloads_before_throttle = capture->download_count;
    xpa_emit_download_snapshot(session, 0);
    assert(capture->download_count == downloads_before_throttle);

    xpa_telemetry_chunk_state(session, 1, 2, 4,
                              XQC_PLAYER_CACHE_DONE);
    assert_contains(capture->download, "\"chunkStates\":[0,0,0,0,0,3]");
    xpa_telemetry_chunk_state(session, 1, 2, 4,
                              XQC_PLAYER_CACHE_CONSUMED);
    assert_contains(capture->download, "\"chunkStates\":[0,0,0,0,0,4]");
    xpa_telemetry_chunk_state(session, 0, 1, 2,
                              XQC_PLAYER_CACHE_FAILED);
    assert_contains(capture->download, "\"chunkStates\":[0,5,0,0,0,4]");

    xpa_transfer_t manifest = {
        .kind = XQC_PLAYER_TRANSFER_MANIFEST,
        .video_index = 0,
        .chunk_index = -1,
        .representation_index = -1,
        .visit_epoch = 1,
        .uri = "https://example.test/video.mpd",
    };
    xpa_transfer_t initialization = {
        .kind = XQC_PLAYER_TRANSFER_INITIALIZATION,
        .video_index = 0,
        .chunk_index = -1,
        .representation_index = 0,
        .visit_epoch = 1,
        .uri = "https://example.test/init.mp4",
    };
    xpa_transfer_complete(session, &manifest, 0, 0);
    xpa_transfer_complete(session, &initialization, 0, 0);
    assert(capture->segment_available_count == 0);

    xpa_telemetry_chunk_state(session, 1, 0, 2,
                              XQC_PLAYER_CACHE_INFLIGHT);
    xpa_transfer_t cancelled_media = {
        .kind = XQC_PLAYER_TRANSFER_MEDIA,
        .video_index = 1,
        .chunk_index = 0,
        .representation_index = 2,
        .visit_epoch = 1,
        .uri = "https://example.test/media.mp4",
    };
    xpa_transfer_complete(session, &cancelled_media,
                          XPLAYER_BRIDGE_CANCELLED, 1);
    assert_contains(capture->download,
                    "\"chunkRepresentations\":[-1,2,-1,-1,-1,4]");
    assert(capture->segment_available_count == 0);

    /* Completing the most recently active transfer falls back to another
     * in-flight cache entry instead of briefly reporting no active target. */
    xpa_telemetry_chunk_state(session, 0, 0, 1,
                              XQC_PLAYER_CACHE_INFLIGHT);
    xpa_telemetry_chunk_state(session, 0, 2, 3,
                              XQC_PLAYER_CACHE_INFLIGHT);
    xpa_telemetry_chunk_state(session, 0, 2, 3,
                              XQC_PLAYER_CACHE_DONE);
    assert_contains(capture->download, "\"activeVideoIndex\":0");
    assert_contains(capture->download, "\"activeChunkIndex\":0");
    assert_contains(capture->download,
                    "\"activeRepresentationIndex\":1");

    xpa_transfer_t completed_media = {
        .kind = XQC_PLAYER_TRANSFER_MEDIA,
        .video_index = 0,
        .chunk_index = 2,
        .representation_index = 3,
        .visit_epoch = 1,
        .uri = "https://example.test/media.mp4",
    };
    xpa_transfer_complete(session, &completed_media, 0, 0);
    assert(capture->segment_available_count == 1);

    xqc_player_queue_telemetry_t terminal_queue = {
        .video_index = 1,
        .chunk_index = 0,
        .representation_index = 2,
    };
    xpa_telemetry_scheduler_state(session, 2, &terminal_queue, 1);
    xpa_telemetry_chunk_state(session, 1, 1, 3,
                              XQC_PLAYER_CACHE_INFLIGHT);
    uint64_t sequence_before_finish;
    pthread_mutex_lock(&session->telemetry_lock);
    sequence_before_finish = session->telemetry_cache_sequence;
    pthread_mutex_unlock(&session->telemetry_lock);
    xpa_telemetry_finish_session(session);
    xpa_emit_download_snapshot(session, 1);
    assert_contains(capture->download, "\"inflight\":0");
    assert_contains(capture->download, "\"queueSize\":0");
    assert_contains(capture->download, "\"activeVideoIndex\":-1");
    assert_contains(capture->download, "\"activeChunkIndex\":-1");
    assert_contains(capture->download,
                    "\"activeRepresentationIndex\":-1");
    assert_contains(capture->download, "\"chunkStates\":[0,5,3,0,0,4]");
    pthread_mutex_lock(&session->telemetry_lock);
    assert(session->telemetry_cache_sequence == sequence_before_finish + 1);
    pthread_mutex_unlock(&session->telemetry_lock);
    assert(capture->snapshot_sequence_contiguous);
    assert(capture->last_snapshot_sequence
           == (uint64_t)capture->download_count);

    /* Kotlin decodes these JSON numbers as signed Long.  Wire values saturate
     * while the native uint64 counters and epochs remain unchanged. */
    const uint64_t large_snapshot_sequence = UINT64_MAX - 10;
    const uint64_t large_cache_sequence = UINT64_MAX - 3;
    const uint64_t large_received = UINT64_MAX;
    const uint64_t large_transport_received = UINT64_MAX - 1;
    const uint64_t large_consumed = UINT64_MAX - 2;
    pthread_mutex_lock(&session->telemetry_lock);
    session->telemetry_snapshot_sequence = large_snapshot_sequence;
    session->telemetry_cache_sequence = large_cache_sequence;
    session->telemetry_media_received_bytes = large_received;
    session->telemetry_transport_received_bytes = large_transport_received;
    pthread_mutex_unlock(&session->telemetry_lock);
    xqc_player_playback_telemetry_t overflow = playback;
    overflow.visit_epoch = UINT64_MAX;
    overflow.consumed_bytes = large_consumed;
    overflow.estimated_bandwidth_bps = UINT64_MAX;
    xpa_emit_playback_telemetry(session, &overflow, 0, 1);
    assert_contains(capture->playback,
                    "\"visitEpoch\":9223372036854775807");
    assert(capture->playback_arg1 == INT64_MAX);
    assert_contains(capture->download,
                    "\"snapshotSequence\":9223372036854775807");
    assert_contains(capture->download,
                    "\"cacheSequence\":9223372036854775807");
    assert_contains(capture->download,
                    "\"receivedBytes\":9223372036854775807");
    assert_contains(capture->download,
                    "\"transportReceivedBytes\":9223372036854775807");
    assert_contains(capture->download,
                    "\"estimatedBandwidthBps\":9223372036854775807");
    assert_contains(capture->download,
                    "\"consumedBytes\":9223372036854775807");
    assert(strstr(capture->download, "\"wasteValid\"") == NULL);
    pthread_mutex_lock(&session->telemetry_lock);
    assert(session->telemetry_snapshot_sequence
           == large_snapshot_sequence + 1);
    assert(session->telemetry_cache_sequence == large_cache_sequence);
    assert(session->telemetry_media_received_bytes == large_received);
    assert(session->telemetry_transport_received_bytes
           == large_transport_received);
    assert(session->telemetry_consumed_bytes == large_consumed);
    assert(session->telemetry_estimated_bandwidth_bps == UINT64_MAX);
    pthread_mutex_unlock(&session->telemetry_lock);

    free(session->telemetry_chunk_states);
    free(session->telemetry_chunk_representations);
    pthread_mutex_destroy(&session->transfer_lock);
    pthread_mutex_destroy(&session->telemetry_lock);
    free(capture);
    free(session);
    return 0;
}
