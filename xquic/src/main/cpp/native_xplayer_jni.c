#include <jni.h>

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "xplayer_bridge/xplayer_bridge_api.h"
#define XPLAYER_BRIDGE_LOG_TAG "XPlayerJNI"
#include "xplayer_bridge/xplayer_bridge_log.h"
#include "xplayer_bridge/xplayer_segment_store.h"

#if defined(__GNUC__)
extern const xplayer_bridge_api_v1_t *xplayer_bridge_get_api_v1(void)
    __attribute__((weak));
#endif

#define XPLAYER_CALLBACK_METHOD "onNativeEvent"
#define XPLAYER_CALLBACK_SIGNATURE "(IJJD[B)V"
#define XPLAYER_MAX_SOURCES 15
#define XPLAYER_MAX_HEADERS 4096
#define XPLAYER_MAX_JNI_READ (16 * 1024 * 1024)

typedef enum xplayer_jni_state_e {
    XPLAYER_JNI_CREATED = 0,
    XPLAYER_JNI_STARTED = 1,
    XPLAYER_JNI_STOPPED = 2,
} xplayer_jni_state_t;

typedef struct xplayer_jni_session_s {
    struct xplayer_jni_session_s *next;
    uint64_t handle;
    size_t active_calls;
    _Atomic int destroying;

    pthread_mutex_t operation_mutex;
    pthread_mutex_t callback_mutex;
    xplayer_jni_state_t state;
    int callbacks_enabled;

    JavaVM *java_vm;
    jobject callback;
    jmethodID callback_method;

    xplayer_bridge_config_t config;
    xplayer_video_source_t *sources;
    const xplayer_bridge_api_v1_t *api;
    void *core_session;
    int core_created;
    int provider_result;
    xplayer_segment_store_t *store;
} xplayer_jni_session_t;

typedef struct xplayer_jni_reader_s {
    struct xplayer_jni_reader_s *next;
    uint64_t handle;
    uint64_t owner_session_handle;
    size_t active_calls;
    int closing;
    _Atomic int terminal_log_emitted;
    xplayer_segment_reader_t *reader;
} xplayer_jni_reader_t;

static pthread_mutex_t g_session_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_session_changed = PTHREAD_COND_INITIALIZER;
static xplayer_jni_session_t *g_sessions;
static uint64_t g_next_session_handle = 1;

static pthread_mutex_t g_reader_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_reader_changed = PTHREAD_COND_INITIALIZER;
static xplayer_jni_reader_t *g_readers;
static uint64_t g_next_reader_handle = 1;

static void xplayer_jni_cancel_owner_readers(uint64_t owner_session_handle);

static void
xplayer_jni_log_reader_terminal(xplayer_jni_reader_t *entry, int result)
{
    if (entry == NULL
        || atomic_exchange_explicit(&entry->terminal_log_emitted, 1,
                                    memory_order_acq_rel)) {
        return;
    }
    if (result == XPLAYER_BRIDGE_EOF) {
        XPLAYER_BRIDGE_LOGD(
            "store read session=%" PRIu64 " reader=%" PRIu64
            " result=%s(%d)",
            entry->owner_session_handle, entry->handle,
            xplayer_bridge_result_label(result), result);
    } else if (result == XPLAYER_BRIDGE_CANCELLED) {
        XPLAYER_BRIDGE_LOGI(
            "store read session=%" PRIu64 " reader=%" PRIu64
            " result=%s(%d)",
            entry->owner_session_handle, entry->handle,
            xplayer_bridge_result_label(result), result);
    } else {
        XPLAYER_BRIDGE_LOGE(
            "store read session=%" PRIu64 " reader=%" PRIu64
            " result=%s(%d)",
            entry->owner_session_handle, entry->handle,
            xplayer_bridge_result_label(result), result);
    }
}

static int
xplayer_jni_exception_clear(JNIEnv *env)
{
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return 1;
    }
    return 0;
}

static int
xplayer_jni_copy_string(JNIEnv *env, jstring value, char **out_value)
{
    const char *characters;
    size_t length;
    char *copy;

    if (out_value == NULL) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    *out_value = NULL;
    if (value == NULL) {
        return XPLAYER_BRIDGE_OK;
    }
    characters = (*env)->GetStringUTFChars(env, value, NULL);
    if (characters == NULL) {
        (void)xplayer_jni_exception_clear(env);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    length = strlen(characters);
    copy = (char *)malloc(length + 1);
    if (copy != NULL) {
        memcpy(copy, characters, length + 1);
    }
    (*env)->ReleaseStringUTFChars(env, value, characters);
    if (copy == NULL) {
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    *out_value = copy;
    return XPLAYER_BRIDGE_OK;
}

static int
xplayer_jni_copy_array_string(JNIEnv *env, jobjectArray values, jsize index,
                              char **out_value)
{
    jstring value;
    int result;

    value = (jstring)(*env)->GetObjectArrayElement(env, values, index);
    if (xplayer_jni_exception_clear(env)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    result = xplayer_jni_copy_string(env, value, out_value);
    if (value != NULL) {
        (*env)->DeleteLocalRef(env, value);
    }
    return result;
}

static void
xplayer_jni_free_config(xplayer_jni_session_t *session)
{
    size_t source_index;

    if (session == NULL) {
        return;
    }
    if (session->sources != NULL) {
        for (source_index = 0; source_index < session->config.source_count;
             source_index++) {
            xplayer_video_source_t *source = &session->sources[source_index];
            size_t header_index;
            xplayer_http_header_t *headers =
                (xplayer_http_header_t *)(uintptr_t)source->headers;

            free((void *)(uintptr_t)source->mpd_url);
            free((void *)(uintptr_t)source->base_url);
            if (headers != NULL) {
                for (header_index = 0; header_index < source->header_count;
                     header_index++) {
                    free((void *)(uintptr_t)headers[header_index].name);
                    free((void *)(uintptr_t)headers[header_index].value);
                }
            }
            free(headers);
        }
    }
    free(session->sources);
    session->sources = NULL;
    session->config.sources = NULL;
    session->config.source_count = 0;
    free((void *)(uintptr_t)session->config.switch_model_dir);
    free((void *)(uintptr_t)session->config.cache_dir);
    free((void *)(uintptr_t)session->config.trace_path);
    free((void *)(uintptr_t)session->config.gamora_socket_path);
    free((void *)(uintptr_t)session->config.gamora_model_path);
    session->config.switch_model_dir = NULL;
    session->config.cache_dir = NULL;
    session->config.trace_path = NULL;
    session->config.gamora_socket_path = NULL;
    session->config.gamora_model_path = NULL;
}

static int
xplayer_jni_build_config(JNIEnv *env, xplayer_jni_session_t *session,
                         jint playback_mode, jint algorithm_mode, jlong seed,
                         jint reinjection, jboolean synthetic_user_ops,
                         jint simulation_video_count,
                         jint simulation_play_count, jobjectArray mpd_urls,
                         jobjectArray base_urls, jintArray header_offsets,
                         jobjectArray header_names, jobjectArray header_values,
                         jstring switch_model_dir, jstring cache_dir,
                         jstring trace_path, jstring gamora_socket_path,
                         jstring gamora_model_path)
{
    jsize source_count;
    jsize base_url_count;
    jsize offset_count;
    jsize header_name_count;
    jsize header_value_count;
    jint *offsets = NULL;
    size_t source_index;
    int result = XPLAYER_BRIDGE_INVALID_ARGUMENT;

    if (session == NULL || mpd_urls == NULL || base_urls == NULL
        || header_offsets == NULL || header_names == NULL
        || header_values == NULL || playback_mode < XPLAYER_PLAYBACK_SEEDED_SIMULATION
        || playback_mode > XPLAYER_PLAYBACK_INTERACTIVE
        || algorithm_mode < XPLAYER_ALGORITHM_DASHLET
        || algorithm_mode > XPLAYER_ALGORITHM_AMPHI || seed < 0
        || reinjection != 2 || simulation_video_count <= 0
        || simulation_play_count <= 0
        || simulation_play_count > simulation_video_count) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    source_count = (*env)->GetArrayLength(env, mpd_urls);
    base_url_count = (*env)->GetArrayLength(env, base_urls);
    offset_count = (*env)->GetArrayLength(env, header_offsets);
    header_name_count = (*env)->GetArrayLength(env, header_names);
    header_value_count = (*env)->GetArrayLength(env, header_values);
    if (xplayer_jni_exception_clear(env) || source_count <= 0
        || source_count > XPLAYER_MAX_SOURCES || base_url_count != source_count
        || offset_count != source_count + 1
        || header_name_count != header_value_count
        || header_name_count > XPLAYER_MAX_HEADERS) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    offsets = (jint *)calloc((size_t)offset_count, sizeof(*offsets));
    session->sources = (xplayer_video_source_t *)calloc(
        (size_t)source_count, sizeof(*session->sources));
    if (offsets == NULL || session->sources == NULL) {
        result = XPLAYER_BRIDGE_NO_MEMORY;
        goto cleanup;
    }
    (*env)->GetIntArrayRegion(env, header_offsets, 0, offset_count, offsets);
    if (xplayer_jni_exception_clear(env) || offsets[0] != 0
        || offsets[source_count] != header_name_count) {
        goto cleanup;
    }
    for (source_index = 0; source_index < (size_t)source_count; source_index++) {
        xplayer_video_source_t *source = &session->sources[source_index];
        jint first_header = offsets[source_index];
        jint end_header = offsets[source_index + 1];
        size_t header_index;
        xplayer_http_header_t *headers;

        if (first_header < 0 || end_header < first_header
            || end_header > header_name_count) {
            goto cleanup;
        }
        result = xplayer_jni_copy_array_string(env, mpd_urls,
                                               (jsize)source_index,
                                               (char **)&source->mpd_url);
        if (result != XPLAYER_BRIDGE_OK || source->mpd_url == NULL
            || source->mpd_url[0] == '\0') {
            result = result == XPLAYER_BRIDGE_OK
                ? XPLAYER_BRIDGE_INVALID_ARGUMENT : result;
            goto cleanup;
        }
        result = xplayer_jni_copy_array_string(env, base_urls,
                                               (jsize)source_index,
                                               (char **)&source->base_url);
        if (result != XPLAYER_BRIDGE_OK) {
            goto cleanup;
        }
        source->header_count = (size_t)(end_header - first_header);
        if (source->header_count == 0) {
            continue;
        }
        headers = (xplayer_http_header_t *)calloc(source->header_count,
                                                  sizeof(*headers));
        if (headers == NULL) {
            result = XPLAYER_BRIDGE_NO_MEMORY;
            goto cleanup;
        }
        source->headers = headers;
        for (header_index = 0; header_index < source->header_count;
             header_index++) {
            jsize flat_index = (jsize)(first_header + (jint)header_index);
            result = xplayer_jni_copy_array_string(
                env, header_names, flat_index, (char **)&headers[header_index].name);
            if (result != XPLAYER_BRIDGE_OK || headers[header_index].name == NULL
                || headers[header_index].name[0] == '\0') {
                result = result == XPLAYER_BRIDGE_OK
                    ? XPLAYER_BRIDGE_INVALID_ARGUMENT : result;
                goto cleanup;
            }
            result = xplayer_jni_copy_array_string(
                env, header_values, flat_index,
                (char **)&headers[header_index].value);
            if (result != XPLAYER_BRIDGE_OK
                || headers[header_index].value == NULL) {
                result = result == XPLAYER_BRIDGE_OK
                    ? XPLAYER_BRIDGE_INVALID_ARGUMENT : result;
                goto cleanup;
            }
        }
    }

    session->config.struct_size = sizeof(session->config);
    session->config.playback_mode = (xplayer_playback_mode_t)playback_mode;
    session->config.algorithm = (xplayer_algorithm_t)algorithm_mode;
    session->config.seed = (uint64_t)seed;
    session->config.reinjection = reinjection;
    session->config.enable_synthetic_user_ops = synthetic_user_ops ? 1 : 0;
    session->config.simulation_video_count = simulation_video_count;
    session->config.simulation_play_count = simulation_play_count;
    session->config.sources = session->sources;
    session->config.source_count = (size_t)source_count;

    result = xplayer_jni_copy_string(
        env, switch_model_dir, (char **)&session->config.switch_model_dir);
    if (result != XPLAYER_BRIDGE_OK) {
        goto cleanup;
    }
    result = xplayer_jni_copy_string(env, cache_dir,
                                     (char **)&session->config.cache_dir);
    if (result != XPLAYER_BRIDGE_OK) {
        goto cleanup;
    }
    result = xplayer_jni_copy_string(env, trace_path,
                                     (char **)&session->config.trace_path);
    if (result != XPLAYER_BRIDGE_OK) {
        goto cleanup;
    }
    result = xplayer_jni_copy_string(
        env, gamora_socket_path, (char **)&session->config.gamora_socket_path);
    if (result != XPLAYER_BRIDGE_OK) {
        goto cleanup;
    }
    result = xplayer_jni_copy_string(
        env, gamora_model_path, (char **)&session->config.gamora_model_path);
    if (result != XPLAYER_BRIDGE_OK) {
        goto cleanup;
    }
    result = XPLAYER_BRIDGE_OK;

cleanup:
    free(offsets);
    if (result != XPLAYER_BRIDGE_OK) {
        /* Make partially constructed sources visible to the common cleanup. */
        session->config.sources = session->sources;
        session->config.source_count = source_count > 0
            ? (size_t)source_count : 0;
        xplayer_jni_free_config(session);
    }
    return result;
}

static int
xplayer_jni_attach(xplayer_jni_session_t *session, JNIEnv **out_env,
                   int *out_attached)
{
    jint result;

    *out_env = NULL;
    *out_attached = 0;
    result = (*session->java_vm)->GetEnv(session->java_vm, (void **)out_env,
                                         JNI_VERSION_1_6);
    if (result == JNI_OK) {
        return XPLAYER_BRIDGE_OK;
    }
    if (result != JNI_EDETACHED) {
        *out_env = NULL;
        return XPLAYER_BRIDGE_IO_ERROR;
    }
#if defined(__ANDROID__)
    result = (*session->java_vm)->AttachCurrentThread(session->java_vm,
                                                       out_env, NULL);
#else
    result = (*session->java_vm)->AttachCurrentThread(session->java_vm,
                                                       (void **)out_env, NULL);
#endif
    if (result != JNI_OK) {
        *out_env = NULL;
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    *out_attached = 1;
    return XPLAYER_BRIDGE_OK;
}

static void
xplayer_jni_on_event(void *opaque, const xplayer_event_t *event)
{
    xplayer_jni_session_t *session = (xplayer_jni_session_t *)opaque;
    JNIEnv *env = NULL;
    jbyteArray payload = NULL;
    int attached = 0;

    if (session == NULL || event == NULL
        || event->struct_size < sizeof(*event)
        || event->payload_size > (size_t)INT_MAX
        || (event->payload == NULL && event->payload_size != 0)) {
        XPLAYER_BRIDGE_LOGE("callback event rejected reason=invalid_envelope");
        return;
    }
    XPLAYER_BRIDGE_LOGD(
        "callback event session=%" PRIu64
        " type=%d arg0=%" PRId64 " arg1=%" PRId64
        " value=%.6f payload_bytes=%zu",
        session->handle, event->type, event->arg0, event->arg1, event->value,
        event->payload_size);
    pthread_mutex_lock(&session->callback_mutex);
    if (!session->callbacks_enabled || session->callback == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "callback event session=%" PRIu64
            " type=%d dropped=callback_disabled",
            session->handle, event->type);
        pthread_mutex_unlock(&session->callback_mutex);
        return;
    }
    if (xplayer_jni_attach(session, &env, &attached) != XPLAYER_BRIDGE_OK) {
        XPLAYER_BRIDGE_LOGE(
            "callback event session=%" PRIu64
            " type=%d dropped=jvm_attach_failed",
            session->handle, event->type);
        pthread_mutex_unlock(&session->callback_mutex);
        return;
    }
    if (event->payload != NULL) {
        payload = (*env)->NewByteArray(env, (jsize)event->payload_size);
        if (payload != NULL && event->payload_size > 0) {
            (*env)->SetByteArrayRegion(env, payload, 0,
                                      (jsize)event->payload_size,
                                      (const jbyte *)event->payload);
        }
        if (xplayer_jni_exception_clear(env)) {
            XPLAYER_BRIDGE_LOGE(
                "callback event session=%" PRIu64
                " type=%d payload_allocation_failed bytes=%zu",
                session->handle, event->type, event->payload_size);
            payload = NULL;
        }
    }
    (*env)->CallVoidMethod(env, session->callback, session->callback_method,
                           (jint)event->type, (jlong)event->arg0,
                           (jlong)event->arg1, (jdouble)event->value, payload);
    if (xplayer_jni_exception_clear(env)) {
        XPLAYER_BRIDGE_LOGE(
            "callback event session=%" PRIu64
            " type=%d java_callback_exception=cleared",
            session->handle, event->type);
    }
    if (payload != NULL) {
        (*env)->DeleteLocalRef(env, payload);
    }
    if (attached) {
        (*session->java_vm)->DetachCurrentThread(session->java_vm);
    }
    pthread_mutex_unlock(&session->callback_mutex);
}

static const xplayer_bridge_api_v1_t *
xplayer_jni_get_api(int *out_result)
{
    const xplayer_bridge_api_v1_t *api;
    size_t required_size = offsetof(xplayer_bridge_api_v1_t, playback_event)
        + sizeof(((xplayer_bridge_api_v1_t *)0)->playback_event);

    if (out_result != NULL) {
        *out_result = XPLAYER_BRIDGE_CORE_UNAVAILABLE;
    }
    if (xplayer_bridge_get_api_v1 == NULL) {
        return NULL;
    }
    api = xplayer_bridge_get_api_v1();
    if (api == NULL) {
        return NULL;
    }
    if (api->abi_version != XPLAYER_BRIDGE_ABI_VERSION
        || api->struct_size < required_size || api->create == NULL
        || api->start_async == NULL || api->request_stop == NULL
        || api->join == NULL || api->destroy == NULL
        || api->update_network == NULL || api->playback_event == NULL) {
        if (out_result != NULL) {
            *out_result = XPLAYER_BRIDGE_ABI_MISMATCH;
        }
        return NULL;
    }
    if (out_result != NULL) {
        *out_result = XPLAYER_BRIDGE_OK;
    }
    return api;
}

static uint64_t
xplayer_jni_register_session(xplayer_jni_session_t *session)
{
    uint64_t handle;

    pthread_mutex_lock(&g_session_mutex);
    handle = g_next_session_handle++;
    if (handle == 0 || handle > (uint64_t)INT64_MAX) {
        pthread_mutex_unlock(&g_session_mutex);
        return 0;
    }
    session->handle = handle;
    session->next = g_sessions;
    g_sessions = session;
    pthread_mutex_unlock(&g_session_mutex);
    return handle;
}

static xplayer_jni_session_t *
xplayer_jni_acquire_session(jlong handle)
{
    xplayer_jni_session_t *session;

    if (handle <= 0) {
        return NULL;
    }
    pthread_mutex_lock(&g_session_mutex);
    for (session = g_sessions; session != NULL; session = session->next) {
        if (session->handle == (uint64_t)handle
            && !atomic_load_explicit(&session->destroying,
                                     memory_order_acquire)) {
            session->active_calls++;
            break;
        }
    }
    pthread_mutex_unlock(&g_session_mutex);
    return session;
}

static void
xplayer_jni_release_session(xplayer_jni_session_t *session)
{
    pthread_mutex_lock(&g_session_mutex);
    if (session->active_calls > 0) {
        session->active_calls--;
    }
    pthread_cond_broadcast(&g_session_changed);
    pthread_mutex_unlock(&g_session_mutex);
}

static xplayer_jni_session_t *
xplayer_jni_remove_session(jlong handle)
{
    xplayer_jni_session_t **link;
    xplayer_jni_session_t *session = NULL;

    if (handle <= 0) {
        return NULL;
    }
    pthread_mutex_lock(&g_session_mutex);
    for (link = &g_sessions; *link != NULL; link = &(*link)->next) {
        if ((*link)->handle == (uint64_t)handle) {
            session = *link;
            *link = session->next;
            session->next = NULL;
            atomic_store_explicit(&session->destroying, 1,
                                  memory_order_release);
            break;
        }
    }
    pthread_mutex_unlock(&g_session_mutex);
    return session;
}

static void
xplayer_jni_wait_for_session_calls(xplayer_jni_session_t *session)
{
    pthread_mutex_lock(&g_session_mutex);
    while (session->active_calls != 0) {
        pthread_cond_wait(&g_session_changed, &g_session_mutex);
    }
    pthread_mutex_unlock(&g_session_mutex);
}

static int
xplayer_jni_stop_locked(xplayer_jni_session_t *session)
{
    int result = XPLAYER_BRIDGE_OK;
    int call_result;

    if (session->state == XPLAYER_JNI_STOPPED) {
        return XPLAYER_BRIDGE_OK;
    }
    if (session->core_created) {
        call_result = session->api->request_stop(session->core_session);
        if (call_result != XPLAYER_BRIDGE_OK) {
            result = call_result;
        }
    }
    xplayer_jni_cancel_owner_readers(session->handle);
    xplayer_segment_store_shutdown(session->store);
    if (session->core_created) {
        call_result = session->api->join(session->core_session);
        if (result == XPLAYER_BRIDGE_OK && call_result != XPLAYER_BRIDGE_OK) {
            result = call_result;
        }
    }
    session->state = XPLAYER_JNI_STOPPED;
    return result;
}

static xplayer_jni_reader_t *
xplayer_jni_acquire_reader(jlong handle)
{
    xplayer_jni_reader_t *entry;

    if (handle <= 0) {
        return NULL;
    }
    pthread_mutex_lock(&g_reader_mutex);
    for (entry = g_readers; entry != NULL; entry = entry->next) {
        if (entry->handle == (uint64_t)handle && !entry->closing) {
            entry->active_calls++;
            break;
        }
    }
    pthread_mutex_unlock(&g_reader_mutex);
    return entry;
}

static void
xplayer_jni_release_reader(xplayer_jni_reader_t *entry)
{
    pthread_mutex_lock(&g_reader_mutex);
    if (entry->active_calls > 0) {
        entry->active_calls--;
    }
    pthread_cond_broadcast(&g_reader_changed);
    pthread_mutex_unlock(&g_reader_mutex);
}

static uint64_t
xplayer_jni_register_reader(uint64_t owner_session_handle,
                            xplayer_segment_reader_t *reader)
{
    xplayer_jni_reader_t *entry;
    uint64_t handle;

    entry = (xplayer_jni_reader_t *)calloc(1, sizeof(*entry));
    if (entry == NULL) {
        return 0;
    }
    pthread_mutex_lock(&g_reader_mutex);
    handle = g_next_reader_handle++;
    if (handle == 0 || handle > (uint64_t)INT64_MAX) {
        pthread_mutex_unlock(&g_reader_mutex);
        free(entry);
        return 0;
    }
    entry->handle = handle;
    entry->owner_session_handle = owner_session_handle;
    entry->reader = reader;
    atomic_init(&entry->terminal_log_emitted, 0);
    entry->next = g_readers;
    g_readers = entry;
    pthread_mutex_unlock(&g_reader_mutex);
    return handle;
}

static xplayer_jni_reader_t *
xplayer_jni_remove_reader(jlong handle)
{
    xplayer_jni_reader_t **link;
    xplayer_jni_reader_t *entry = NULL;

    if (handle <= 0) {
        return NULL;
    }
    pthread_mutex_lock(&g_reader_mutex);
    for (link = &g_readers; *link != NULL; link = &(*link)->next) {
        if ((*link)->handle == (uint64_t)handle) {
            entry = *link;
            *link = entry->next;
            entry->next = NULL;
            entry->closing = 1;
            xplayer_segment_reader_cancel(entry->reader);
            while (entry->active_calls != 0) {
                pthread_cond_wait(&g_reader_changed, &g_reader_mutex);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_reader_mutex);
    return entry;
}

static void
xplayer_jni_cancel_owner_readers(uint64_t owner_session_handle)
{
    xplayer_jni_reader_t *entry;

    pthread_mutex_lock(&g_reader_mutex);
    for (entry = g_readers; entry != NULL; entry = entry->next) {
        if (entry->owner_session_handle == owner_session_handle) {
            xplayer_segment_reader_cancel(entry->reader);
        }
    }
    pthread_mutex_unlock(&g_reader_mutex);
}

static void
xplayer_jni_close_owner_readers(uint64_t owner_session_handle)
{
    xplayer_jni_reader_t **link;
    xplayer_jni_reader_t *closing = NULL;
    xplayer_jni_reader_t *entry;

    pthread_mutex_lock(&g_reader_mutex);
    link = &g_readers;
    while (*link != NULL) {
        entry = *link;
        if (entry->owner_session_handle != owner_session_handle) {
            link = &entry->next;
            continue;
        }
        *link = entry->next;
        entry->next = closing;
        closing = entry;
        entry->closing = 1;
        xplayer_segment_reader_cancel(entry->reader);
    }
    for (entry = closing; entry != NULL; entry = entry->next) {
        while (entry->active_calls != 0) {
            pthread_cond_wait(&g_reader_changed, &g_reader_mutex);
        }
    }
    pthread_mutex_unlock(&g_reader_mutex);

    while (closing != NULL) {
        entry = closing;
        closing = closing->next;
        xplayer_segment_reader_close(entry->reader);
        free(entry);
    }
}

JNIEXPORT jlong JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeCreate(
    JNIEnv *env, jclass clazz, jint playback_mode, jint algorithm_mode,
    jlong seed, jint reinjection, jboolean synthetic_user_ops,
    jint simulation_video_count, jint simulation_play_count,
    jobjectArray mpd_urls, jobjectArray base_urls, jintArray header_offsets,
    jobjectArray header_names, jobjectArray header_values,
    jstring switch_model_dir, jstring cache_dir, jstring trace_path,
    jstring gamora_socket_path, jstring gamora_model_path, jobject callback)
{
    xplayer_jni_session_t *session;
    xplayer_bridge_callbacks_t callbacks;
    jclass callback_class = NULL;
    int result;
    uint64_t handle;

    (void)clazz;
    if (callback == NULL) {
        XPLAYER_BRIDGE_LOGE(
            "session create result=%s(%d) reason=missing_callback",
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return (jlong)XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    session = (xplayer_jni_session_t *)calloc(1, sizeof(*session));
    if (session == NULL) {
        XPLAYER_BRIDGE_LOGE("session create result=%s(%d)",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_NO_MEMORY),
                            XPLAYER_BRIDGE_NO_MEMORY);
        return (jlong)XPLAYER_BRIDGE_NO_MEMORY;
    }
    atomic_init(&session->destroying, 0);
    if (pthread_mutex_init(&session->operation_mutex, NULL) != 0) {
        free(session);
        XPLAYER_BRIDGE_LOGE("session create result=%s(%d)",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_NO_MEMORY),
                            XPLAYER_BRIDGE_NO_MEMORY);
        return (jlong)XPLAYER_BRIDGE_NO_MEMORY;
    }
    if (pthread_mutex_init(&session->callback_mutex, NULL) != 0) {
        pthread_mutex_destroy(&session->operation_mutex);
        free(session);
        XPLAYER_BRIDGE_LOGE("session create result=%s(%d)",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_NO_MEMORY),
                            XPLAYER_BRIDGE_NO_MEMORY);
        return (jlong)XPLAYER_BRIDGE_NO_MEMORY;
    }
    if ((*env)->GetJavaVM(env, &session->java_vm) != JNI_OK) {
        result = XPLAYER_BRIDGE_IO_ERROR;
        goto fail;
    }
    session->callback = (*env)->NewGlobalRef(env, callback);
    if (session->callback == NULL) {
        (void)xplayer_jni_exception_clear(env);
        result = XPLAYER_BRIDGE_NO_MEMORY;
        goto fail;
    }
    callback_class = (*env)->GetObjectClass(env, callback);
    if (callback_class == NULL) {
        (void)xplayer_jni_exception_clear(env);
        result = XPLAYER_BRIDGE_NO_MEMORY;
        goto fail;
    }
    session->callback_method = (*env)->GetMethodID(
        env, callback_class, XPLAYER_CALLBACK_METHOD,
        XPLAYER_CALLBACK_SIGNATURE);
    (*env)->DeleteLocalRef(env, callback_class);
    callback_class = NULL;
    if (session->callback_method == NULL) {
        (void)xplayer_jni_exception_clear(env);
        result = XPLAYER_BRIDGE_ABI_MISMATCH;
        goto fail;
    }
    session->callbacks_enabled = 1;

    result = xplayer_jni_build_config(
        env, session, playback_mode, algorithm_mode, seed, reinjection,
        synthetic_user_ops, simulation_video_count, simulation_play_count,
        mpd_urls, base_urls, header_offsets, header_names, header_values,
        switch_model_dir, cache_dir, trace_path, gamora_socket_path,
        gamora_model_path);
    if (result != XPLAYER_BRIDGE_OK) {
        goto fail;
    }
    session->store = xplayer_segment_store_create();
    if (session->store == NULL) {
        result = XPLAYER_BRIDGE_NO_MEMORY;
        goto fail;
    }
    session->config.segment_store = session->store;
    session->api = xplayer_jni_get_api(&session->provider_result);
    if (session->api != NULL) {
        memset(&callbacks, 0, sizeof(callbacks));
        callbacks.struct_size = sizeof(callbacks);
        callbacks.opaque = session;
        callbacks.on_event = xplayer_jni_on_event;
        result = session->api->create(&session->config, &callbacks,
                                      &session->core_session);
        if (result != XPLAYER_BRIDGE_OK || session->core_session == NULL) {
            if (session->core_session != NULL) {
                session->core_created = 1;
            }
            if (result == XPLAYER_BRIDGE_OK) {
                result = XPLAYER_BRIDGE_IO_ERROR;
            }
            goto fail;
        }
        session->core_created = 1;
    }
    handle = xplayer_jni_register_session(session);
    if (handle == 0) {
        result = XPLAYER_BRIDGE_NO_MEMORY;
        goto fail;
    }
    XPLAYER_BRIDGE_LOGI(
        "session create handle=%" PRIu64
        " mode=%d algorithm=%d sources=%zu result=%s(%d)",
        handle, playback_mode, algorithm_mode, session->config.source_count,
        xplayer_bridge_result_label(XPLAYER_BRIDGE_OK), XPLAYER_BRIDGE_OK);
    return (jlong)handle;

fail:
    XPLAYER_BRIDGE_LOGE(
        "session create handle=0 mode=%d algorithm=%d result=%s(%d)",
        playback_mode, algorithm_mode, xplayer_bridge_result_label(result),
        result);
    if (callback_class != NULL) {
        (*env)->DeleteLocalRef(env, callback_class);
    }
    if (session->core_created) {
        (void)session->api->request_stop(session->core_session);
        (void)session->api->join(session->core_session);
        session->api->destroy(session->core_session);
    }
    if (session->store != NULL) {
        xplayer_segment_store_shutdown(session->store);
        xplayer_segment_store_release(session->store);
    }
    xplayer_jni_free_config(session);
    if (session->callback != NULL) {
        (*env)->DeleteGlobalRef(env, session->callback);
    }
    pthread_mutex_destroy(&session->callback_mutex);
    pthread_mutex_destroy(&session->operation_mutex);
    free(session);
    return (jlong)result;
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeStart(
    JNIEnv *env, jclass clazz, jlong session_handle)
{
    xplayer_jni_session_t *session;
    int result;

    (void)env;
    (void)clazz;
    session = xplayer_jni_acquire_session(session_handle);
    if (session == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "session start handle=%" PRIu64 " result=%s(%d)",
            (uint64_t)session_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
            XPLAYER_BRIDGE_NOT_FOUND);
        return XPLAYER_BRIDGE_NOT_FOUND;
    }
    pthread_mutex_lock(&session->operation_mutex);
    if (atomic_load_explicit(&session->destroying, memory_order_acquire)) {
        result = XPLAYER_BRIDGE_CLOSED;
    } else if (session->state == XPLAYER_JNI_STARTED) {
        result = XPLAYER_BRIDGE_OK;
    } else if (session->state == XPLAYER_JNI_STOPPED) {
        result = XPLAYER_BRIDGE_INVALID_STATE;
    } else if (!session->core_created) {
        result = session->provider_result;
    } else {
        result = session->api->start_async(session->core_session);
        if (result == XPLAYER_BRIDGE_OK) {
            session->state = XPLAYER_JNI_STARTED;
        }
    }
    pthread_mutex_unlock(&session->operation_mutex);
    XPLAYER_BRIDGE_LOGI(
        "session start handle=%" PRIu64 " result=%s(%d)",
        (uint64_t)session_handle, xplayer_bridge_result_label(result), result);
    xplayer_jni_release_session(session);
    return result;
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeStop(
    JNIEnv *env, jclass clazz, jlong session_handle)
{
    xplayer_jni_session_t *session;
    int result;

    (void)env;
    (void)clazz;
    session = xplayer_jni_acquire_session(session_handle);
    if (session == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "session stop handle=%" PRIu64 " result=%s(%d)",
            (uint64_t)session_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
            XPLAYER_BRIDGE_NOT_FOUND);
        return XPLAYER_BRIDGE_NOT_FOUND;
    }
    pthread_mutex_lock(&session->operation_mutex);
    result = atomic_load_explicit(&session->destroying, memory_order_acquire)
        ? XPLAYER_BRIDGE_CLOSED : xplayer_jni_stop_locked(session);
    pthread_mutex_unlock(&session->operation_mutex);
    XPLAYER_BRIDGE_LOGI(
        "session stop handle=%" PRIu64 " result=%s(%d)",
        (uint64_t)session_handle, xplayer_bridge_result_label(result), result);
    xplayer_jni_release_session(session);
    return result;
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeDestroy(
    JNIEnv *env, jclass clazz, jlong session_handle)
{
    xplayer_jni_session_t *session;
    int result;

    (void)clazz;
    session = xplayer_jni_remove_session(session_handle);
    if (session == NULL) {
        result = session_handle > 0 ? XPLAYER_BRIDGE_OK
                                    : XPLAYER_BRIDGE_INVALID_ARGUMENT;
        XPLAYER_BRIDGE_LOGW(
            "session destroy handle=%" PRIu64 " result=%s(%d) repeated=%d",
            (uint64_t)session_handle, xplayer_bridge_result_label(result),
            result, session_handle > 0 ? 1 : 0);
        return result;
    }
    pthread_mutex_lock(&session->operation_mutex);
    result = xplayer_jni_stop_locked(session);
    xplayer_jni_close_owner_readers(session->handle);
    pthread_mutex_unlock(&session->operation_mutex);

    /*
     * playback_event() intentionally runs outside operation_mutex so
     * request_stop() can break the provider loop that services it.  The
     * registry reference keeps this object and core alive until that call (and
     * every other call that acquired the handle before removal) has returned.
     */
    xplayer_jni_wait_for_session_calls(session);
    pthread_mutex_lock(&session->callback_mutex);
    session->callbacks_enabled = 0;
    if (session->callback != NULL) {
        (*env)->DeleteGlobalRef(env, session->callback);
        session->callback = NULL;
    }
    pthread_mutex_unlock(&session->callback_mutex);
    if (session->core_created) {
        session->api->destroy(session->core_session);
        session->core_session = NULL;
        session->core_created = 0;
    }
    xplayer_segment_store_release(session->store);
    xplayer_jni_free_config(session);
    pthread_mutex_destroy(&session->callback_mutex);
    pthread_mutex_destroy(&session->operation_mutex);
    free(session);
    XPLAYER_BRIDGE_LOGI(
        "session destroy handle=%" PRIu64 " result=%s(%d)",
        (uint64_t)session_handle, xplayer_bridge_result_label(result), result);
    return result;
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeUpdateNetwork(
    JNIEnv *env, jclass clazz, jlong session_handle, jint network_type,
    jboolean available, jlong network_handle)
{
    xplayer_jni_session_t *session;
    const xplayer_bridge_api_v1_t *api = NULL;
    void *core_session = NULL;
    int result;

    (void)env;
    (void)clazz;
    if (network_type < XPLAYER_NETWORK_WIFI
        || network_type > XPLAYER_NETWORK_OTHER) {
        XPLAYER_BRIDGE_LOGE(
            "network update session=%" PRIu64
            " kind=%d available=%d handle=0x%016" PRIx64
            " result=%s(%d)",
            (uint64_t)session_handle, network_type, available ? 1 : 0,
            (uint64_t)network_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    session = xplayer_jni_acquire_session(session_handle);
    if (session == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "network update session=%" PRIu64
            " kind=%d available=%d handle=0x%016" PRIx64
            " result=%s(%d)",
            (uint64_t)session_handle, network_type, available ? 1 : 0,
            (uint64_t)network_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
            XPLAYER_BRIDGE_NOT_FOUND);
        return XPLAYER_BRIDGE_NOT_FOUND;
    }
    pthread_mutex_lock(&session->operation_mutex);
    if (atomic_load_explicit(&session->destroying, memory_order_acquire)
        || session->state == XPLAYER_JNI_STOPPED) {
        result = XPLAYER_BRIDGE_CLOSED;
    } else if (!session->core_created) {
        result = session->provider_result;
    } else {
        api = session->api;
        core_session = session->core_session;
        result = XPLAYER_BRIDGE_OK;
    }
    pthread_mutex_unlock(&session->operation_mutex);
    if (api != NULL) {
        result = api->update_network(
            core_session, (xplayer_network_type_t)network_type,
            available ? 1 : 0, (uint64_t)network_handle);
    }
    if (result == XPLAYER_BRIDGE_OK) {
        XPLAYER_BRIDGE_LOGI(
            "network update session=%" PRIu64
            " kind=%d available=%d handle=0x%016" PRIx64
            " result=%s(%d)",
            (uint64_t)session_handle, network_type, available ? 1 : 0,
            (uint64_t)network_handle, xplayer_bridge_result_label(result),
            result);
    } else {
        XPLAYER_BRIDGE_LOGW(
            "network update session=%" PRIu64
            " kind=%d available=%d handle=0x%016" PRIx64
            " result=%s(%d)",
            (uint64_t)session_handle, network_type, available ? 1 : 0,
            (uint64_t)network_handle, xplayer_bridge_result_label(result),
            result);
    }
    xplayer_jni_release_session(session);
    return result;
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativePlaybackEvent(
    JNIEnv *env, jclass clazz, jlong session_handle, jint event_type,
    jlong visit_epoch, jint video_index, jlong monotonic_time_us,
    jlong media_position_us, jdouble playback_speed)
{
    xplayer_jni_session_t *session;
    const xplayer_bridge_api_v1_t *api = NULL;
    void *core_session = NULL;
    xplayer_playback_event_t event;
    int result;

    (void)env;
    (void)clazz;
    if (event_type < XPLAYER_PLAYBACK_EVENT_FIRST_FRAME
        || event_type > XPLAYER_PLAYBACK_EVENT_FOREGROUND || visit_epoch <= 0
        || video_index < 0 || monotonic_time_us < 0 || media_position_us < 0
        || !(playback_speed > 0.0) || !isfinite(playback_speed)) {
        if (event_type == XPLAYER_PLAYBACK_EVENT_NAVIGATE
            || event_type == XPLAYER_PLAYBACK_EVENT_SEEK_TO) {
            XPLAYER_BRIDGE_LOGE(
                "playback event session=%" PRIu64
                " type=%d video=%d epoch=%" PRId64 " result=%s(%d)",
                (uint64_t)session_handle, event_type, video_index,
                (int64_t)visit_epoch,
                xplayer_bridge_result_label(
                    XPLAYER_BRIDGE_INVALID_ARGUMENT),
                XPLAYER_BRIDGE_INVALID_ARGUMENT);
        }
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    session = xplayer_jni_acquire_session(session_handle);
    if (session == NULL) {
        if (event_type == XPLAYER_PLAYBACK_EVENT_NAVIGATE
            || event_type == XPLAYER_PLAYBACK_EVENT_SEEK_TO) {
            XPLAYER_BRIDGE_LOGW(
                "playback event session=%" PRIu64
                " type=%d video=%d epoch=%" PRId64 " result=%s(%d)",
                (uint64_t)session_handle, event_type, video_index,
                (int64_t)visit_epoch,
                xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
                XPLAYER_BRIDGE_NOT_FOUND);
        }
        return XPLAYER_BRIDGE_NOT_FOUND;
    }
    memset(&event, 0, sizeof(event));
    event.struct_size = sizeof(event);
    event.type = (xplayer_playback_event_type_t)event_type;
    event.visit_epoch = (uint64_t)visit_epoch;
    event.video_index = video_index;
    event.monotonic_time_us = monotonic_time_us;
    event.media_position_us = media_position_us;
    event.playback_speed = playback_speed;

    pthread_mutex_lock(&session->operation_mutex);
    if (atomic_load_explicit(&session->destroying, memory_order_acquire)
        || session->state == XPLAYER_JNI_STOPPED) {
        result = XPLAYER_BRIDGE_CLOSED;
    } else if (!session->core_created) {
        result = session->provider_result;
    } else {
        api = session->api;
        core_session = session->core_session;
        result = XPLAYER_BRIDGE_OK;
    }
    pthread_mutex_unlock(&session->operation_mutex);
    if (api != NULL) {
        result = api->playback_event(core_session, &event);
    }
    if (event_type == XPLAYER_PLAYBACK_EVENT_NAVIGATE
        || event_type == XPLAYER_PLAYBACK_EVENT_SEEK_TO) {
        if (result == XPLAYER_BRIDGE_OK) {
            XPLAYER_BRIDGE_LOGI(
                "playback event session=%" PRIu64
                " type=%d video=%d epoch=%" PRIu64 " result=%s(%d)",
                (uint64_t)session_handle, event_type, video_index,
                event.visit_epoch, xplayer_bridge_result_label(result),
                result);
        } else {
            XPLAYER_BRIDGE_LOGW(
                "playback event session=%" PRIu64
                " type=%d video=%d epoch=%" PRIu64 " result=%s(%d)",
                (uint64_t)session_handle, event_type, video_index,
                event.visit_epoch, xplayer_bridge_result_label(result),
                result);
        }
    }
    xplayer_jni_release_session(session);
    return result;
}

static jlongArray
xplayer_jni_open_result(JNIEnv *env, jlong reader_handle,
                        jlong resolved_length, jint result)
{
    jlong values[3];
    jlongArray output;

    values[0] = reader_handle;
    values[1] = resolved_length;
    values[2] = result;
    output = (*env)->NewLongArray(env, 3);
    if (output != NULL) {
        (*env)->SetLongArrayRegion(env, output, 0, 3, values);
    }
    return output;
}

JNIEXPORT jlongArray JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeStoreOpen(
    JNIEnv *env, jclass clazz, jlong session_handle, jint video_index,
    jlong visit_epoch, jstring uri, jlong position, jlong length)
{
    xplayer_jni_session_t *session;
    xplayer_segment_reader_t *reader = NULL;
    const char *uri_characters;
    int64_t resolved_length = -1;
    uint64_t reader_handle = 0;
    int result;

    (void)clazz;
    if (video_index < 0 || visit_epoch < 0 || uri == NULL || position < 0
        || length < -1) {
        XPLAYER_BRIDGE_LOGE(
            "store open session=%" PRIu64 " video=%d epoch=%" PRId64
            " position=%" PRId64 " length=%" PRId64
            " reader=0 resolved=-1 result=%s(%d)",
            (uint64_t)session_handle, video_index, (int64_t)visit_epoch,
            (int64_t)position, (int64_t)length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return xplayer_jni_open_result(env, 0, -1,
                                       XPLAYER_BRIDGE_INVALID_ARGUMENT);
    }
    session = xplayer_jni_acquire_session(session_handle);
    if (session == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "store open session=%" PRIu64 " video=%d epoch=%" PRId64
            " position=%" PRId64 " length=%" PRId64
            " reader=0 resolved=-1 result=%s(%d)",
            (uint64_t)session_handle, video_index, (int64_t)visit_epoch,
            (int64_t)position, (int64_t)length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
            XPLAYER_BRIDGE_NOT_FOUND);
        return xplayer_jni_open_result(env, 0, -1,
                                       XPLAYER_BRIDGE_NOT_FOUND);
    }
    uri_characters = (*env)->GetStringUTFChars(env, uri, NULL);
    if (uri_characters == NULL) {
        (void)xplayer_jni_exception_clear(env);
        xplayer_jni_release_session(session);
        XPLAYER_BRIDGE_LOGE(
            "store open session=%" PRIu64 " video=%d epoch=%" PRId64
            " position=%" PRId64 " length=%" PRId64
            " reader=0 resolved=-1 result=%s(%d)",
            (uint64_t)session_handle, video_index, (int64_t)visit_epoch,
            (int64_t)position, (int64_t)length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NO_MEMORY),
            XPLAYER_BRIDGE_NO_MEMORY);
        return xplayer_jni_open_result(env, 0, -1,
                                       XPLAYER_BRIDGE_NO_MEMORY);
    }
    pthread_mutex_lock(&session->operation_mutex);
    if (atomic_load_explicit(&session->destroying, memory_order_acquire)
        || session->state == XPLAYER_JNI_STOPPED) {
        result = XPLAYER_BRIDGE_CLOSED;
    } else {
        result = xplayer_segment_store_open(
            session->store, video_index, (uint64_t)visit_epoch, uri_characters,
            position, length, &reader, &resolved_length);
        if (result == XPLAYER_BRIDGE_OK) {
            reader_handle = xplayer_jni_register_reader(session->handle, reader);
            if (reader_handle == 0) {
                xplayer_segment_reader_close(reader);
                reader = NULL;
                result = XPLAYER_BRIDGE_NO_MEMORY;
            }
        }
    }
    pthread_mutex_unlock(&session->operation_mutex);
    (*env)->ReleaseStringUTFChars(env, uri, uri_characters);
    xplayer_jni_release_session(session);
    if (result == XPLAYER_BRIDGE_OK) {
        XPLAYER_BRIDGE_LOGI(
            "store open session=%" PRIu64 " video=%d epoch=%" PRId64
            " position=%" PRId64 " length=%" PRId64
            " reader=%" PRIu64 " resolved=%" PRId64 " result=%s(%d)",
            (uint64_t)session_handle, video_index, (int64_t)visit_epoch,
            (int64_t)position, (int64_t)length, reader_handle,
            resolved_length, xplayer_bridge_result_label(result), result);
    } else {
        XPLAYER_BRIDGE_LOGW(
            "store open session=%" PRIu64 " video=%d epoch=%" PRId64
            " position=%" PRId64 " length=%" PRId64
            " reader=0 resolved=%" PRId64 " result=%s(%d)",
            (uint64_t)session_handle, video_index, (int64_t)visit_epoch,
            (int64_t)position, (int64_t)length, resolved_length,
            xplayer_bridge_result_label(result), result);
    }
    return xplayer_jni_open_result(env, (jlong)reader_handle,
                                   (jlong)resolved_length, (jint)result);
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeStoreRead(
    JNIEnv *env, jclass clazz, jlong reader_handle, jbyteArray destination,
    jint offset, jint length)
{
    xplayer_jni_reader_t *entry;
    jsize destination_length;
    uint8_t *buffer;
    int64_t result;

    (void)clazz;
    if (destination == NULL || offset < 0 || length < 0
        || length > XPLAYER_MAX_JNI_READ) {
        XPLAYER_BRIDGE_LOGE(
            "store read reader=%" PRIu64 " result=%s(%d) reason=invalid_range",
            (uint64_t)reader_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    destination_length = (*env)->GetArrayLength(env, destination);
    if (xplayer_jni_exception_clear(env) || offset > destination_length
        || length > destination_length - offset) {
        XPLAYER_BRIDGE_LOGE(
            "store read reader=%" PRIu64 " result=%s(%d) reason=invalid_range",
            (uint64_t)reader_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    if (length == 0) {
        return 0;
    }
    entry = xplayer_jni_acquire_reader(reader_handle);
    if (entry == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "store read reader=%" PRIu64 " result=%s(%d)",
            (uint64_t)reader_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
            XPLAYER_BRIDGE_NOT_FOUND);
        return XPLAYER_BRIDGE_NOT_FOUND;
    }
    buffer = (uint8_t *)malloc((size_t)length);
    if (buffer == NULL) {
        xplayer_jni_log_reader_terminal(entry, XPLAYER_BRIDGE_NO_MEMORY);
        xplayer_jni_release_reader(entry);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    result = xplayer_segment_reader_read(entry->reader, buffer, (size_t)length);
    if (result > 0) {
        (*env)->SetByteArrayRegion(env, destination, offset, (jsize)result,
                                  (const jbyte *)buffer);
        if (xplayer_jni_exception_clear(env)) {
            result = XPLAYER_BRIDGE_IO_ERROR;
        }
    }
    free(buffer);
    if (result < 0) {
        xplayer_jni_log_reader_terminal(entry, (int)result);
    }
    xplayer_jni_release_reader(entry);
    if (result > INT_MAX) {
        return XPLAYER_BRIDGE_IO_ERROR;
    }
    return (jint)result;
}

JNIEXPORT jint JNICALL
Java_com_lizhi_component_net_xquic_xplayer_NativeXPlayerJni_nativeStoreClose(
    JNIEnv *env, jclass clazz, jlong reader_handle)
{
    xplayer_jni_reader_t *entry;

    (void)env;
    (void)clazz;
    entry = xplayer_jni_remove_reader(reader_handle);
    if (entry == NULL) {
        XPLAYER_BRIDGE_LOGW(
            "store close reader=%" PRIu64 " result=%s(%d)",
            (uint64_t)reader_handle,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NOT_FOUND),
            XPLAYER_BRIDGE_NOT_FOUND);
        return XPLAYER_BRIDGE_NOT_FOUND;
    }
    XPLAYER_BRIDGE_LOGI(
        "store close session=%" PRIu64 " reader=%" PRIu64
        " result=%s(%d)",
        entry->owner_session_handle, entry->handle,
        xplayer_bridge_result_label(XPLAYER_BRIDGE_OK), XPLAYER_BRIDGE_OK);
    xplayer_segment_reader_close(entry->reader);
    free(entry);
    return XPLAYER_BRIDGE_OK;
}
