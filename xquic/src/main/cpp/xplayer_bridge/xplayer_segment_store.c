#include "xplayer_segment_store.h"
#include "xplayer_bridge_log.h"

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef enum xplayer_segment_state_e {
    XPLAYER_SEGMENT_WRITING = 0,
    XPLAYER_SEGMENT_COMPLETE = 1,
    XPLAYER_SEGMENT_FAILED = 2,
    XPLAYER_SEGMENT_CANCELLED = 3,
} xplayer_segment_state_t;

typedef struct xplayer_segment_s {
    struct xplayer_segment_s *next;
    xplayer_segment_kind_t kind;
    int32_t video_index;
    int32_t chunk_index;
    int32_t representation_index;
    uint64_t visit_epoch;
    uint64_t sequence;
    char *uri;
    int64_t range_start;
    int64_t range_length;
    uint8_t *data;
    size_t size;
    size_t capacity;
    xplayer_segment_state_t state;
    int error_code;
} xplayer_segment_t;

struct xplayer_segment_store_s {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    size_t reference_count;
    int shutdown;
    uint64_t next_sequence;
    uint64_t bytes_read;
    uint64_t media_bytes_read;
    uint64_t media_bytes_read_by_video[
        XPLAYER_SEGMENT_STORE_MAX_VIDEO_COUNT];
    xplayer_segment_t *head;
    xplayer_segment_t *tail;
};

struct xplayer_segment_writer_s {
    xplayer_segment_store_t *store;
    xplayer_segment_t *segment;
};

struct xplayer_segment_reader_s {
    xplayer_segment_store_t *store;
    xplayer_segment_t *segment;
    int32_t video_index;
    uint64_t visit_epoch;
    char *uri;
    int64_t position;
    int64_t end_position;
    int cancelled;
    int terminal_log_emitted;
};

/* The caller holds store->mutex.  A reader's terminal state is logged once. */
static void
xplayer_segment_reader_log_terminal_locked(xplayer_segment_reader_t *reader,
                                            int result)
{
    if (reader->terminal_log_emitted) {
        return;
    }
    reader->terminal_log_emitted = 1;
    if (result == XPLAYER_BRIDGE_EOF) {
        XPLAYER_BRIDGE_LOGD(
            "store read video=%d epoch=%" PRIu64
            " position=%" PRId64 " result=%s(%d)",
            reader->video_index, reader->visit_epoch, reader->position,
            xplayer_bridge_result_label(result), result);
    } else if (result == XPLAYER_BRIDGE_CANCELLED) {
        XPLAYER_BRIDGE_LOGI(
            "store read video=%d epoch=%" PRIu64
            " position=%" PRId64 " result=%s(%d)",
            reader->video_index, reader->visit_epoch, reader->position,
            xplayer_bridge_result_label(result), result);
    } else {
        XPLAYER_BRIDGE_LOGE(
            "store read video=%d epoch=%" PRIu64
            " position=%" PRId64 " result=%s(%d)",
            reader->video_index, reader->visit_epoch, reader->position,
            xplayer_bridge_result_label(result), result);
    }
}

static char *
xplayer_strdup(const char *source)
{
    size_t length;
    char *copy;

    if (source == NULL) {
        return NULL;
    }
    length = strlen(source);
    if (length == SIZE_MAX) {
        return NULL;
    }
    copy = (char *)malloc(length + 1);
    if (copy != NULL) {
        memcpy(copy, source, length + 1);
    }
    return copy;
}

static void
xplayer_segment_free(xplayer_segment_t *segment)
{
    if (segment == NULL) {
        return;
    }
    free(segment->uri);
    free(segment->data);
    free(segment);
}

static int
xplayer_int64_add_overflow(int64_t left, int64_t right, int64_t *result)
{
    if (right > 0 && left > INT64_MAX - right) {
        return 1;
    }
    if (right < 0 && left < INT64_MIN - right) {
        return 1;
    }
    *result = left + right;
    return 0;
}

xplayer_segment_store_t *
xplayer_segment_store_create(void)
{
    xplayer_segment_store_t *store;

    store = (xplayer_segment_store_t *)calloc(1, sizeof(*store));
    if (store == NULL) {
        XPLAYER_BRIDGE_LOGE("store create result=%s(%d)",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_NO_MEMORY),
                            XPLAYER_BRIDGE_NO_MEMORY);
        return NULL;
    }
    if (pthread_mutex_init(&store->mutex, NULL) != 0) {
        XPLAYER_BRIDGE_LOGE("store create result=%s(%d) stage=mutex",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_IO_ERROR),
                            XPLAYER_BRIDGE_IO_ERROR);
        free(store);
        return NULL;
    }
    if (pthread_cond_init(&store->changed, NULL) != 0) {
        XPLAYER_BRIDGE_LOGE("store create result=%s(%d) stage=condition",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_IO_ERROR),
                            XPLAYER_BRIDGE_IO_ERROR);
        pthread_mutex_destroy(&store->mutex);
        free(store);
        return NULL;
    }
    store->reference_count = 1;
    store->next_sequence = 1;
    return store;
}

void
xplayer_segment_store_retain(xplayer_segment_store_t *store)
{
    if (store == NULL) {
        return;
    }
    pthread_mutex_lock(&store->mutex);
    if (store->reference_count > 0) {
        store->reference_count++;
    }
    pthread_mutex_unlock(&store->mutex);
}

void
xplayer_segment_store_release(xplayer_segment_store_t *store)
{
    xplayer_segment_t *segments = NULL;
    int destroy = 0;

    if (store == NULL) {
        return;
    }
    pthread_mutex_lock(&store->mutex);
    if (store->reference_count > 0) {
        store->reference_count--;
        if (store->reference_count == 0) {
            segments = store->head;
            store->head = NULL;
            store->tail = NULL;
            destroy = 1;
        }
    }
    pthread_mutex_unlock(&store->mutex);

    if (!destroy) {
        return;
    }
    while (segments != NULL) {
        xplayer_segment_t *next = segments->next;
        xplayer_segment_free(segments);
        segments = next;
    }
    pthread_cond_destroy(&store->changed);
    pthread_mutex_destroy(&store->mutex);
    free(store);
}

void
xplayer_segment_store_shutdown(xplayer_segment_store_t *store)
{
    int transitioned = 0;

    if (store == NULL) {
        return;
    }
    pthread_mutex_lock(&store->mutex);
    if (!store->shutdown) {
        store->shutdown = 1;
        transitioned = 1;
    }
    pthread_cond_broadcast(&store->changed);
    pthread_mutex_unlock(&store->mutex);
    if (transitioned) {
        XPLAYER_BRIDGE_LOGI("store shutdown result=%s(%d)",
                            xplayer_bridge_result_label(XPLAYER_BRIDGE_OK),
                            XPLAYER_BRIDGE_OK);
    }
}

int
xplayer_segment_store_get_stats(xplayer_segment_store_t *store,
                                xplayer_segment_store_stats_t *out_stats)
{
    if (store == NULL || out_stats == NULL
        || out_stats->struct_size < sizeof(*out_stats)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    pthread_mutex_lock(&store->mutex);
    out_stats->bytes_read = store->bytes_read;
    out_stats->media_bytes_read = store->media_bytes_read;
    memcpy(out_stats->media_bytes_read_by_video,
           store->media_bytes_read_by_video,
           sizeof(out_stats->media_bytes_read_by_video));
    pthread_mutex_unlock(&store->mutex);
    return XPLAYER_BRIDGE_OK;
}

int
xplayer_segment_store_begin(xplayer_segment_store_t *store,
                            const xplayer_segment_descriptor_t *descriptor,
                            xplayer_segment_writer_t **out_writer)
{
    xplayer_segment_writer_t *writer;
    xplayer_segment_t *segment;
    int64_t range_end;

    if (out_writer != NULL) {
        *out_writer = NULL;
    }
    if (store == NULL || descriptor == NULL || out_writer == NULL
        || descriptor->struct_size < sizeof(*descriptor)
        || descriptor->kind < XPLAYER_SEGMENT_MANIFEST
        || descriptor->kind > XPLAYER_SEGMENT_AUDIO_MEDIA
        || descriptor->video_index < 0 || descriptor->visit_epoch == 0
        || descriptor->uri == NULL || descriptor->uri[0] == '\0'
        || descriptor->range_start < 0 || descriptor->range_length < -1
        || (descriptor->range_length >= 0
            && (uint64_t)descriptor->range_length > (uint64_t)SIZE_MAX)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    if (descriptor->range_length >= 0
        && xplayer_int64_add_overflow(descriptor->range_start,
                                      descriptor->range_length,
                                      &range_end)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    segment = (xplayer_segment_t *)calloc(1, sizeof(*segment));
    writer = (xplayer_segment_writer_t *)calloc(1, sizeof(*writer));
    if (segment == NULL || writer == NULL) {
        free(segment);
        free(writer);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    segment->uri = xplayer_strdup(descriptor->uri);
    if (segment->uri == NULL) {
        free(segment);
        free(writer);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    segment->kind = descriptor->kind;
    segment->video_index = descriptor->video_index;
    segment->chunk_index = descriptor->chunk_index;
    segment->representation_index = descriptor->representation_index;
    segment->visit_epoch = descriptor->visit_epoch;
    segment->range_start = descriptor->range_start;
    segment->range_length = descriptor->range_length;
    segment->state = XPLAYER_SEGMENT_WRITING;

    pthread_mutex_lock(&store->mutex);
    if (store->shutdown) {
        pthread_mutex_unlock(&store->mutex);
        xplayer_segment_free(segment);
        free(writer);
        return XPLAYER_BRIDGE_CLOSED;
    }
    segment->sequence = store->next_sequence++;
    if (store->tail == NULL) {
        store->head = segment;
    } else {
        store->tail->next = segment;
    }
    store->tail = segment;
    store->reference_count++;
    writer->store = store;
    writer->segment = segment;
    pthread_cond_broadcast(&store->changed);
    pthread_mutex_unlock(&store->mutex);

    *out_writer = writer;
    return XPLAYER_BRIDGE_OK;
}

static int
xplayer_segment_reserve(xplayer_segment_t *segment, size_t required)
{
    size_t capacity;
    uint8_t *data;

    if (required <= segment->capacity) {
        return XPLAYER_BRIDGE_OK;
    }
    capacity = segment->capacity == 0 ? 4096 : segment->capacity;
    while (capacity < required) {
        if (capacity > SIZE_MAX / 2) {
            capacity = required;
            break;
        }
        capacity *= 2;
    }
    data = (uint8_t *)realloc(segment->data, capacity);
    if (data == NULL) {
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    segment->data = data;
    segment->capacity = capacity;
    return XPLAYER_BRIDGE_OK;
}

int
xplayer_segment_writer_append(xplayer_segment_writer_t *writer,
                              const uint8_t *data,
                              size_t length)
{
    xplayer_segment_store_t *store;
    xplayer_segment_t *segment;
    int result;

    if (writer == NULL || (data == NULL && length != 0)) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    store = writer->store;
    segment = writer->segment;
    pthread_mutex_lock(&store->mutex);
    if (store->shutdown) {
        result = XPLAYER_BRIDGE_CLOSED;
    } else if (segment->state != XPLAYER_SEGMENT_WRITING) {
        result = XPLAYER_BRIDGE_INVALID_STATE;
    } else if (length == 0) {
        result = XPLAYER_BRIDGE_OK;
    } else if (length > SIZE_MAX - segment->size
               || segment->size + length > (size_t)INT64_MAX
               || (segment->range_length >= 0
                   && segment->size + length > (size_t)segment->range_length)) {
        result = XPLAYER_BRIDGE_INVALID_ARGUMENT;
    } else {
        result = xplayer_segment_reserve(segment, segment->size + length);
        if (result == XPLAYER_BRIDGE_OK) {
            memcpy(segment->data + segment->size, data, length);
            segment->size += length;
            pthread_cond_broadcast(&store->changed);
        }
    }
    pthread_mutex_unlock(&store->mutex);
    return result;
}

int
xplayer_segment_writer_finish(xplayer_segment_writer_t *writer)
{
    xplayer_segment_store_t *store;
    xplayer_segment_t *segment;
    int result;

    if (writer == NULL) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    store = writer->store;
    segment = writer->segment;
    pthread_mutex_lock(&store->mutex);
    if (store->shutdown) {
        result = XPLAYER_BRIDGE_CLOSED;
    } else if (segment->state == XPLAYER_SEGMENT_COMPLETE) {
        result = XPLAYER_BRIDGE_OK;
    } else if (segment->state != XPLAYER_SEGMENT_WRITING) {
        result = XPLAYER_BRIDGE_INVALID_STATE;
    } else if (segment->range_length >= 0
               && segment->size != (size_t)segment->range_length) {
        segment->state = XPLAYER_SEGMENT_FAILED;
        segment->error_code = XPLAYER_BRIDGE_IO_ERROR;
        result = XPLAYER_BRIDGE_IO_ERROR;
        pthread_cond_broadcast(&store->changed);
    } else {
        segment->range_length = (int64_t)segment->size;
        segment->state = XPLAYER_SEGMENT_COMPLETE;
        result = XPLAYER_BRIDGE_OK;
        pthread_cond_broadcast(&store->changed);
    }
    pthread_mutex_unlock(&store->mutex);
    if (result != XPLAYER_BRIDGE_OK) {
        XPLAYER_BRIDGE_LOGE(
            "store writer finish kind=%d video=%d chunk=%d epoch=%" PRIu64
            " result=%s(%d)",
            segment->kind, segment->video_index, segment->chunk_index,
            segment->visit_epoch, xplayer_bridge_result_label(result), result);
    }
    return result;
}

static int
xplayer_segment_writer_terminal(xplayer_segment_writer_t *writer,
                                xplayer_segment_state_t state,
                                int error_code)
{
    xplayer_segment_store_t *store;
    xplayer_segment_t *segment;
    int result;
    int transitioned = 0;

    if (writer == NULL) {
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    store = writer->store;
    segment = writer->segment;
    pthread_mutex_lock(&store->mutex);
    if (segment->state == state) {
        result = XPLAYER_BRIDGE_OK;
    } else if (segment->state != XPLAYER_SEGMENT_WRITING) {
        result = XPLAYER_BRIDGE_INVALID_STATE;
    } else {
        segment->state = state;
        segment->error_code = error_code;
        result = XPLAYER_BRIDGE_OK;
        transitioned = 1;
        pthread_cond_broadcast(&store->changed);
    }
    pthread_mutex_unlock(&store->mutex);
    if (transitioned) {
        if (state == XPLAYER_SEGMENT_CANCELLED) {
            XPLAYER_BRIDGE_LOGI(
                "store writer terminal kind=%d video=%d chunk=%d epoch=%" PRIu64
                " result=%s(%d)",
                segment->kind, segment->video_index, segment->chunk_index,
                segment->visit_epoch,
                xplayer_bridge_result_label(XPLAYER_BRIDGE_CANCELLED),
                XPLAYER_BRIDGE_CANCELLED);
        } else {
            XPLAYER_BRIDGE_LOGE(
                "store writer terminal kind=%d video=%d chunk=%d epoch=%" PRIu64
                " result=%s(%d)",
                segment->kind, segment->video_index, segment->chunk_index,
                segment->visit_epoch, xplayer_bridge_result_label(error_code),
                error_code);
        }
    }
    return result;
}

int
xplayer_segment_writer_fail(xplayer_segment_writer_t *writer, int error_code)
{
    if (error_code >= 0) {
        error_code = XPLAYER_BRIDGE_IO_ERROR;
    }
    return xplayer_segment_writer_terminal(writer, XPLAYER_SEGMENT_FAILED,
                                           error_code);
}

int
xplayer_segment_writer_cancel(xplayer_segment_writer_t *writer)
{
    return xplayer_segment_writer_terminal(writer, XPLAYER_SEGMENT_CANCELLED,
                                           XPLAYER_BRIDGE_CANCELLED);
}

void
xplayer_segment_writer_release(xplayer_segment_writer_t *writer)
{
    if (writer == NULL) {
        return;
    }
    (void)xplayer_segment_writer_cancel(writer);
    xplayer_segment_store_release(writer->store);
    free(writer);
}

static int
xplayer_segment_contains(const xplayer_segment_t *segment, int64_t position)
{
    int64_t end;

    if (position < segment->range_start) {
        return 0;
    }
    if (segment->range_length >= 0) {
        if (xplayer_int64_add_overflow(segment->range_start,
                                       segment->range_length, &end)) {
            return 0;
        }
        return position < end;
    }
    if (segment->state == XPLAYER_SEGMENT_COMPLETE
        || segment->state == XPLAYER_SEGMENT_FAILED
        || segment->state == XPLAYER_SEGMENT_CANCELLED) {
        if (segment->size > (size_t)INT64_MAX
            || xplayer_int64_add_overflow(segment->range_start,
                                          (int64_t)segment->size, &end)) {
            return 0;
        }
        return position < end;
    }
    return 1;
}

/* Companion-audio requests follow video chunk boundaries, but AAC references
 * need not. Consecutive requests may overlap, so availability is part of the
 * matching priority and not merely the request sequence number. */
static int
xplayer_segment_has_byte(const xplayer_segment_t *segment, int64_t position)
{
    return position >= segment->range_start
        && (uint64_t)(position - segment->range_start)
           < (uint64_t)segment->size;
}

static xplayer_segment_t *
xplayer_segment_find_locked(xplayer_segment_store_t *store,
                            int32_t video_index, uint64_t visit_epoch,
                            const char *uri, int64_t position)
{
    xplayer_segment_t *current;
    xplayer_segment_t *match = NULL;
    int match_has_byte = 0;

    for (current = store->head; current != NULL; current = current->next) {
        int current_has_byte;

        if (current->video_index != video_index
            || (visit_epoch != 0 && current->visit_epoch != visit_epoch)
            || strcmp(current->uri, uri) != 0
            || !xplayer_segment_contains(current, position)) {
            continue;
        }
        current_has_byte = xplayer_segment_has_byte(current, position);
        if (match == NULL
            || (current_has_byte && !match_has_byte)
            || (current_has_byte == match_has_byte
                && current->sequence > match->sequence)) {
            match = current;
            match_has_byte = current_has_byte;
        }
    }
    return match;
}

int
xplayer_segment_store_open(xplayer_segment_store_t *store,
                           int32_t video_index,
                           uint64_t visit_epoch,
                           const char *uri,
                           int64_t position,
                           int64_t requested_length,
                           xplayer_segment_reader_t **out_reader,
                           int64_t *out_resolved_length)
{
    xplayer_segment_reader_t *reader;
    xplayer_segment_t *match = NULL;
    int64_t segment_end = -1;
    int64_t requested_end = -1;

    if (out_reader != NULL) {
        *out_reader = NULL;
    }
    if (out_resolved_length != NULL) {
        *out_resolved_length = -1;
    }
    if (store == NULL || uri == NULL || uri[0] == '\0' || position < 0
        || requested_length < -1 || out_reader == NULL
        || out_resolved_length == NULL) {
        XPLAYER_BRIDGE_LOGE(
            "store open video=%d epoch=%" PRIu64
            " position=%" PRId64 " length=%" PRId64 " result=%s(%d)",
            video_index, visit_epoch, position, requested_length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    if (requested_length >= 0
        && xplayer_int64_add_overflow(position, requested_length,
                                      &requested_end)) {
        XPLAYER_BRIDGE_LOGE(
            "store open video=%d epoch=%" PRIu64
            " position=%" PRId64 " length=%" PRId64 " result=%s(%d)",
            video_index, visit_epoch, position, requested_length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_INVALID_ARGUMENT),
            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    reader = (xplayer_segment_reader_t *)calloc(1, sizeof(*reader));
    if (reader == NULL) {
        XPLAYER_BRIDGE_LOGE(
            "store open video=%d epoch=%" PRIu64
            " position=%" PRId64 " length=%" PRId64 " result=%s(%d)",
            video_index, visit_epoch, position, requested_length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NO_MEMORY),
            XPLAYER_BRIDGE_NO_MEMORY);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }
    reader->uri = xplayer_strdup(uri);
    if (reader->uri == NULL) {
        free(reader);
        XPLAYER_BRIDGE_LOGE(
            "store open video=%d epoch=%" PRIu64
            " position=%" PRId64 " length=%" PRId64 " result=%s(%d)",
            video_index, visit_epoch, position, requested_length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_NO_MEMORY),
            XPLAYER_BRIDGE_NO_MEMORY);
        return XPLAYER_BRIDGE_NO_MEMORY;
    }

    pthread_mutex_lock(&store->mutex);
    if (store->shutdown) {
        pthread_mutex_unlock(&store->mutex);
        free(reader->uri);
        free(reader);
        XPLAYER_BRIDGE_LOGW(
            "store open video=%d epoch=%" PRIu64
            " position=%" PRId64 " length=%" PRId64 " result=%s(%d)",
            video_index, visit_epoch, position, requested_length,
            xplayer_bridge_result_label(XPLAYER_BRIDGE_CLOSED),
            XPLAYER_BRIDGE_CLOSED);
        return XPLAYER_BRIDGE_CLOSED;
    }
    match = xplayer_segment_find_locked(store, video_index, visit_epoch, uri,
                                        position);
    if (match != NULL && match->range_length >= 0) {
        if (xplayer_int64_add_overflow(match->range_start,
                                       match->range_length, &segment_end)) {
            pthread_mutex_unlock(&store->mutex);
            free(reader->uri);
            free(reader);
            XPLAYER_BRIDGE_LOGE(
                "store open video=%d epoch=%" PRIu64
                " position=%" PRId64 " length=%" PRId64
                " result=%s(%d)",
                video_index, visit_epoch, position, requested_length,
                xplayer_bridge_result_label(
                    XPLAYER_BRIDGE_INVALID_ARGUMENT),
                XPLAYER_BRIDGE_INVALID_ARGUMENT);
            return XPLAYER_BRIDGE_INVALID_ARGUMENT;
        }
    }
    reader->store = store;
    reader->segment = match;
    reader->video_index = video_index;
    reader->visit_epoch = visit_epoch;
    reader->position = position;
    if (requested_length >= 0) {
        reader->end_position = requested_end;
        *out_resolved_length = requested_length;
    } else if (segment_end >= 0) {
        reader->end_position = segment_end;
        *out_resolved_length = segment_end - position;
    } else {
        reader->end_position = -1;
        *out_resolved_length = -1;
    }
    store->reference_count++;
    pthread_mutex_unlock(&store->mutex);
    *out_reader = reader;
    XPLAYER_BRIDGE_LOGI(
        "store open video=%d epoch=%" PRIu64
        " position=%" PRId64 " length=%" PRId64
        " resolved=%" PRId64 " matched=%d result=%s(%d)",
        video_index, visit_epoch, position, requested_length,
        *out_resolved_length, match != NULL ? 1 : 0,
        xplayer_bridge_result_label(XPLAYER_BRIDGE_OK), XPLAYER_BRIDGE_OK);
    return XPLAYER_BRIDGE_OK;
}

int64_t
xplayer_segment_reader_read(xplayer_segment_reader_t *reader,
                            uint8_t *destination,
                            size_t capacity)
{
    xplayer_segment_store_t *store;
    xplayer_segment_t *segment;

    if (reader == NULL || (destination == NULL && capacity != 0)) {
        XPLAYER_BRIDGE_LOGE("store read result=%s(%d) reason=invalid_argument",
                            xplayer_bridge_result_label(
                                XPLAYER_BRIDGE_INVALID_ARGUMENT),
                            XPLAYER_BRIDGE_INVALID_ARGUMENT);
        return XPLAYER_BRIDGE_INVALID_ARGUMENT;
    }
    if (capacity == 0) {
        return 0;
    }
    store = reader->store;
    segment = reader->segment;
    pthread_mutex_lock(&store->mutex);
    for (;;) {
        int64_t relative_position;
        size_t available;

        if (store->shutdown) {
            xplayer_segment_reader_log_terminal_locked(
                reader, XPLAYER_BRIDGE_CLOSED);
            pthread_mutex_unlock(&store->mutex);
            return XPLAYER_BRIDGE_CLOSED;
        }
        if (reader->cancelled) {
            xplayer_segment_reader_log_terminal_locked(
                reader, XPLAYER_BRIDGE_CANCELLED);
            pthread_mutex_unlock(&store->mutex);
            return XPLAYER_BRIDGE_CANCELLED;
        }
        if (segment == NULL) {
            segment = xplayer_segment_find_locked(
                store, reader->video_index, reader->visit_epoch, reader->uri,
                reader->position);
            if (segment == NULL) {
                pthread_cond_wait(&store->changed, &store->mutex);
                continue;
            }
            reader->segment = segment;
            if (reader->end_position < 0 && segment->range_length >= 0) {
                int64_t segment_end;
                if (xplayer_int64_add_overflow(segment->range_start,
                                               segment->range_length,
                                               &segment_end)) {
                    xplayer_segment_reader_log_terminal_locked(
                        reader, XPLAYER_BRIDGE_INVALID_ARGUMENT);
                    pthread_mutex_unlock(&store->mutex);
                    return XPLAYER_BRIDGE_INVALID_ARGUMENT;
                }
                reader->end_position = segment_end;
            }
        }
        if (reader->end_position >= 0
            && reader->position >= reader->end_position) {
            xplayer_segment_reader_log_terminal_locked(
                reader, XPLAYER_BRIDGE_EOF);
            pthread_mutex_unlock(&store->mutex);
            return XPLAYER_BRIDGE_EOF;
        }
        relative_position = reader->position - segment->range_start;
        available = 0;
        if (relative_position >= 0
            && (uint64_t)relative_position < (uint64_t)segment->size) {
            available = segment->size - (size_t)relative_position;
        }
        if (reader->end_position >= 0 && available > 0) {
            int64_t remaining = reader->end_position - reader->position;
            if ((uint64_t)remaining < (uint64_t)available) {
                available = (size_t)remaining;
            }
        }
        if (available > capacity) {
            available = capacity;
        }
        if (available > 0) {
            memcpy(destination, segment->data + (size_t)relative_position,
                   available);
            reader->position += (int64_t)available;
            if ((uint64_t)available > UINT64_MAX - store->bytes_read) {
                store->bytes_read = UINT64_MAX;
            } else {
                store->bytes_read += (uint64_t)available;
            }
            if (segment->kind == XPLAYER_SEGMENT_MEDIA) {
                if ((uint64_t)available
                    > UINT64_MAX - store->media_bytes_read) {
                    store->media_bytes_read = UINT64_MAX;
                } else {
                    store->media_bytes_read += (uint64_t)available;
                }
                if (segment->video_index >= 0
                    && segment->video_index
                       < XPLAYER_SEGMENT_STORE_MAX_VIDEO_COUNT) {
                    uint64_t *video_bytes =
                        &store->media_bytes_read_by_video[
                            segment->video_index];
                    if ((uint64_t)available > UINT64_MAX - *video_bytes) {
                        *video_bytes = UINT64_MAX;
                    } else {
                        *video_bytes += (uint64_t)available;
                    }
                }
            }
            pthread_mutex_unlock(&store->mutex);
            return (int64_t)available;
        }
        {
            xplayer_segment_t *readable = xplayer_segment_find_locked(
                store, reader->video_index, reader->visit_epoch, reader->uri,
                reader->position);
            if (readable != NULL && readable != segment
                && xplayer_segment_has_byte(readable, reader->position)) {
                /* A segment can become the best overlap after open(). Rebind
                 * only before returning the next byte, never mid-read. */
                segment = readable;
                reader->segment = readable;
                continue;
            }
        }
        if (segment->state == XPLAYER_SEGMENT_COMPLETE) {
            if (reader->end_position >= 0
                && reader->position < reader->end_position) {
                /* Explicit Media3 ranges may merge adjacent init/index data. */
                reader->segment = NULL;
                segment = NULL;
                continue;
            }
            xplayer_segment_reader_log_terminal_locked(
                reader, XPLAYER_BRIDGE_EOF);
            pthread_mutex_unlock(&store->mutex);
            return XPLAYER_BRIDGE_EOF;
        }
        if (segment->state == XPLAYER_SEGMENT_FAILED) {
            int error_code = segment->error_code;
            int terminal_result = error_code < 0
                ? error_code : XPLAYER_BRIDGE_IO_ERROR;
            xplayer_segment_reader_log_terminal_locked(reader,
                                                        terminal_result);
            pthread_mutex_unlock(&store->mutex);
            return terminal_result;
        }
        if (segment->state == XPLAYER_SEGMENT_CANCELLED) {
            xplayer_segment_reader_log_terminal_locked(
                reader, XPLAYER_BRIDGE_CANCELLED);
            pthread_mutex_unlock(&store->mutex);
            return XPLAYER_BRIDGE_CANCELLED;
        }
        pthread_cond_wait(&store->changed, &store->mutex);
    }
}

void
xplayer_segment_reader_cancel(xplayer_segment_reader_t *reader)
{
    xplayer_segment_store_t *store;

    if (reader == NULL) {
        return;
    }
    store = reader->store;
    pthread_mutex_lock(&store->mutex);
    if (!reader->cancelled) {
        reader->cancelled = 1;
        xplayer_segment_reader_log_terminal_locked(
            reader, XPLAYER_BRIDGE_CANCELLED);
    }
    pthread_cond_broadcast(&store->changed);
    pthread_mutex_unlock(&store->mutex);
}

void
xplayer_segment_reader_close(xplayer_segment_reader_t *reader)
{
    if (reader == NULL) {
        return;
    }
    free(reader->uri);
    xplayer_segment_store_release(reader->store);
    free(reader);
}
