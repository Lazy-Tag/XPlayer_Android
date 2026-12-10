/*
 * Host-only focused test for the JNI registry/lifecycle seam.  It includes the
 * implementation translation unit so the test exercises the real lock and
 * active-call ordering.  The fake provider deliberately blocks
 * playback_event() until request_stop(); holding operation_mutex across that
 * call would make every round hit the timed assertion below.
 */
#include "../../native_xplayer_jni.c"

#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <time.h>

#define XPLAYER_LIFECYCLE_STRESS_ROUNDS 1000

typedef struct fake_core_s {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    int playback_entered;
    int stop_requested;
    int playback_returned;
    int destroyed;
    int request_stop_count;
    int join_count;
    int network_update_count;
    xplayer_network_type_t last_network_type;
    int last_network_available;
    uint64_t last_network_handle;
} fake_core_t;

typedef struct lifecycle_call_s {
    jlong handle;
    jint result;
} lifecycle_call_t;

static int
fake_create(const xplayer_bridge_config_t *config,
            const xplayer_bridge_callbacks_t *callbacks, void **out_session)
{
    (void)config;
    (void)callbacks;
    (void)out_session;
    return XPLAYER_BRIDGE_INVALID_STATE;
}

static int
fake_start(void *opaque)
{
    (void)opaque;
    return XPLAYER_BRIDGE_OK;
}

static int
fake_request_stop(void *opaque)
{
    fake_core_t *core = (fake_core_t *)opaque;

    pthread_mutex_lock(&core->mutex);
    core->request_stop_count++;
    core->stop_requested = 1;
    pthread_cond_broadcast(&core->changed);
    pthread_mutex_unlock(&core->mutex);
    return XPLAYER_BRIDGE_OK;
}

static int
fake_join(void *opaque)
{
    fake_core_t *core = (fake_core_t *)opaque;

    pthread_mutex_lock(&core->mutex);
    core->join_count++;
    pthread_mutex_unlock(&core->mutex);
    return XPLAYER_BRIDGE_OK;
}

static void
fake_destroy(void *opaque)
{
    fake_core_t *core = (fake_core_t *)opaque;

    pthread_mutex_lock(&core->mutex);
    /* JNI must drain the acquired playback call before destroying the core. */
    assert(core->playback_returned);
    core->destroyed = 1;
    pthread_cond_broadcast(&core->changed);
    pthread_mutex_unlock(&core->mutex);
}

static int
fake_update_network(void *opaque, xplayer_network_type_t network_type,
                    int available, uint64_t network_handle)
{
    fake_core_t *core = (fake_core_t *)opaque;

    pthread_mutex_lock(&core->mutex);
    core->network_update_count++;
    core->last_network_type = network_type;
    core->last_network_available = available;
    core->last_network_handle = network_handle;
    pthread_mutex_unlock(&core->mutex);
    return XPLAYER_BRIDGE_OK;
}

static int
fake_playback_event(void *opaque, const xplayer_playback_event_t *event)
{
    fake_core_t *core = (fake_core_t *)opaque;

    assert(event != NULL);
    pthread_mutex_lock(&core->mutex);
    core->playback_entered = 1;
    pthread_cond_broadcast(&core->changed);
    while (!core->stop_requested) {
        pthread_cond_wait(&core->changed, &core->mutex);
    }
    core->playback_returned = 1;
    pthread_cond_broadcast(&core->changed);
    pthread_mutex_unlock(&core->mutex);
    return XPLAYER_BRIDGE_OK;
}

static const xplayer_bridge_api_v1_t fake_api = {
    .abi_version = XPLAYER_BRIDGE_ABI_VERSION,
    .struct_size = sizeof(xplayer_bridge_api_v1_t),
    .create = fake_create,
    .start_async = fake_start,
    .request_stop = fake_request_stop,
    .join = fake_join,
    .destroy = fake_destroy,
    .update_network = fake_update_network,
    .playback_event = fake_playback_event,
};

const xplayer_bridge_api_v1_t *
xplayer_bridge_get_api_v1(void)
{
    return &fake_api;
}

static void
deadline_after_seconds(struct timespec *deadline, time_t seconds)
{
    assert(clock_gettime(CLOCK_REALTIME, deadline) == 0);
    deadline->tv_sec += seconds;
}

static void
wait_for_flag(fake_core_t *core, const int *flag)
{
    struct timespec deadline;
    int result = 0;

    deadline_after_seconds(&deadline, 5);
    pthread_mutex_lock(&core->mutex);
    while (!*flag && result == 0) {
        result = pthread_cond_timedwait(&core->changed, &core->mutex,
                                        &deadline);
    }
    assert(*flag);
    assert(result == 0 || result == ETIMEDOUT);
    pthread_mutex_unlock(&core->mutex);
}

static void *
call_playback(void *opaque)
{
    lifecycle_call_t *call = (lifecycle_call_t *)opaque;

    call->result =
        Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativePlaybackEvent(
            NULL, NULL, call->handle, XPLAYER_PLAYBACK_EVENT_POSITION, 1, 0,
            1, 0, 1.0);
    return NULL;
}

static void *
call_destroy(void *opaque)
{
    lifecycle_call_t *call = (lifecycle_call_t *)opaque;

    call->result =
        Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeDestroy(
            NULL, NULL, call->handle);
    return NULL;
}

static void
test_partial_config_cleanup(void)
{
    xplayer_jni_session_t session;

    memset(&session, 0, sizeof(session));
    /* A failed sources calloc leaves source_count known but sources NULL. */
    session.config.source_count = 15;
    xplayer_jni_free_config(&session);
    assert(session.config.source_count == 0);

    /* A failed per-source headers calloc leaves header_count non-zero. */
    session.sources = (xplayer_video_source_t *)calloc(
        1, sizeof(*session.sources));
    assert(session.sources != NULL);
    session.config.sources = session.sources;
    session.config.source_count = 1;
    session.sources[0].header_count = 2;
    session.sources[0].headers = NULL;
    xplayer_jni_free_config(&session);
    assert(session.sources == NULL);
    assert(session.config.source_count == 0);
}

int
main(void)
{
    test_partial_config_cleanup();
    for (int round = 0; round < XPLAYER_LIFECYCLE_STRESS_ROUNDS; ++round) {
        fake_core_t core;
        xplayer_jni_session_t *session;
        lifecycle_call_t playback = {0};
        lifecycle_call_t destroy = {0};
        pthread_t playback_thread;
        pthread_t destroy_thread;

        memset(&core, 0, sizeof(core));
        assert(pthread_mutex_init(&core.mutex, NULL) == 0);
        assert(pthread_cond_init(&core.changed, NULL) == 0);
        session = (xplayer_jni_session_t *)calloc(1, sizeof(*session));
        assert(session != NULL);
        atomic_init(&session->destroying, 0);
        assert(pthread_mutex_init(&session->operation_mutex, NULL) == 0);
        assert(pthread_mutex_init(&session->callback_mutex, NULL) == 0);
        session->state = XPLAYER_JNI_STARTED;
        session->api = &fake_api;
        session->core_session = &core;
        session->core_created = 1;
        session->store = xplayer_segment_store_create();
        assert(session->store != NULL);
        playback.handle = (jlong)xplayer_jni_register_session(session);
        assert(playback.handle > 0);
        destroy.handle = playback.handle;

        if (round == 0) {
            const uint64_t expected_handle =
                UINT64_C(0xfedcba9876543210);
            jlong signed_handle;

            _Static_assert(sizeof(signed_handle) == sizeof(expected_handle),
                           "jlong must preserve an Android NetworkHandle");
            memcpy(&signed_handle, &expected_handle, sizeof(signed_handle));
            assert(Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeUpdateNetwork(
                       NULL, NULL, playback.handle, XPLAYER_NETWORK_WIFI,
                       JNI_TRUE, signed_handle) == XPLAYER_BRIDGE_OK);
            pthread_mutex_lock(&core.mutex);
            assert(core.network_update_count == 1);
            assert(core.last_network_type == XPLAYER_NETWORK_WIFI);
            assert(core.last_network_available == 1);
            assert(core.last_network_handle == expected_handle);
            pthread_mutex_unlock(&core.mutex);
        }

        assert(pthread_create(&playback_thread, NULL, call_playback,
                              &playback) == 0);
        wait_for_flag(&core, &core.playback_entered);
        assert(pthread_create(&destroy_thread, NULL, call_destroy, &destroy)
               == 0);
        wait_for_flag(&core, &core.destroyed);
        assert(pthread_join(playback_thread, NULL) == 0);
        assert(pthread_join(destroy_thread, NULL) == 0);
        assert(playback.result == XPLAYER_BRIDGE_OK);
        assert(destroy.result == XPLAYER_BRIDGE_OK);
        assert(core.request_stop_count == 1);
        assert(core.join_count == 1);

        pthread_cond_destroy(&core.changed);
        pthread_mutex_destroy(&core.mutex);
    }
    return 0;
}
