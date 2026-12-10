#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "xplayer_bridge/xplayer_segment_store.h"

#define XPLAYER_TEST_PRIVATE_URI \
    "https://diagnostic-user:diagnostic-password@example.test/v.mp4" \
    "?token=diagnostic-secret"

typedef struct xplayer_read_job_s {
    xplayer_segment_reader_t *reader;
    int64_t result;
    uint8_t bytes[8];
} xplayer_read_job_t;

static void *
xplayer_read_worker(void *opaque)
{
    xplayer_read_job_t *job = (xplayer_read_job_t *)opaque;
    job->result = xplayer_segment_reader_read(job->reader, job->bytes,
                                              sizeof(job->bytes));
    return NULL;
}

static xplayer_segment_writer_t *
xplayer_begin_segment(xplayer_segment_store_t *store, int64_t start,
                      int64_t length, uint64_t epoch)
{
    xplayer_segment_descriptor_t descriptor = {
        .struct_size = sizeof(descriptor),
        .kind = XPLAYER_SEGMENT_MEDIA,
        .video_index = 0,
        .chunk_index = (int32_t)start,
        .representation_index = 1,
        .visit_epoch = epoch,
        .uri = XPLAYER_TEST_PRIVATE_URI,
        .range_start = start,
        .range_length = length,
    };
    xplayer_segment_writer_t *writer = NULL;

    assert(xplayer_segment_store_begin(store, &descriptor, &writer)
           == XPLAYER_BRIDGE_OK);
    assert(writer != NULL);
    return writer;
}

int
main(void)
{
    xplayer_segment_store_t *store = xplayer_segment_store_create();
    xplayer_segment_reader_t *reader = NULL;
    xplayer_segment_writer_t *writer;
    int64_t resolved = -2;
    pthread_t thread;
    xplayer_read_job_t job = {0};

    assert(store != NULL);

    /* Producer descriptors cannot create an ambiguous or overflowing range. */
    xplayer_segment_descriptor_t invalid_descriptor = {
        .struct_size = sizeof(invalid_descriptor),
        .kind = XPLAYER_SEGMENT_MEDIA,
        .video_index = 0,
        .chunk_index = 0,
        .representation_index = 0,
        .visit_epoch = 0,
        .uri = "https://example.test/invalid.mp4",
        .range_start = 0,
        .range_length = 1,
    };
    assert(xplayer_segment_store_begin(store, &invalid_descriptor, &writer)
           == XPLAYER_BRIDGE_INVALID_ARGUMENT);
    invalid_descriptor.visit_epoch = 1;
    invalid_descriptor.range_start = INT64_MAX;
    assert(xplayer_segment_store_begin(store, &invalid_descriptor, &writer)
           == XPLAYER_BRIDGE_INVALID_ARGUMENT);

    /* An early Media3 open waits in read(), not with transient NOT_FOUND. */
    assert(xplayer_segment_store_open(store, 0, 7,
        XPLAYER_TEST_PRIVATE_URI, 10, 3, &reader, &resolved)
        == XPLAYER_BRIDGE_OK);
    assert(reader != NULL && resolved == 3);
    job.reader = reader;
    assert(pthread_create(&thread, NULL, xplayer_read_worker, &job) == 0);
    writer = xplayer_begin_segment(store, 10, 3, 7);
    assert(xplayer_segment_writer_append(writer, (const uint8_t *)"abc", 3)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_finish(writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(writer);
    assert(pthread_join(thread, NULL) == 0);
    assert(job.result == 3 && memcmp(job.bytes, "abc", 3) == 0);
    assert(xplayer_segment_reader_read(reader, job.bytes, sizeof(job.bytes))
           == XPLAYER_BRIDGE_EOF);
    xplayer_segment_reader_close(reader);

    /* [10,13) does not capture 13; the adjacent [13,15) descriptor does. */
    writer = xplayer_begin_segment(store, 13, 2, 7);
    assert(xplayer_segment_writer_append(writer, (const uint8_t *)"de", 2)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_finish(writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(writer);
    assert(xplayer_segment_store_open(store, 0, 7,
        XPLAYER_TEST_PRIVATE_URI, 13, 2, &reader, &resolved)
        == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_reader_read(reader, job.bytes, sizeof(job.bytes))
           == 2);
    assert(memcmp(job.bytes, "de", 2) == 0);
    xplayer_segment_reader_close(reader);

    /* Consecutive companion-audio ranges can overlap. Prefer bytes already
     * available in the older request instead of waiting for a newer stream. */
    writer = xplayer_begin_segment(store, 100, 4, 7);
    assert(xplayer_segment_writer_append(writer, (const uint8_t *)"abcd", 4)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_writer_finish(writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(writer);
    writer = xplayer_begin_segment(store, 102, 4, 7);
    assert(xplayer_segment_store_open(store, 0, 7,
        XPLAYER_TEST_PRIVATE_URI, 102, 2, &reader, &resolved)
        == XPLAYER_BRIDGE_OK);
    assert(resolved == 2);
    assert(xplayer_segment_writer_append(writer, (const uint8_t *)"WX", 2)
           == XPLAYER_BRIDGE_OK);
    assert(xplayer_segment_reader_read(reader, job.bytes, sizeof(job.bytes))
           == 2);
    assert(memcmp(job.bytes, "cd", 2) == 0);
    xplayer_segment_reader_close(reader);
    assert(xplayer_segment_writer_cancel(writer) == XPLAYER_BRIDGE_OK);
    xplayer_segment_writer_release(writer);

    /* Media3 may merge adjacent initialization and index ranges. */
    assert(xplayer_segment_store_open(store, 0, 7,
        XPLAYER_TEST_PRIVATE_URI, 10, 5, &reader, &resolved)
        == XPLAYER_BRIDGE_OK);
    assert(resolved == 5);
    assert(xplayer_segment_reader_read(reader, job.bytes, sizeof(job.bytes))
           == 3);
    assert(memcmp(job.bytes, "abc", 3) == 0);
    assert(xplayer_segment_reader_read(reader, job.bytes, sizeof(job.bytes))
           == 2);
    assert(memcmp(job.bytes, "de", 2) == 0);
    assert(xplayer_segment_reader_read(reader, job.bytes, sizeof(job.bytes))
           == XPLAYER_BRIDGE_EOF);
    xplayer_segment_reader_close(reader);

    /* DataSource close wakes a reader whose descriptor is not published. */
    assert(xplayer_segment_store_open(store, 0, 8,
        XPLAYER_TEST_PRIVATE_URI, 30, -1, &reader, &resolved)
        == XPLAYER_BRIDGE_OK);
    memset(&job, 0, sizeof(job));
    job.reader = reader;
    assert(pthread_create(&thread, NULL, xplayer_read_worker, &job) == 0);
    xplayer_segment_reader_cancel(reader);
    assert(pthread_join(thread, NULL) == 0);
    assert(job.result == XPLAYER_BRIDGE_CANCELLED);
    xplayer_segment_reader_close(reader);

    /* Session stop broadcasts shutdown to every outstanding reader. */
    assert(xplayer_segment_store_open(store, 0, 9,
        XPLAYER_TEST_PRIVATE_URI, 40, -1, &reader, &resolved)
        == XPLAYER_BRIDGE_OK);
    memset(&job, 0, sizeof(job));
    job.reader = reader;
    assert(pthread_create(&thread, NULL, xplayer_read_worker, &job) == 0);
    xplayer_segment_store_shutdown(store);
    assert(pthread_join(thread, NULL) == 0);
    assert(job.result == XPLAYER_BRIDGE_CLOSED);
    xplayer_segment_reader_close(reader);
    xplayer_segment_store_release(store);
    return 0;
}
