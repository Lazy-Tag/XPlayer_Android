/*
 * This focused harness includes the provider translation unit so it exercises
 * the exact pending-task completion and loop-close implementation.  Link with
 * function/data section garbage collection; the networking portions are not
 * reachable from main and therefore need no live server or xquic runtime.
 */
#include "../xplayer_android_provider.c"
#include "xqc_mpd.h"
#include "xqc_mp4_frag.h"

#include <assert.h>
#include <errno.h>
#include <sched.h>
#include <stdlib.h>
#include <time.h>

/* The focused startup tests use fake player/downloader objects.  Provide the
 * otherwise unreachable core hooks so this host-only dead-strip harness stays
 * independent of the Android/xquic runtime. */
static _Atomic int g_player_stop_calls;
static _Atomic uintptr_t g_last_stopped_player;
static _Atomic int g_ended_test_active;
static _Atomic int g_ended_cancel_calls;
static _Atomic int g_ended_stop_calls;
static _Atomic int g_ended_snapshot_calls;
static _Atomic int g_ended_stop_result;

void
xqc_player_request_stop(xqc_player_ctx_t *player)
{
    atomic_fetch_add_explicit(&g_player_stop_calls, 1, memory_order_acq_rel);
    atomic_store_explicit(&g_last_stopped_player, (uintptr_t)player,
                          memory_order_release);
}

#define NETWORK_CALL_CAPACITY 16

typedef struct network_call_s {
    int network_type;
    int available;
    uint64_t handle;
} network_call_t;

static pthread_mutex_t g_network_call_lock = PTHREAD_MUTEX_INITIALIZER;
static network_call_t g_network_calls[NETWORK_CALL_CAPACITY];
static int g_network_call_count;

int
xqc_downloader_update_network(xqc_downloader_t *downloader, int network_type,
                              int available, uint64_t network_handle)
{
    assert(downloader != NULL);
    pthread_mutex_lock(&g_network_call_lock);
    assert(g_network_call_count < NETWORK_CALL_CAPACITY);
    g_network_calls[g_network_call_count++] = (network_call_t) {
        .network_type = network_type,
        .available = available,
        .handle = network_handle,
    };
    pthread_mutex_unlock(&g_network_call_lock);
    return 0;
}

int
xqc_downloader_cancel_video_now(xqc_downloader_t *downloader, int video_index)
{
    assert(atomic_load_explicit(&g_ended_test_active, memory_order_acquire));
    assert(downloader != NULL && video_index == 0);
    atomic_fetch_add_explicit(&g_ended_cancel_calls, 1,
                              memory_order_acq_rel);
    return 0;
}

int
xqc_downloader_cancel_video_before_chunk_now(xqc_downloader_t *downloader,
                                              int video_index,
                                              int before_chunk)
{
    (void)downloader;
    (void)video_index;
    (void)before_chunk;
    assert(!"ENDED smoke unexpectedly repositioned playback");
    return -1;
}

int
xqc_downloader_stop(xqc_downloader_t *downloader)
{
    assert(atomic_load_explicit(&g_ended_test_active, memory_order_acquire));
    assert(downloader != NULL);
    /* The renderer's forced final snapshot must precede transport shutdown. */
    assert(atomic_load_explicit(&g_ended_snapshot_calls,
                                memory_order_acquire) == 1);
    atomic_fetch_add_explicit(&g_ended_stop_calls, 1, memory_order_acq_rel);
    return atomic_load_explicit(&g_ended_stop_result, memory_order_acquire);
}

double
xqc_abr_max_bitrate_mbps(const double *bitrates_kbps, int rates_count,
                         double fallback_mbps)
{
    if (!bitrates_kbps || rates_count <= 0) return fallback_mbps;
    double maximum = bitrates_kbps[0] / 1000.0;
    for (int i = 1; i < rates_count; ++i) {
        double candidate = bitrates_kbps[i] / 1000.0;
        if (candidate > maximum) maximum = candidate;
    }
    return maximum > 0.0 ? maximum : fallback_mbps;
}

double
xqc_abr_switch_penalty_mbps(double bitrate_delta_mbps)
{
    return fabs(bitrate_delta_mbps);
}

double
xqc_abr_quality_for_rep(const double *bitrates_kbps, int rates_count,
                        int rep_index)
{
    (void)bitrates_kbps;
    return rates_count > 0 && rep_index >= 0 && rep_index < rates_count
        ? 90.0 + rep_index : 0.0;
}

/* The response-fragment test deliberately keeps its media body below the
 * MP4 parsing threshold.  The symbol is still referenced by xqc_video_update,
 * so provide a fail-fast host stub without pulling the parser graph into this
 * otherwise focused harness. */
xqc_chunk_info_t *
xqc_mp4_get_chunk_info(xqc_box_t *root, const uint8_t *chunk_buf,
                       size_t chunk_len, size_t *moov_size,
                       double *dur_time)
{
    (void)root;
    (void)chunk_buf;
    (void)chunk_len;
    (void)moov_size;
    (void)dur_time;
    assert(!"streaming smoke unexpectedly entered MP4 parsing");
    return NULL;
}

/* Only pointer identity is used by the body path to detect Amphi. */
int
xqc_preload_select_amphi(xqc_player_ctx_t *player)
{
    (void)player;
    assert(!"streaming smoke unexpectedly invoked Amphi preload");
    return -1;
}

xqc_mpd_adaptation_set_t *
xqc_mpd_video_adaptation_set(xqc_mpd_ctx_t *mpd)
{
    (void)mpd;
    return NULL;
}

xqc_mpd_adaptation_set_t *
xqc_mpd_audio_adaptation_set(xqc_mpd_ctx_t *mpd)
{
    (void)mpd;
    return NULL;
}

int
xqc_media_range_overlap_span(const xqc_video_range_t *video_ranges,
                             size_t video_index,
                             const xqc_video_range_t *audio_ranges,
                             size_t *out_first_audio,
                             size_t *out_last_audio)
{
    (void)video_ranges;
    (void)video_index;
    (void)audio_ranges;
    (void)out_first_audio;
    (void)out_last_audio;
    assert(!"focused provider harness unexpectedly scheduled companion audio");
    return -1;
}

#define UNEXPECTED_BODY_DEPENDENCY() \
    assert(!"streaming smoke reached an unrelated scheduler dependency")

int
xqc_abr_select(xqc_player_ctx_t *player)
{
    (void)player;
    UNEXPECTED_BODY_DEPENDENCY();
    return -1;
}

double
xqc_abr_update_weighted(xqc_player_ctx_t *player, double last_tp_mbps,
                        double sample_weight)
{
    (void)player;
    (void)last_tp_mbps;
    (void)sample_weight;
    UNEXPECTED_BODY_DEPENDENCY();
    return 0.0;
}

int
xqc_allocation_async_update(xqc_allocation_async_t *allocation,
                            size_t total_bw, uint64_t effective_delay_usec)
{
    (void)allocation;
    (void)total_bw;
    (void)effective_delay_usec;
    UNEXPECTED_BODY_DEPENDENCY();
    return -1;
}

uint64_t
xqc_allocation_async_avg_runtime_usec(xqc_allocation_async_t *allocation)
{
    (void)allocation;
    UNEXPECTED_BODY_DEPENDENCY();
    return 0;
}

void
xqc_allocation_async_wakeup(xqc_allocation_async_t *allocation)
{
    (void)allocation;
    UNEXPECTED_BODY_DEPENDENCY();
}

int
xqc_downloader_post(xqc_downloader_t *downloader,
                    xqc_downloader_task_pt task, void *user_ctx)
{
    (void)downloader;
    (void)task;
    (void)user_ctx;
    UNEXPECTED_BODY_DEPENDENCY();
    return -1;
}

int
xqc_downloader_send(xqc_downloader_t *downloader,
                    const xqc_downloader_request_t *request,
                    uint64_t *stream_id)
{
    (void)downloader;
    (void)request;
    (void)stream_id;
    UNEXPECTED_BODY_DEPENDENCY();
    return -1;
}

void
xqc_downloader_update_qoe(xqc_downloader_t *downloader,
                          xqc_conn_qoe_state_t qoe_state)
{
    (void)downloader;
    (void)qoe_state;
    UNEXPECTED_BODY_DEPENDENCY();
}

void
xqc_player_idle_begin(xqc_player_ctx_t *player)
{
    (void)player;
    UNEXPECTED_BODY_DEPENDENCY();
}

void
xqc_player_idle_end(xqc_player_ctx_t *player)
{
    (void)player;
    UNEXPECTED_BODY_DEPENDENCY();
}

int
xqc_request_queue_remove(xqc_request_queue_t *queue, size_t position,
                         xqc_request_state_t *out)
{
    (void)queue;
    (void)position;
    (void)out;
    UNEXPECTED_BODY_DEPENDENCY();
    return -1;
}

int
xqc_smdp_clamp_k(int k)
{
    (void)k;
    UNEXPECTED_BODY_DEPENDENCY();
    return 1;
}

int
xqc_video_select(xqc_player_ctx_t *player)
{
    (void)player;
    UNEXPECTED_BODY_DEPENDENCY();
    return -1;
}

static void
reset_network_calls(void)
{
    pthread_mutex_lock(&g_network_call_lock);
    memset(g_network_calls, 0, sizeof(g_network_calls));
    g_network_call_count = 0;
    pthread_mutex_unlock(&g_network_call_lock);
}

#define TASKS_PER_ROUND 8
#define STRESS_ROUNDS 1000

typedef struct finish_arg_s {
    xpa_playback_task_t *task;
    int yields;
} finish_arg_t;

typedef struct race_gate_s {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int ready;
    int released;
} race_gate_t;

static void
race_gate_init(race_gate_t *gate)
{
    assert(gate != NULL);
    memset(gate, 0, sizeof(*gate));
    assert(pthread_mutex_init(&gate->lock, NULL) == 0);
    assert(pthread_cond_init(&gate->changed, NULL) == 0);
}

static void
race_gate_wait(race_gate_t *gate)
{
    pthread_mutex_lock(&gate->lock);
    gate->ready++;
    pthread_cond_broadcast(&gate->changed);
    while (!gate->released) {
        pthread_cond_wait(&gate->changed, &gate->lock);
    }
    pthread_mutex_unlock(&gate->lock);
}

static void
race_gate_release_when_ready(race_gate_t *gate, int expected)
{
    pthread_mutex_lock(&gate->lock);
    while (gate->ready < expected) {
        pthread_cond_wait(&gate->changed, &gate->lock);
    }
    gate->released = 1;
    pthread_cond_broadcast(&gate->changed);
    pthread_mutex_unlock(&gate->lock);
}

static void
race_gate_destroy(race_gate_t *gate)
{
    pthread_cond_destroy(&gate->changed);
    pthread_mutex_destroy(&gate->lock);
}

static void *
finish_task(void *opaque)
{
    finish_arg_t *arg = (finish_arg_t *)opaque;
    for (int i = 0; i < arg->yields; ++i) sched_yield();
    xpa_finish_playback_task(arg->task, XPLAYER_BRIDGE_OK);
    return NULL;
}

static void *
close_loop(void *opaque)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)opaque;
    sched_yield();
    xpa_close_playback_loop(session, XPLAYER_BRIDGE_CLOSED);
    return NULL;
}

static void
deadline_after_seconds(struct timespec *deadline, time_t seconds)
{
    assert(clock_gettime(CLOCK_REALTIME, deadline) == 0);
    deadline->tv_sec += seconds;
}

static void
accepted_post_then_stop(void)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xpa_playback_task_t *task =
        (xpa_playback_task_t *)calloc(1, sizeof(*task));
    assert(session != NULL && task != NULL);
    assert(pthread_mutex_init(&session->lock, NULL) == 0);
    atomic_init(&session->stop_requested, 0);
    session->playback_loop_ready = 1;
    task->session = session;
    task->result = XPLAYER_BRIDGE_INVALID_STATE;
    assert(pthread_mutex_init(&task->lock, NULL) == 0);
    assert(pthread_cond_init(&task->done_cond, NULL) == 0);

    /* Equivalent to an event whose downloader post succeeded but whose owner
     * callback has not run yet. request_stop is followed by the worker's
     * dispatch-return close, which must wake the synchronous caller. */
    session->pending_playback_tasks = task;
    assert(xpa_request_stop(session) == XPLAYER_BRIDGE_OK);
    xpa_close_playback_loop(session, XPLAYER_BRIDGE_CLOSED);
    struct timespec deadline;
    deadline_after_seconds(&deadline, 5);
    pthread_mutex_lock(&task->lock);
    while (!task->done) {
        assert(pthread_cond_timedwait(&task->done_cond, &task->lock,
                                      &deadline) == 0);
    }
    assert(task->result == XPLAYER_BRIDGE_CLOSED);
    pthread_mutex_unlock(&task->lock);
    assert(session->pending_playback_tasks == NULL);

    pthread_cond_destroy(&task->done_cond);
    pthread_mutex_destroy(&task->lock);
    pthread_mutex_destroy(&session->lock);
    free(task);
    free(session);
}

typedef struct publish_race_arg_s {
    race_gate_t *gate;
    xplayer_android_session_t *session;
    xqc_player_ctx_t *player;
    xpa_network_snapshot_t snapshot;
    int result;
} publish_race_arg_t;

static void *
publish_after_stop_barrier(void *opaque)
{
    publish_race_arg_t *arg = (publish_race_arg_t *)opaque;
    race_gate_wait(arg->gate);
    arg->result = xpa_publish_player_and_snapshot(
        arg->session, arg->player, &arg->snapshot);
    return NULL;
}

static void
stop_between_create_and_publish(void)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    assert(session != NULL && player != NULL);
    assert(pthread_mutex_init(&session->lock, NULL) == 0);
    atomic_init(&session->stop_requested, 0);
    atomic_store_explicit(&g_player_stop_calls, 0, memory_order_release);
    atomic_store_explicit(&g_last_stopped_player, 0, memory_order_release);

    race_gate_t gate;
    race_gate_init(&gate);
    publish_race_arg_t arg = {
        .gate = &gate,
        .session = session,
        .player = player,
        .result = XPLAYER_BRIDGE_INVALID_STATE,
    };
    pthread_t publisher;
    assert(pthread_create(&publisher, NULL, publish_after_stop_barrier, &arg)
           == 0);

    /* The worker has completed create but is deliberately held immediately
     * before publication.  Stop sees no player, exactly matching the former
     * lost-stop window. */
    pthread_mutex_lock(&gate.lock);
    while (gate.ready < 1) pthread_cond_wait(&gate.changed, &gate.lock);
    pthread_mutex_unlock(&gate.lock);
    assert(session->player == NULL);
    assert(xpa_request_stop(session) == XPLAYER_BRIDGE_OK);
    assert(atomic_load_explicit(&g_player_stop_calls, memory_order_acquire) == 0);
    race_gate_release_when_ready(&gate, 1);
    assert(pthread_join(publisher, NULL) == 0);

    assert(arg.result == XPLAYER_BRIDGE_CANCELLED);
    assert(session->player == player);
    assert(atomic_load_explicit(&g_player_stop_calls, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&g_last_stopped_player, memory_order_acquire)
           == (uintptr_t)player);

    race_gate_destroy(&gate);
    pthread_mutex_destroy(&session->lock);
    free(player);
    free(session);
}

typedef struct network_race_arg_s {
    race_gate_t *gate;
    xplayer_android_session_t *session;
    xqc_player_ctx_t *player;
    const xpa_network_snapshot_t *snapshot;
    int update;
    uint64_t handle;
    int result;
} network_race_arg_t;

static void *
run_network_race(void *opaque)
{
    network_race_arg_t *arg = (network_race_arg_t *)opaque;
    race_gate_wait(arg->gate);
    if (arg->update) {
        arg->result = xpa_update_network(
            arg->session, XPLAYER_NETWORK_WIFI, 1, arg->handle);
    } else {
        xpa_apply_initial_network_snapshot(
            arg->session, arg->player, arg->snapshot);
        arg->result = XPLAYER_BRIDGE_OK;
    }
    return NULL;
}

static void
network_snapshot_generation_ordering(void)
{
    static const uint64_t old_wifi = UINT64_C(0x1111222233334444);
    static const uint64_t new_wifi = UINT64_C(0xaaaabbbbccccdddd);
    static const uint64_t cellular = UINT64_C(0x5555666677778888);
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    assert(session != NULL && player != NULL);
    assert(pthread_mutex_init(&session->lock, NULL) == 0);
    atomic_init(&session->stop_requested, 0);
    player->downloader = (xqc_downloader_t *)(uintptr_t)0x1234;
    session->network_available[XPLAYER_NETWORK_WIFI] = 1;
    session->network_handles[XPLAYER_NETWORK_WIFI] = old_wifi;
    session->network_available[XPLAYER_NETWORK_CELLULAR] = 1;
    session->network_handles[XPLAYER_NETWORK_CELLULAR] = cellular;

    xpa_network_snapshot_t snapshot;
    memset(&snapshot, 0, sizeof(snapshot));
    assert(xpa_publish_player_and_snapshot(session, player, &snapshot)
           == XPLAYER_BRIDGE_OK);
    assert(snapshot.handles[XPLAYER_NETWORK_WIFI] == old_wifi);

    /* A newer update queued before initial-snapshot application invalidates
     * only its own slot.  Wi-Fi old must never be queued after Wi-Fi new, while
     * the untouched cellular slot is still applied. */
    reset_network_calls();
    assert(xpa_update_network(session, XPLAYER_NETWORK_WIFI, 1, new_wifi)
           == XPLAYER_BRIDGE_OK);
    xpa_apply_initial_network_snapshot(session, player, &snapshot);
    pthread_mutex_lock(&g_network_call_lock);
    assert(g_network_call_count == 2);
    assert(g_network_calls[0].network_type == XPLAYER_NETWORK_WIFI);
    assert(g_network_calls[0].handle == new_wifi);
    assert(g_network_calls[1].network_type == XPLAYER_NETWORK_CELLULAR);
    assert(g_network_calls[1].handle == cellular);
    pthread_mutex_unlock(&g_network_call_lock);

    /* Race the old initial snapshot against a fresh Wi-Fi update.  Both paths
     * serialize through session->lock; whichever wins, the last queued value
     * for the slot must be the new generation.  This also gives TSan a real
     * concurrent read/write exercise for the provider state. */
    pthread_mutex_lock(&session->lock);
    session->network_available[XPLAYER_NETWORK_WIFI] = 1;
    session->network_handles[XPLAYER_NETWORK_WIFI] = old_wifi;
    session->network_generations[XPLAYER_NETWORK_WIFI]++;
    snapshot.available[XPLAYER_NETWORK_WIFI] = 1;
    snapshot.handles[XPLAYER_NETWORK_WIFI] = old_wifi;
    snapshot.generations[XPLAYER_NETWORK_WIFI] =
        session->network_generations[XPLAYER_NETWORK_WIFI];
    snapshot.available[XPLAYER_NETWORK_CELLULAR] = 0;
    pthread_mutex_unlock(&session->lock);

    reset_network_calls();
    race_gate_t gate;
    race_gate_init(&gate);
    network_race_arg_t apply_arg = {
        .gate = &gate,
        .session = session,
        .player = player,
        .snapshot = &snapshot,
        .update = 0,
        .result = XPLAYER_BRIDGE_INVALID_STATE,
    };
    network_race_arg_t update_arg = {
        .gate = &gate,
        .session = session,
        .player = player,
        .snapshot = &snapshot,
        .update = 1,
        .handle = new_wifi,
        .result = XPLAYER_BRIDGE_INVALID_STATE,
    };
    pthread_t applier;
    pthread_t updater;
    assert(pthread_create(&applier, NULL, run_network_race, &apply_arg) == 0);
    assert(pthread_create(&updater, NULL, run_network_race, &update_arg) == 0);
    race_gate_release_when_ready(&gate, 2);
    assert(pthread_join(applier, NULL) == 0);
    assert(pthread_join(updater, NULL) == 0);
    assert(apply_arg.result == XPLAYER_BRIDGE_OK);
    assert(update_arg.result == XPLAYER_BRIDGE_OK);
    pthread_mutex_lock(&g_network_call_lock);
    assert(g_network_call_count >= 1 && g_network_call_count <= 2);
    assert(g_network_calls[g_network_call_count - 1].network_type
           == XPLAYER_NETWORK_WIFI);
    assert(g_network_calls[g_network_call_count - 1].handle == new_wifi);
    pthread_mutex_unlock(&g_network_call_lock);

    race_gate_destroy(&gate);
    pthread_mutex_destroy(&session->lock);
    free(player);
    free(session);
}

static void
partial_cancel_back_state(void)
{
    xqc_video_ctx_t *video =
        (xqc_video_ctx_t *)calloc(1, sizeof(*video));
    assert(video != NULL);
    video->chunk_count = 3;
    video->consumed_index = -1;
    video->chunks =
        (xqc_chunk_t **)calloc((size_t)video->chunk_count,
                               sizeof(*video->chunks));
    assert(video->chunks != NULL);
    for (int i = 0; i < 2; ++i) {
        video->chunks[i] = (xqc_chunk_t *)calloc(1, sizeof(xqc_chunk_t));
        assert(video->chunks[i] != NULL);
    }
    atomic_init(&video->chunks[0]->state, XQC_CHUNK_DOWNLOADED);
    atomic_init(&video->chunks[1]->state, XQC_CHUNK_INFLIGHT);
    video->chunks[1]->recv_size = 17; /* partial body when swiped away */
    video->trans_index = 2;

    xpa_discard_cancelled_chunks(video, -1);
    assert(video->chunks[0] != NULL); /* completed cache is reusable */
    assert(video->chunks[1] == NULL); /* cancelled partial is retryable */
    assert(video->trans_index == 1);
    assert(xqc_video_next_pending_chunk_index(video) == 1);

    /* Forward seek to chunk 2, then backward seek to chunk 1. The interactive
     * provider assigns consumed_index to target-1 (it is not monotonic), so a
     * missing earlier body becomes requestable again while chunk 0 stays
     * reusable from cache. */
    video->consumed_index = 1;
    assert(xqc_video_next_pending_chunk_index(video) == 2);
    video->consumed_index = 0;
    assert(xqc_video_next_pending_chunk_index(video) == 1);

    /* Back navigation can now allocate a fresh request for the same chunk. */
    video->chunks[1] = (xqc_chunk_t *)calloc(1, sizeof(xqc_chunk_t));
    assert(video->chunks[1] != NULL);
    atomic_init(&video->chunks[1]->state, XQC_CHUNK_INFLIGHT);
    assert(xqc_video_get_chunk_state(video, 1) == XQC_CHUNK_INFLIGHT);
    xqc_video_chunks_free(video);
    free(video);
}

static void
seeded_source_clone_mapping(void)
{
    static const char mpd_url[] = "https://video.test/feed/manifest.mpd";
    static const char base_url[] = "https://video.test/media/";
    static const char mpd_url_9[] = "https://video.test/feed-9/manifest.mpd";
    static const char base_url_9[] = "https://video.test/media-9/";
    static const xqc_player_http_header_t custom_headers[] = {
        { "x-tenant-id", "tenant-a" },
        { "x-client-id", "client-a" },
    };
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    xqc_mpd_ctx_t *mpd = (xqc_mpd_ctx_t *)calloc(1, sizeof(*mpd));
    assert(player != NULL && mpd != NULL);
    player->source_count = 1;
    player->mpd = mpd;
    player->source_urls[0] = mpd_url;
    player->source_base_urls[0] = base_url;
    player->source_headers[0] = custom_headers;
    player->source_header_counts[0] =
        sizeof(custom_headers) / sizeof(custom_headers[0]);

    /* A seeded session downloads one real source and clones it to videos
     * 1..14; every metadata/network accessor must resolve the clone to slot 0. */
    assert(xqc_player_mpd_for_video(player, 1) == mpd);
    assert(xqc_player_mpd_buffer(player, 1) == &player->init_buffer);
    assert(strcmp(xqc_player_source_url(player, 1), mpd_url) == 0);
    assert(strcmp(xqc_player_source_base_url(player, 1), base_url) == 0);

    xqc_downloader_header_t builtin = { "range", "bytes=10-19" };
    xqc_downloader_header_t *headers = NULL;
    size_t header_count = 0;
    assert(xqc_player_build_request_headers(player, 1, &builtin, 1,
                                             &headers, &header_count) == 0);
    assert(header_count == 3);
    assert(strcmp(headers[0].name, "range") == 0);
    assert(strcmp(headers[1].name, "x-tenant-id") == 0);
    assert(strcmp(headers[1].value, "tenant-a") == 0);
    assert(strcmp(headers[2].name, "x-client-id") == 0);
    assert(strcmp(headers[2].value, "client-a") == 0);
    free(headers);

    /* The visual seeded playlist supplies ten real sources. Core metadata
     * access must preserve source 9 for the last played logical video while
     * retaining the reference source-0 fallback only for the unused 10..14
     * model tail. */
    xqc_mpd_ctx_t *mpd_9 = (xqc_mpd_ctx_t *)calloc(1, sizeof(*mpd_9));
    assert(mpd_9 != NULL);
    player->source_count = XPLAYER_PLAY_VIDEO_COUNT;
    player->source_mpds[9] = mpd_9;
    player->source_urls[9] = mpd_url_9;
    player->source_base_urls[9] = base_url_9;
    assert(xqc_player_mpd_for_video(player, 9) == mpd_9);
    assert(strcmp(xqc_player_source_url(player, 9), mpd_url_9) == 0);
    assert(strcmp(xqc_player_source_base_url(player, 9), base_url_9) == 0);
    assert(xqc_player_mpd_for_video(player, 10) == mpd);
    assert(strcmp(xqc_player_source_url(player, 10), mpd_url) == 0);

    free(mpd_9);
    free(mpd);
    free(player);
}

static xpa_transfer_t *
seeded_alias_transfer(xqc_player_transfer_kind_t kind, int video_index,
                      uint64_t visit_epoch, const char *uri,
                      int64_t range_start, const uint8_t *body,
                      size_t body_size, int terminal, int error_code,
                      int cancelled)
{
    xpa_transfer_t *transfer =
        (xpa_transfer_t *)calloc(1, sizeof(*transfer));
    assert(transfer != NULL);
    transfer->kind = kind;
    transfer->video_index = video_index;
    transfer->chunk_index = kind == XQC_PLAYER_TRANSFER_MEDIA ? 3 : -1;
    transfer->representation_index =
        kind == XQC_PLAYER_TRANSFER_MANIFEST ? -1 : 2;
    transfer->visit_epoch = visit_epoch;
    transfer->uri = xpa_strdup(uri);
    transfer->range_start = range_start;
    transfer->range_length = body_size == 0 ? -1 : (int64_t)body_size;
    transfer->terminal = terminal;
    transfer->error_code = error_code;
    transfer->cancelled = cancelled;
    assert(transfer->uri != NULL);
    if (body_size > 0) {
        transfer->data = (uint8_t *)malloc(body_size);
        assert(transfer->data != NULL);
        memcpy(transfer->data, body, body_size);
        transfer->size = body_size;
        transfer->capacity = body_size;
    }
    return transfer;
}

static void
seeded_alias_prepend(xplayer_android_session_t *session,
                     xpa_transfer_t *transfer)
{
    transfer->next = session->transfers;
    session->transfers = transfer;
}

static int
seeded_alias_generation_count(const xpa_transfer_t *transfer)
{
    int count = 0;
    for (const xpa_generation_t *generation = transfer->generations;
         generation; generation = generation->next) count++;
    return count;
}

static void
seeded_alias_assert_body(xplayer_segment_store_t *store, int video_index,
                         const char *uri, int64_t range_start,
                         const uint8_t *expected, size_t expected_size)
{
    xplayer_segment_reader_t *reader = NULL;
    int64_t resolved_length = -1;
    assert(xplayer_segment_store_open(
               store, video_index, 1, uri, range_start,
               (int64_t)expected_size, &reader, &resolved_length)
           == XPLAYER_BRIDGE_OK);
    assert(reader != NULL);
    assert(resolved_length == (int64_t)expected_size);
    uint8_t actual[64];
    assert(expected_size <= sizeof(actual));
    assert(xplayer_segment_reader_read(reader, actual, sizeof(actual))
           == (int64_t)expected_size);
    assert(memcmp(actual, expected, expected_size) == 0);
    assert(xplayer_segment_reader_read(reader, actual, sizeof(actual))
           == XPLAYER_BRIDGE_EOF);
    xplayer_segment_reader_close(reader);
}

static void
seeded_metadata_aliases_successful_shared_bodies_only(void)
{
    static const char manifest_uri[] =
        "https://seeded.test/feed/manifest.mpd";
    static const char init_uri[] = "https://seeded.test/feed/video-2.mp4";
    static const uint8_t manifest_body[] = { '<', 'M', 'P', 'D', '/', '>' };
    static const uint8_t init_body[] = { 0x00, 0x00, 0x00, 0x18, 'f', 't' };
    static const uint8_t ignored_body[] = { 0x71, 0x72, 0x73 };

    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    assert(session != NULL);
    assert(pthread_mutex_init(&session->transfer_lock, NULL) == 0);
    session->config.playback_mode = XPLAYER_PLAYBACK_SEEDED_SIMULATION;
    session->config.source_count = 1;
    session->segment_store = xplayer_segment_store_create();
    assert(session->segment_store != NULL);

    xpa_transfer_t *manifest = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_MANIFEST, 0, 1, manifest_uri, 0,
        manifest_body, sizeof(manifest_body), 1, 0, 0);
    xpa_transfer_t *initialization = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_INITIALIZATION, 0, 1, init_uri, 100,
        init_body, sizeof(init_body), 1, 0, 0);
    xpa_transfer_t *media = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_MEDIA, 0, 1,
        "https://seeded.test/feed/media.mp4", 200, ignored_body,
        sizeof(ignored_body), 1, 0, 0);
    xpa_transfer_t *failed = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_INITIALIZATION, 0, 1,
        "https://seeded.test/feed/failed.mp4", 300, ignored_body,
        sizeof(ignored_body), 1, -1, 0);
    xpa_transfer_t *cancelled = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_MANIFEST, 0, 1,
        "https://seeded.test/feed/cancelled.mpd", 0, ignored_body,
        sizeof(ignored_body), 1, 0, 1);
    xpa_transfer_t *pending = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_INITIALIZATION, 0, 1,
        "https://seeded.test/feed/pending.mp4", 400, ignored_body,
        sizeof(ignored_body), 0, 0, 0);
    xpa_transfer_t *wrong_epoch = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_INITIALIZATION, 0, 2,
        "https://seeded.test/feed/epoch-2.mp4", 500, ignored_body,
        sizeof(ignored_body), 1, 0, 0);
    xpa_transfer_t *wrong_source = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_INITIALIZATION, 1, 1,
        "https://seeded.test/feed/source-1.mp4", 600, ignored_body,
        sizeof(ignored_body), 1, 0, 0);
    seeded_alias_prepend(session, wrong_source);
    seeded_alias_prepend(session, wrong_epoch);
    seeded_alias_prepend(session, pending);
    seeded_alias_prepend(session, cancelled);
    seeded_alias_prepend(session, failed);
    seeded_alias_prepend(session, media);
    seeded_alias_prepend(session, initialization);
    seeded_alias_prepend(session, manifest);

    assert(xpa_publish_seeded_metadata_aliases(session) == XPLAYER_BRIDGE_OK);
    for (int video_index = 0; video_index < XPLAYER_PLAY_VIDEO_COUNT;
         ++video_index) {
        assert(xpa_generation_exists(manifest, video_index, 1));
        assert(xpa_generation_exists(initialization, video_index, 1));
        seeded_alias_assert_body(session->segment_store, video_index,
                                 manifest_uri, 0, manifest_body,
                                 sizeof(manifest_body));
        seeded_alias_assert_body(session->segment_store, video_index, init_uri,
                                 100, init_body, sizeof(init_body));
    }
    assert(!xpa_generation_exists(manifest, XPLAYER_PLAY_VIDEO_COUNT, 1));
    assert(!xpa_generation_exists(initialization, XPLAYER_PLAY_VIDEO_COUNT, 1));
    assert(media->generations == NULL);
    assert(failed->generations == NULL);
    assert(cancelled->generations == NULL);
    assert(pending->generations == NULL);
    assert(wrong_epoch->generations == NULL);
    assert(wrong_source->generations == NULL);

    /* Publication is idempotent: a second pass cannot duplicate generations. */
    assert(xpa_publish_seeded_metadata_aliases(session) == XPLAYER_BRIDGE_OK);
    assert(seeded_alias_generation_count(manifest)
           == XPLAYER_PLAY_VIDEO_COUNT);
    assert(seeded_alias_generation_count(initialization)
           == XPLAYER_PLAY_VIDEO_COUNT);

    /* Interactive and multi-source sessions retain their existing behavior. */
    xpa_transfer_t *interactive_only = seeded_alias_transfer(
        XQC_PLAYER_TRANSFER_MANIFEST, 0, 1,
        "https://seeded.test/feed/interactive.mpd", 0, ignored_body,
        sizeof(ignored_body), 1, 0, 0);
    seeded_alias_prepend(session, interactive_only);
    session->config.playback_mode = XPLAYER_PLAYBACK_INTERACTIVE;
    assert(xpa_publish_seeded_metadata_aliases(session) == XPLAYER_BRIDGE_OK);
    assert(interactive_only->generations == NULL);
    session->config.playback_mode = XPLAYER_PLAYBACK_SEEDED_SIMULATION;
    session->config.source_count = 2;
    assert(xpa_publish_seeded_metadata_aliases(session) == XPLAYER_BRIDGE_OK);
    assert(interactive_only->generations == NULL);

    xpa_close_all_transfers(session);
    xpa_free_transfers(session);
    xplayer_segment_store_release(session->segment_store);
    pthread_mutex_destroy(&session->transfer_lock);
    free(session);
}

static void
per_visit_buffering_state(void)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    xqc_video_ctx_t *old_video =
        (xqc_video_ctx_t *)calloc(1, sizeof(*old_video));
    assert(session != NULL && player != NULL && old_video != NULL);
    session->buffering = 1;
    session->buffering_active_start_us = 1000000;
    session->first_frame_seen = 0;
    session->current_video_index = 0;
    xpa_record_first_frame(session, player, old_video, 2500000);
    xpa_finish_buffering(session, player, old_video, 3000000);
    assert(player->rebuffering_time == 2000);
    assert(player->ttff_time == 0);
    assert(old_video->stats.rebuffering_time == 2000);
    assert(old_video->stats.ttff_time == 0);

    session->buffering = 1;
    session->buffering_active_start_us = 4000000;
    session->first_frame_seen = 0;
    session->current_video_index = 1;
    xpa_record_first_frame(session, player, old_video, 5250000);
    xpa_finish_buffering(session, player, old_video, 5500000);
    assert(player->rebuffering_time == 3500);
    assert(player->ttff_time == 1250);
    assert(old_video->stats.rebuffering_time == 3500);
    assert(old_video->stats.ttff_time == 1250);

    session->first_frame_seen = 1;
    session->buffering = 1;
    session->buffering_active_start_us = 7;
    session->buffering_accumulated_us = 9;
    xpa_reset_visit_renderer_state(session);
    assert(!session->first_frame_seen);
    assert(!session->buffering);
    assert(session->buffering_active_start_us == 0);
    assert(session->buffering_accumulated_us == 0);
    free(old_video);
    free(player);
    free(session);
}

typedef struct ended_event_probe_s {
    int playback_snapshots;
    char last_playback_payload[768];
} ended_event_probe_t;

static void
ended_event_callback(void *opaque, const xplayer_event_t *event)
{
    ended_event_probe_t *probe = (ended_event_probe_t *)opaque;
    assert(probe != NULL && event != NULL);
    if (event->type != XPLAYER_EVENT_PLAYBACK_SNAPSHOT) return;
    probe->playback_snapshots++;
    assert(event->payload_size < sizeof(probe->last_playback_payload));
    memcpy(probe->last_playback_payload, event->payload,
           event->payload_size);
    probe->last_playback_payload[event->payload_size] = '\0';
    atomic_fetch_add_explicit(&g_ended_snapshot_calls, 1,
                              memory_order_acq_rel);
}

static void
interactive_ended_settles_and_completes_once(void)
{
    const int64_t previous_position_us = INT64_C(29750000);
    const int64_t final_position_us = INT64_C(30080000);
    const double terminal_delta = 0.33;
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    xqc_video_ctx_t *video =
        (xqc_video_ctx_t *)calloc(1, sizeof(*video));
    xqc_abr_ctx_t *abr = (xqc_abr_ctx_t *)calloc(1, sizeof(*abr));
    ended_event_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    assert(session && player && video && abr);
    assert(pthread_mutex_init(&session->lock, NULL) == 0);
    assert(pthread_mutex_init(&session->transfer_lock, NULL) == 0);
    assert(pthread_mutex_init(&session->telemetry_lock, NULL) == 0);
    atomic_init(&session->stop_requested, 0);
    atomic_init(&session->callbacks_enabled, 1);
    atomic_init(&session->transfers_closed, 0);
    session->config.playback_mode = XPLAYER_PLAYBACK_INTERACTIVE;
    session->config.source_count = 1;
    session->callbacks.opaque = &probe;
    session->callbacks.on_event = ended_event_callback;
    session->worker_started = 1;
    session->worker_tid = pthread_self();
    session->playback_loop_ready = 1;
    session->player = player;
    session->current_video_index = 0;
    session->current_visit_epoch = 1;
    session->media_positions_us[0] = previous_position_us;
    session->last_monotonic_time_us = UINT64_C(1000000);

    player->downloader = (xqc_downloader_t *)(uintptr_t)0x1234;
    player->videos[0] = video;
    player->abr = abr;
    player->duration = 2.0;
    player->played_time = 29.75;
    player->config.download_video_count = 1;
    player->config.enable_smdp_allocation = 1;
    atomic_init(&player->curr_index, 0);
    atomic_init(&player->playback_completed, 0);
    atomic_init(&player->visit_epochs[0], 1);
    atomic_init(&player->video_cancelled_for_bw[0], 0);
    atomic_init(&player->last_allocation_update_key, UINT64_MAX);
    atomic_init(&player->last_allocation_buffer_msec, UINT64_MAX);
    atomic_init(&player->alloc_async.started, 0);

    video->player = player;
    video->chunk_count = 16;
    video->bitrates = (int *)calloc((size_t)video->chunk_count,
                                    sizeof(*video->bitrates));
    assert(video->bitrates != NULL);
    video->last_rep_index = 0;
    video->played_ts = 29.75;
    video->played_time = 29.75;
    video->video_ts = 30.08;
    video->stats.played_time = 29.75;
    video->stats.bitrate_sum = 119.0;
    video->stats.vmaf_sum = 2700.0;
    video->stats.user_ops_has_last_rep = 1;
    video->stats.user_ops_last_rep = 0;
    video->rep_count = 1;
    video->rep_bitrates_kbps[0] = 4000.0;
    atomic_init(&video->consumed_index, 14);
    atomic_init(&video->trans_index, 16);
    atomic_init(&video->state, XQC_VIDEO_TRANSMITTING);
    abr->bitrate_nums = 1;
    abr->bitrates[0] = 4000.0;
    xqc_abr_bw_estimator_init(&abr->bw_estimator);

    xplayer_playback_event_t ended = {
        .struct_size = sizeof(ended),
        .type = XPLAYER_PLAYBACK_EVENT_ENDED,
        .visit_epoch = 1,
        .video_index = 0,
        .monotonic_time_us = INT64_C(1330000),
        .media_position_us = final_position_us,
        .playback_speed = 1.0,
    };

    atomic_store_explicit(&g_ended_test_active, 1, memory_order_release);
    atomic_store_explicit(&g_ended_cancel_calls, 0, memory_order_release);
    atomic_store_explicit(&g_ended_stop_calls, 0, memory_order_release);
    atomic_store_explicit(&g_ended_snapshot_calls, 0, memory_order_release);
    atomic_store_explicit(&g_ended_stop_result, 0, memory_order_release);

    /* A Seeded session cannot turn a renderer ENDED callback into completion. */
    session->config.playback_mode = XPLAYER_PLAYBACK_SEEDED_SIMULATION;
    assert(xpa_playback_event(session, &ended) == XPLAYER_BRIDGE_INVALID_STATE);
    assert(!atomic_load_explicit(&player->playback_completed,
                                 memory_order_acquire));
    session->config.playback_mode = XPLAYER_PLAYBACK_INTERACTIVE;

    /* An explicit stop wins over a late renderer callback. */
    atomic_store_explicit(&session->stop_requested, 1, memory_order_release);
    assert(xpa_playback_event(session, &ended) == XPLAYER_BRIDGE_CLOSED);
    assert(atomic_load_explicit(&g_ended_cancel_calls,
                                memory_order_acquire) == 0);
    assert(atomic_load_explicit(&g_ended_stop_calls,
                                memory_order_acquire) == 0);
    atomic_store_explicit(&session->stop_requested, 0, memory_order_release);

    assert(xpa_playback_event(session, &ended) == XPLAYER_BRIDGE_OK);
    assert(fabs(player->played_time - (29.75 + terminal_delta)) < 1e-9);
    assert(fabs(video->stats.played_time - (29.75 + terminal_delta)) < 1e-9);
    assert(fabs(video->stats.bitrate_sum - (119.0 + 4.0 * terminal_delta))
           < 1e-9);
    assert(fabs(video->wall_ts - terminal_delta) < 1e-9);
    assert(session->media_positions_us[0] == final_position_us);
    assert(fabs(video->played_ts - 30.08) < 1e-9);
    assert(atomic_load_explicit(&player->playback_completed,
                                memory_order_acquire));
    assert(atomic_load_explicit(&video->state, memory_order_acquire)
           == XQC_VIDEO_FINISH);
    assert(atomic_load_explicit(&g_ended_cancel_calls,
                                memory_order_acquire) == 1);
    assert(atomic_load_explicit(&g_ended_stop_calls,
                                memory_order_acquire) == 1);
    assert(probe.playback_snapshots == 1);
    assert(strstr(probe.last_playback_payload,
                  "\"playedTimeSec\":30.080000") != NULL);
    assert(xpa_playback_loop_outcome(session, player, 0)
           == XPLAYER_BRIDGE_OK);

    /* Idempotence survives the owner loop closing after the accepted stop. */
    session->playback_loop_ready = 0;
    assert(xpa_playback_event(session, &ended) == XPLAYER_BRIDGE_OK);
    assert(atomic_load_explicit(&g_ended_cancel_calls,
                                memory_order_acquire) == 1);
    assert(atomic_load_explicit(&g_ended_stop_calls,
                                memory_order_acquire) == 1);
    assert(probe.playback_snapshots == 1);
    assert(fabs(player->played_time - 30.08) < 1e-9);

    /* Explicit stop and downloader error always override natural completion. */
    atomic_store_explicit(&session->stop_requested, 1, memory_order_release);
    assert(xpa_playback_loop_outcome(session, player, 0)
           == XPLAYER_BRIDGE_CANCELLED);
    atomic_store_explicit(&session->stop_requested, 0, memory_order_release);
    assert(xpa_playback_loop_outcome(session, player, -7)
           == XPLAYER_BRIDGE_IO_ERROR);
    atomic_store_explicit(&player->playback_completed, 0,
                          memory_order_release);
    assert(xpa_playback_loop_outcome(session, player, 0)
           == XPLAYER_BRIDGE_IO_ERROR);

    /* A stop enqueue failure is reported and cannot mark playback completed. */
    session->playback_loop_ready = 1;
    probe.playback_snapshots = 0;
    probe.last_playback_payload[0] = '\0';
    atomic_store_explicit(&g_ended_cancel_calls, 0, memory_order_release);
    atomic_store_explicit(&g_ended_stop_calls, 0, memory_order_release);
    atomic_store_explicit(&g_ended_snapshot_calls, 0, memory_order_release);
    atomic_store_explicit(&g_ended_stop_result, -1, memory_order_release);
    assert(xpa_playback_event(session, &ended) == XPLAYER_BRIDGE_IO_ERROR);
    assert(!atomic_load_explicit(&player->playback_completed,
                                 memory_order_acquire));
    assert(atomic_load_explicit(&g_ended_cancel_calls,
                                memory_order_acquire) == 1);
    assert(atomic_load_explicit(&g_ended_stop_calls,
                                memory_order_acquire) == 1);
    assert(probe.playback_snapshots == 1);

    atomic_store_explicit(&g_ended_test_active, 0, memory_order_release);
    free(video->bitrates);
    free(video);
    free(abr);
    free(player);
    pthread_mutex_destroy(&session->telemetry_lock);
    pthread_mutex_destroy(&session->transfer_lock);
    pthread_mutex_destroy(&session->lock);
    free(session);
}

typedef struct streaming_read_s {
    xplayer_segment_reader_t *reader;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    uint8_t bytes[32];
    size_t capacity;
    int entered;
    int done;
    int64_t result;
} streaming_read_t;

static void *
streaming_read_once(void *opaque)
{
    streaming_read_t *read = (streaming_read_t *)opaque;
    pthread_mutex_lock(&read->lock);
    read->entered = 1;
    pthread_cond_broadcast(&read->changed);
    pthread_mutex_unlock(&read->lock);

    int64_t result = xplayer_segment_reader_read(
        read->reader, read->bytes, read->capacity);

    pthread_mutex_lock(&read->lock);
    read->result = result;
    read->done = 1;
    pthread_cond_broadcast(&read->changed);
    pthread_mutex_unlock(&read->lock);
    return NULL;
}

static void
streaming_read_start(streaming_read_t *read,
                     xplayer_segment_reader_t *reader, size_t capacity,
                     pthread_t *thread)
{
    memset(read, 0, sizeof(*read));
    read->reader = reader;
    read->capacity = capacity;
    assert(capacity <= sizeof(read->bytes));
    assert(pthread_mutex_init(&read->lock, NULL) == 0);
    assert(pthread_cond_init(&read->changed, NULL) == 0);
    assert(pthread_create(thread, NULL, streaming_read_once, read) == 0);

    pthread_mutex_lock(&read->lock);
    while (!read->entered) {
        pthread_cond_wait(&read->changed, &read->lock);
    }
    /* Before begin/append there is neither a matching descriptor nor a body.
     * A read must remain blocked rather than synthesizing EOF. */
    struct timespec short_deadline;
    assert(clock_gettime(CLOCK_REALTIME, &short_deadline) == 0);
    short_deadline.tv_nsec += 20000000;
    if (short_deadline.tv_nsec >= 1000000000) {
        short_deadline.tv_sec++;
        short_deadline.tv_nsec -= 1000000000;
    }
    while (!read->done) {
        int rc = pthread_cond_timedwait(&read->changed, &read->lock,
                                        &short_deadline);
        if (rc == ETIMEDOUT) break;
        assert(rc == 0);
    }
    assert(!read->done);
    pthread_mutex_unlock(&read->lock);
}

static void
streaming_read_finish(streaming_read_t *read, pthread_t thread,
                      const uint8_t *expected, size_t expected_size)
{
    struct timespec deadline;
    deadline_after_seconds(&deadline, 5);
    pthread_mutex_lock(&read->lock);
    while (!read->done) {
        assert(pthread_cond_timedwait(&read->changed, &read->lock,
                                      &deadline) == 0);
    }
    assert(read->result == (int64_t)expected_size);
    assert(memcmp(read->bytes, expected, expected_size) == 0);
    pthread_mutex_unlock(&read->lock);
    assert(pthread_join(thread, NULL) == 0);
    pthread_cond_destroy(&read->changed);
    pthread_mutex_destroy(&read->lock);
}

static void
response_body_streams_before_fin(void)
{
    static const char uri[] = "https://stream.test/video/0/chunk-0.m4s";
    static const uint8_t first_body[] = { 0x10, 0x11, 0x12, 0x13 };
    static const uint8_t second_body[] = { 0x20, 0x21, 0x22 };
    const uint64_t visit_epoch = UINT64_C(7);

    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    xqc_video_ctx_t *video =
        (xqc_video_ctx_t *)calloc(1, sizeof(*video));
    xqc_abr_ctx_t *abr = (xqc_abr_ctx_t *)calloc(1, sizeof(*abr));
    assert(session && player && video && abr);
    assert(pthread_mutex_init(&session->transfer_lock, NULL) == 0);
    assert(pthread_mutex_init(&session->telemetry_lock, NULL) == 0);
    atomic_init(&session->transfers_closed, 0);
    atomic_init(&session->callbacks_enabled, 0);
    session->segment_store = xplayer_segment_store_create();
    assert(session->segment_store != NULL);

    xqc_chunk_t *chunk = (xqc_chunk_t *)calloc(1, sizeof(*chunk));
    video->chunks = (xqc_chunk_t **)calloc(1, sizeof(*video->chunks));
    assert(chunk && video->chunks);
    video->chunks[0] = chunk;
    video->chunk_count = 1;
    video->consumed_index = -1;
    video->trans_index = 1;
    video->player = player;
    atomic_init(&video->state, XQC_VIDEO_TRANSMITTING);
    atomic_init(&chunk->state, XQC_CHUNK_INFLIGHT);
    atomic_init(&chunk->first_frame_ready, 0);
    atomic_init(&chunk->pipeline_triggered, 0);
    chunk->request_size = 1024;
    assert(xqc_player_buffer_init(&chunk->data, 1024) == 0);

    player->videos[0] = video;
    player->abr = abr;
    atomic_init(&player->curr_index, 0);
    atomic_init(&player->first_chunk_completed, 0);
    atomic_init(&player->visit_epochs[0], visit_epoch);
    xqc_abr_bw_estimator_init(&abr->bw_estimator);
    xqc_player_transfer_observer_t observer = {
        .opaque = session,
        .begin = xpa_transfer_begin,
        .append = xpa_transfer_append,
        .complete = xpa_transfer_complete,
        .chunk_state = xpa_telemetry_chunk_state,
        .scheduler_state = xpa_telemetry_scheduler_state,
    };
    xqc_player_set_transfer_observer(player, &observer);

    xplayer_segment_reader_t *reader = NULL;
    int64_t resolved_length = 0;
    assert(xplayer_segment_store_open(
               session->segment_store, 0, visit_epoch, uri, 0, -1,
               &reader, &resolved_length) == XPLAYER_BRIDGE_OK);
    assert(reader != NULL && resolved_length == -1);

    xqc_downloader_request_t request;
    memset(&request, 0, sizeof(request));
    request.method = "GET";
    request.url = uri;
    request.request_type = VIDEO_CHUNK;
    request.video_index = 0;
    request.chunk_index = 0;
    request.rep_index = 0;

    uint8_t fin = 0;
    streaming_read_t first_read;
    pthread_t first_thread;
    streaming_read_start(&first_read, reader, sizeof(first_body),
                         &first_thread);
    xqc_player_on_response_body(NULL, &request, first_body,
                                sizeof(first_body), player, &fin);
    streaming_read_finish(&first_read, first_thread, first_body,
                          sizeof(first_body));
    assert(fin == 0);
    assert(request.recv_fin == 0);
    assert(request.user_tag != NULL);
    xpa_transfer_t *transfer = (xpa_transfer_t *)request.user_tag;
    assert(!transfer->terminal);
    assert(transfer->size == sizeof(first_body));
    assert(chunk->recv_size == sizeof(first_body));
    assert(atomic_load_explicit(&chunk->data.head, memory_order_acquire)
           == sizeof(first_body));
    assert(memcmp(chunk->data.data, first_body, sizeof(first_body)) == 0);

    /* The same reader blocks at the current frontier.  A second independent
     * response-body callback must broadcast and release it immediately, still
     * before request completion/FIN. */
    streaming_read_t second_read;
    pthread_t second_thread;
    streaming_read_start(&second_read, reader, sizeof(second_body),
                         &second_thread);
    xqc_player_on_response_body(NULL, &request, second_body,
                                sizeof(second_body), player, &fin);
    streaming_read_finish(&second_read, second_thread, second_body,
                          sizeof(second_body));
    assert(fin == 0);
    assert(request.recv_fin == 0);
    assert(!transfer->terminal);
    assert(transfer->size == sizeof(first_body) + sizeof(second_body));
    assert(chunk->recv_size == sizeof(first_body) + sizeof(second_body));
    assert(atomic_load_explicit(&chunk->data.head, memory_order_acquire)
           == sizeof(first_body) + sizeof(second_body));
    assert(memcmp(chunk->data.data, first_body, sizeof(first_body)) == 0);
    assert(memcmp(chunk->data.data + sizeof(first_body), second_body,
                  sizeof(second_body)) == 0);

    /* Completion is intentionally after both successful reads. */
    xpa_transfer_complete(session, request.user_tag, 0, 0);
    assert(transfer->terminal && transfer->error_code == 0);
    xplayer_segment_reader_close(reader);
    xpa_close_all_transfers(session);
    xpa_free_transfers(session);
    xplayer_segment_store_release(session->segment_store);
    xqc_video_chunks_free(video);
    free(video);
    free(abr);
    free(player);
    pthread_mutex_destroy(&session->telemetry_lock);
    pthread_mutex_destroy(&session->transfer_lock);
    free(session);
}

static void
audio_response_is_store_only(void)
{
    static const char uri[] = "https://stream.test/audio/a0_128k.mp4";
    static const uint8_t body[] = { 0xa1, 0xa2, 0xa3, 0xa4, 0xa5 };
    const uint64_t visit_epoch = UINT64_C(9);

    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    xqc_player_ctx_t *player =
        (xqc_player_ctx_t *)calloc(1, sizeof(*player));
    xqc_video_ctx_t *video =
        (xqc_video_ctx_t *)calloc(1, sizeof(*video));
    xqc_abr_ctx_t *abr = (xqc_abr_ctx_t *)calloc(1, sizeof(*abr));
    assert(session && player && video && abr);
    assert(pthread_mutex_init(&session->transfer_lock, NULL) == 0);
    assert(pthread_mutex_init(&session->telemetry_lock, NULL) == 0);
    atomic_init(&session->transfers_closed, 0);
    atomic_init(&session->callbacks_enabled, 0);
    session->segment_store = xplayer_segment_store_create();
    assert(session->segment_store != NULL);

    player->videos[0] = video;
    player->abr = abr;
    player->recv_size = 123;
    player->inflight_chunks = 7;
    video->stats.recv_size = 456;
    atomic_init(&player->curr_index, 0);
    atomic_init(&player->visit_epochs[0], visit_epoch);
    xqc_abr_bw_estimator_init(&abr->bw_estimator);
    abr->bw_estimator.sample_recv_size = 789;
    xqc_player_transfer_observer_t observer = {
        .opaque = session,
        .begin = xpa_transfer_begin,
        .append = xpa_transfer_append,
        .complete = xpa_transfer_complete,
        .chunk_state = xpa_telemetry_chunk_state,
        .scheduler_state = xpa_telemetry_scheduler_state,
    };
    xqc_player_set_transfer_observer(player, &observer);

    xplayer_segment_reader_t *reader = NULL;
    int64_t resolved_length = 0;
    assert(xplayer_segment_store_open(
               session->segment_store, 0, visit_epoch, uri, 100, -1,
               &reader, &resolved_length) == XPLAYER_BRIDGE_OK);
    assert(reader != NULL && resolved_length == -1);

    char range[] = "bytes=100-104";
    xqc_downloader_header_t header = { "range", range };
    xqc_downloader_request_t request;
    memset(&request, 0, sizeof(request));
    request.method = "GET";
    request.url = uri;
    request.headers = &header;
    request.headers_count = 1;
    request.request_type = AUDIO_CHUNK;
    request.video_index = 0;
    request.chunk_index = 0;
    request.rep_index = 0;

    uint8_t fin = 0;
    streaming_read_t read;
    pthread_t thread;
    streaming_read_start(&read, reader, sizeof(body), &thread);
    xqc_player_on_response_body(NULL, &request, body, sizeof(body), player,
                                &fin);
    streaming_read_finish(&read, thread, body, sizeof(body));
    assert(fin == 0 && request.user_tag != NULL);

    /* Media3 can consume the bytes, but video selection and Reference QoE
     * must remain byte-for-byte blind to this companion transfer. */
    assert(player->recv_size == 123);
    assert(player->inflight_chunks == 7);
    assert(video->stats.recv_size == 456);
    assert(xqc_abr_bw_sample_recv_size(&abr->bw_estimator) == 789);
    assert(session->telemetry_media_received_bytes == 0);
    assert(session->telemetry_transport_received_bytes == sizeof(body));

    xpa_transfer_complete(session, request.user_tag, 0, 0);
    assert(player->inflight_chunks == 7);
    assert(xqc_abr_bw_sample_recv_size(&abr->bw_estimator) == 789);

    xplayer_segment_reader_close(reader);
    xpa_close_all_transfers(session);
    xpa_free_transfers(session);
    xplayer_segment_store_release(session->segment_store);
    free(video);
    free(abr);
    free(player);
    pthread_mutex_destroy(&session->telemetry_lock);
    pthread_mutex_destroy(&session->transfer_lock);
    free(session);
}

static void
qoe_test_runtime_defaults_match_runner(void)
{
    xqc_player_client_args_t *args =
        (xqc_player_client_args_t *)calloc(1, sizeof(*args));
    assert(args != NULL);
    args->video_cfg.smdp_k = 1;
    args->video_cfg.amphi_min_play_prob = 0.0;
    args->net_cfg.cc = CC_TYPE_BBR;
    args->quic_cfg.mp_ack_k = 0.0;

    xpa_apply_qoe_test_runtime_defaults(args);

    assert(args->video_cfg.smdp_k == 3);
    assert(fabs(args->video_cfg.amphi_min_play_prob - 0.25) < 1e-12);
    assert(args->net_cfg.cc == CC_TYPE_CUBIC);
    assert(fabs(args->quic_cfg.mp_ack_k - 0.7) < 1e-12);
    free(args);
}

static void
download_window_matches_qoe_test_runner(void)
{
    xplayer_android_session_t *session =
        (xplayer_android_session_t *)calloc(1, sizeof(*session));
    assert(session != NULL);
    session->config.playback_mode = XPLAYER_PLAYBACK_SEEDED_SIMULATION;

    session->args.video_cfg.smdp_k = 3;
    assert(xpa_configured_download_video_count(session) == 12);
    session->args.video_cfg.smdp_k = 1;
    assert(xpa_configured_download_video_count(session)
           == XPLAYER_PLAY_VIDEO_COUNT);
    session->args.video_cfg.smdp_k = VIDEO_SIZE + 1;
    assert(xpa_configured_download_video_count(session) == VIDEO_SIZE);

    session->config.playback_mode = XPLAYER_PLAYBACK_INTERACTIVE;
    session->config.source_count = 7;
    assert(xpa_configured_download_video_count(session) == 7);
    free(session);
}

static void
variable_media_ladders_preserve_six_action_policy(void)
{
    xqc_player_ctx_t player;
    xqc_abr_ctx_t abr;
    xqc_video_ctx_t five_rep_video;
    xqc_video_ctx_t six_rep_video;
    xqc_video_ctx_t one_rep_video;
    memset(&player, 0, sizeof(player));
    memset(&abr, 0, sizeof(abr));
    memset(&five_rep_video, 0, sizeof(five_rep_video));
    memset(&six_rep_video, 0, sizeof(six_rep_video));
    memset(&one_rep_video, 0, sizeof(one_rep_video));
    atomic_init(&player.curr_index, 0);
    player.abr = &abr;
    xqc_abr_init_action_ladder(&abr);
    assert(abr.bitrate_nums == 6);
    assert(abr.bitrates[0] == 300.0 && abr.bitrates[5] == 4300.0);

    five_rep_video.rep_count = 5;
    const double five_rates[] = {500.0, 850.0, 1300.0, 2400.0, 4200.0};
    memcpy(five_rep_video.rep_bitrates_kbps, five_rates,
           sizeof(five_rates));
    player.videos[0] = &five_rep_video;
    const int five_expected[] = {0, 1, 2, 2, 3, 4};
    for (int action = 0; action < 6; ++action) {
        int local = xqc_abr_action_to_video_rep(&player, 0, action);
        assert(local == five_expected[action]);
        assert(xqc_abr_video_action_bitrate_kbps(&player, 0, action)
               == five_rates[local]);
    }
    assert(xqc_abr_video_rep_to_action(&player, 0, 0) == 0);
    assert(xqc_abr_video_rep_to_action(&player, 0, 2) == 3);
    assert(xqc_abr_video_rep_to_action(&player, 0, 4) == 5);

    six_rep_video.rep_count = 6;
    const double six_rates[] = {
        700.0, 1200.0, 3000.0, 5500.0, 9000.0, 14000.0,
    };
    memcpy(six_rep_video.rep_bitrates_kbps, six_rates,
           sizeof(six_rates));
    player.videos[1] = &six_rep_video;
    for (int action = 0; action < 6; ++action) {
        assert(xqc_abr_action_to_video_rep(&player, 1, action) == action);
        assert(xqc_abr_video_rep_to_action(&player, 1, action) == action);
    }

    one_rep_video.rep_count = 1;
    one_rep_video.rep_bitrates_kbps[0] = 600.0;
    player.videos[2] = &one_rep_video;
    for (int action = 0; action < 6; ++action) {
        assert(xqc_abr_action_to_video_rep(&player, 2, action) == 0);
    }
    assert(fabs(xqc_abr_player_max_media_bitrate_mbps(&player, 1.0)
                - 14.0) < 1e-12);
}

int
main(void)
{
    qoe_test_runtime_defaults_match_runner();
    download_window_matches_qoe_test_runner();
    variable_media_ladders_preserve_six_action_policy();
    audio_response_is_store_only();
    accepted_post_then_stop();
    stop_between_create_and_publish();
    network_snapshot_generation_ordering();
    partial_cancel_back_state();
    seeded_source_clone_mapping();
    seeded_metadata_aliases_successful_shared_bodies_only();
    per_visit_buffering_state();
    interactive_ended_settles_and_completes_once();
    response_body_streams_before_fin();
    for (int round = 0; round < STRESS_ROUNDS; ++round) {
        xplayer_android_session_t *session =
            (xplayer_android_session_t *)calloc(1, sizeof(*session));
        xpa_playback_task_t *tasks =
            (xpa_playback_task_t *)calloc(TASKS_PER_ROUND, sizeof(*tasks));
        assert(session != NULL && tasks != NULL);
        assert(pthread_mutex_init(&session->lock, NULL) == 0);
        session->playback_loop_ready = 1;

        pthread_t finishers[TASKS_PER_ROUND];
        finish_arg_t args[TASKS_PER_ROUND];
        for (int i = 0; i < TASKS_PER_ROUND; ++i) {
            tasks[i].session = session;
            tasks[i].result = XPLAYER_BRIDGE_INVALID_STATE;
            assert(pthread_mutex_init(&tasks[i].lock, NULL) == 0);
            assert(pthread_cond_init(&tasks[i].done_cond, NULL) == 0);
            tasks[i].next = session->pending_playback_tasks;
            session->pending_playback_tasks = &tasks[i];
            args[i].task = &tasks[i];
            args[i].yields = (round + i) % 4;
        }
        for (int i = 0; i < TASKS_PER_ROUND; ++i) {
            assert(pthread_create(&finishers[i], NULL, finish_task,
                                  &args[i]) == 0);
        }

        pthread_t closer;
        assert(pthread_create(&closer, NULL, close_loop, session) == 0);

        for (int i = 0; i < TASKS_PER_ROUND; ++i) {
            struct timespec deadline;
            deadline_after_seconds(&deadline, 5);
            pthread_mutex_lock(&tasks[i].lock);
            while (!tasks[i].done) {
                assert(pthread_cond_timedwait(&tasks[i].done_cond,
                                              &tasks[i].lock, &deadline) == 0);
            }
            assert(tasks[i].result == XPLAYER_BRIDGE_OK
                   || tasks[i].result == XPLAYER_BRIDGE_CLOSED);
            pthread_mutex_unlock(&tasks[i].lock);
        }

        assert(pthread_join(closer, NULL) == 0);
        for (int i = 0; i < TASKS_PER_ROUND; ++i) {
            assert(pthread_join(finishers[i], NULL) == 0);
            pthread_cond_destroy(&tasks[i].done_cond);
            pthread_mutex_destroy(&tasks[i].lock);
        }
        assert(session->pending_playback_tasks == NULL);
        assert(session->playback_loop_ready == 0);
        pthread_mutex_destroy(&session->lock);
        free(tasks);
        free(session);
    }
    return 0;
}
