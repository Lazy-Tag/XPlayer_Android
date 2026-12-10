#include "xplayer_segment_store.h"
#include "xplayer_android_transfer_policy.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

static void
publish(xplayer_segment_store_t *store, int video_index, uint64_t epoch,
        const char *uri, const char *body)
{
    xplayer_segment_descriptor_t descriptor;
    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.struct_size = sizeof(descriptor);
    descriptor.kind = XPLAYER_SEGMENT_MANIFEST;
    descriptor.video_index = video_index;
    descriptor.chunk_index = -1;
    descriptor.representation_index = -1;
    descriptor.visit_epoch = epoch;
    descriptor.uri = uri;
    descriptor.range_start = 0;
    descriptor.range_length = (int64_t)strlen(body);

    xplayer_segment_writer_t *writer = NULL;
    assert(xplayer_segment_store_begin(store, &descriptor, &writer)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_append(
               writer, (const uint8_t *)body, strlen(body))
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_finish(writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(writer);
}

static void
publish_cancelled(xplayer_segment_store_t *store, int video_index,
                  uint64_t epoch, const char *uri, const char *partial)
{
    xplayer_segment_descriptor_t descriptor;
    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.struct_size = sizeof(descriptor);
    descriptor.kind = XPLAYER_SEGMENT_MANIFEST;
    descriptor.video_index = video_index;
    descriptor.chunk_index = -1;
    descriptor.representation_index = -1;
    descriptor.visit_epoch = epoch;
    descriptor.uri = uri;
    descriptor.range_start = 0;
    descriptor.range_length = (int64_t)strlen(partial);

    xplayer_segment_writer_t *writer = NULL;
    assert(xplayer_segment_store_begin(store, &descriptor, &writer)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_append(
               writer, (const uint8_t *)partial, strlen(partial))
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_cancel(writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(writer);
}

typedef struct reader_task_s {
    xplayer_segment_reader_t *reader;
    pthread_mutex_t lock;
    pthread_cond_t ready_cond;
    int ready;
    _Atomic int done;
    uint8_t bytes[64];
    int64_t count;
} reader_task_t;

static void *
read_waiter(void *opaque)
{
    reader_task_t *task = (reader_task_t *)opaque;
    pthread_mutex_lock(&task->lock);
    task->ready = 1;
    pthread_cond_signal(&task->ready_cond);
    pthread_mutex_unlock(&task->lock);
    task->count = xplayer_segment_reader_read(
        task->reader, task->bytes, sizeof(task->bytes));
    atomic_store_explicit(&task->done, 1, memory_order_release);
    return NULL;
}

int
main(void)
{
    static const char mpd_a[] = "<MPD id=\"A\"/>";
    static const char mpd_b[] = "<MPD id=\"B\"/>";
    static const char uri_a[] = "https://example.test/a/manifest.mpd";
    static const char uri_b[] = "https://example.test/b/manifest.mpd";

    xplayer_segment_store_t *store = xplayer_segment_store_create();
    assert(store != NULL);
    publish(store, 0, 1, uri_a, mpd_a);
    publish(store, 1, 1, uri_b, mpd_b);
    /* Navigation/seek republishes only source B under B's new visit. */
    publish(store, 1, 2, uri_b, mpd_b);

    xplayer_segment_reader_t *reader = NULL;
    int64_t resolved = -1;
    assert(xplayer_segment_store_open(store, 1, 2, uri_b, 0, -1,
                                      &reader, &resolved)
           == XPLAYER_BRIDGE_OK);
    assert(resolved == (int64_t)strlen(mpd_b));
    uint8_t bytes[64] = {0};
    int64_t count = xplayer_segment_reader_read(reader, bytes, sizeof(bytes));
    assert(count == (int64_t)strlen(mpd_b));
    assert(memcmp(bytes, mpd_b, strlen(mpd_b)) == 0);
    assert(xplayer_segment_reader_read(reader, bytes, sizeof(bytes))
           == XPLAYER_BRIDGE_EOF);
    xplayer_segment_reader_close(reader);

    /* The provider's all-kind reuse policy prevents cross-source aliases and
     * prevents a cancelled body from becoming the latest new-visit entry. */
    assert(!xpa_transfer_should_republish(0, 1, 0, 0, 0));
    assert(!xpa_transfer_should_republish(1, 1, 1, 1, 0));
    assert(!xpa_transfer_should_republish(1, 1, 1, 0,
                                          XPLAYER_BRIDGE_IO_ERROR));
    assert(xpa_transfer_should_republish(1, 1, 0, 0, 0));
    assert(xpa_transfer_should_republish(1, 1, 1, 0, 0));

    publish_cancelled(store, 1, 2, uri_b, "<MPD id=\"STALE\"");
    assert(xplayer_segment_store_open(store, 1, 3, uri_b, 0, -1,
                                      &reader, &resolved)
           == XPLAYER_BRIDGE_OK);
    reader_task_t task;
    memset(&task, 0, sizeof(task));
    task.reader = reader;
    assert(pthread_mutex_init(&task.lock, NULL) == 0);
    assert(pthread_cond_init(&task.ready_cond, NULL) == 0);
    atomic_init(&task.done, 0);
    pthread_t reader_tid;
    assert(pthread_create(&reader_tid, NULL, read_waiter, &task) == 0);
    pthread_mutex_lock(&task.lock);
    while (!task.ready) pthread_cond_wait(&task.ready_cond, &task.lock);
    pthread_mutex_unlock(&task.lock);
    assert(!atomic_load_explicit(&task.done, memory_order_acquire));
    publish(store, 1, 3, uri_b, mpd_b);
    assert(pthread_join(reader_tid, NULL) == 0);
    assert(task.count == (int64_t)strlen(mpd_b));
    assert(memcmp(task.bytes, mpd_b, strlen(mpd_b)) == 0);
    xplayer_segment_reader_close(reader);
    pthread_cond_destroy(&task.ready_cond);
    pthread_mutex_destroy(&task.lock);

    static const char media_uri[] = "https://example.test/b/chunk-0.m4s";
    static const uint8_t media_body[] = { 1, 2, 3, 4, 5 };
    xplayer_segment_descriptor_t media_descriptor;
    memset(&media_descriptor, 0, sizeof(media_descriptor));
    media_descriptor.struct_size = sizeof(media_descriptor);
    media_descriptor.kind = XPLAYER_SEGMENT_MEDIA;
    media_descriptor.video_index = 1;
    media_descriptor.chunk_index = 0;
    media_descriptor.representation_index = 0;
    media_descriptor.visit_epoch = 3;
    media_descriptor.uri = media_uri;
    media_descriptor.range_start = 0;
    media_descriptor.range_length = sizeof(media_body);
    xplayer_segment_writer_t *media_writer = NULL;
    assert(xplayer_segment_store_begin(store, &media_descriptor,
                                       &media_writer)
           == XPLAYER_BRIDGE_OK);
    /* Production calls writer_append from every on_response_body callback.
     * A Media3 reader must see each append before response completion/FIN. */
    assert(xplayer_segment_store_open(store, 1, 3, media_uri, 0, -1,
                                      &reader, &resolved)
           == XPLAYER_BRIDGE_OK);
    assert(resolved == (int64_t)sizeof(media_body));
    assert(xplayer_segment_writer_append(media_writer, media_body, 2)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_reader_read(reader, bytes, 2) == 2);
    assert(memcmp(bytes, media_body, 2) == 0);
    assert(xplayer_segment_writer_append(media_writer, media_body + 2,
                                         sizeof(media_body) - 2)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_reader_read(reader, bytes,
                                       sizeof(media_body) - 2)
           == (int64_t)sizeof(media_body) - 2);
    assert(memcmp(bytes, media_body + 2, sizeof(media_body) - 2) == 0);
    assert(xplayer_segment_writer_finish(media_writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(media_writer);
    assert(xplayer_segment_reader_read(reader, bytes, sizeof(bytes))
           == XPLAYER_BRIDGE_EOF);
    xplayer_segment_reader_close(reader);
    xplayer_segment_store_stats_t stats = { .struct_size = sizeof(stats) };
    assert(xplayer_segment_store_get_stats(store, &stats)
           == XPLAYER_BRIDGE_OK);
    assert(stats.media_bytes_read == sizeof(media_body));
    assert(stats.media_bytes_read_by_video[1] == sizeof(media_body));
    assert(stats.media_bytes_read_by_video[0] == 0);
    assert(stats.media_bytes_read_by_video[2] == 0);
    assert(stats.bytes_read >= stats.media_bytes_read);

    /* Audio is readable by Media3 but is intentionally excluded from every
     * video-consumption counter used by QoE, waste, and ABR telemetry. */
    static const char audio_uri[] = "https://example.test/b/a0_128k.mp4";
    static const uint8_t audio_body[] = { 9, 8, 7 };
    xplayer_segment_descriptor_t audio_descriptor;
    memset(&audio_descriptor, 0, sizeof(audio_descriptor));
    audio_descriptor.struct_size = sizeof(audio_descriptor);
    audio_descriptor.kind = XPLAYER_SEGMENT_AUDIO_MEDIA;
    audio_descriptor.video_index = 1;
    audio_descriptor.chunk_index = 0;
    audio_descriptor.representation_index = 0;
    audio_descriptor.visit_epoch = 3;
    audio_descriptor.uri = audio_uri;
    audio_descriptor.range_start = 1000;
    audio_descriptor.range_length = sizeof(audio_body);
    xplayer_segment_writer_t *audio_writer = NULL;
    assert(xplayer_segment_store_begin(store, &audio_descriptor,
                                       &audio_writer)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_append(audio_writer, audio_body,
                                         sizeof(audio_body))
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_finish(audio_writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(audio_writer);
    assert(xplayer_segment_store_open(store, 1, 3, audio_uri, 1000,
                                      sizeof(audio_body), &reader, &resolved)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_reader_read(reader, bytes, sizeof(bytes))
           == (int64_t)sizeof(audio_body));
    assert(memcmp(bytes, audio_body, sizeof(audio_body)) == 0);
    xplayer_segment_reader_close(reader);
    uint64_t bytes_read_before_audio = stats.bytes_read;
    assert(xplayer_segment_store_get_stats(store, &stats)
           == XPLAYER_BRIDGE_OK);
    assert(stats.bytes_read == bytes_read_before_audio + sizeof(audio_body));
    assert(stats.media_bytes_read == sizeof(media_body));
    assert(stats.media_bytes_read_by_video[1] == sizeof(media_body));

    xplayer_segment_store_release(store);
    return 0;
}
