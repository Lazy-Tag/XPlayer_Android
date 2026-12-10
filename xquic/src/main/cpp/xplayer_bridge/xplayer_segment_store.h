#ifndef XPLAYER_SEGMENT_STORE_H
#define XPLAYER_SEGMENT_STORE_H

#include "xplayer_bridge_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xplayer_segment_writer_s xplayer_segment_writer_t;
typedef struct xplayer_segment_reader_s xplayer_segment_reader_t;

#define XPLAYER_SEGMENT_STORE_MAX_VIDEO_COUNT 64

typedef enum xplayer_segment_kind_e {
    XPLAYER_SEGMENT_MANIFEST = 0,
    XPLAYER_SEGMENT_INITIALIZATION = 1,
    XPLAYER_SEGMENT_MEDIA = 2,
    XPLAYER_SEGMENT_AUDIO_INITIALIZATION = 3,
    XPLAYER_SEGMENT_AUDIO_MEDIA = 4,
} xplayer_segment_kind_t;

typedef struct xplayer_segment_descriptor_s {
    size_t struct_size;
    xplayer_segment_kind_t kind;
    int32_t video_index;
    int32_t chunk_index;
    int32_t representation_index;
    int32_t reserved;
    uint64_t visit_epoch;
    const char *uri;
    int64_t range_start;
    /* -1 means unknown until the writer finishes. */
    int64_t range_length;
} xplayer_segment_descriptor_t;

typedef struct xplayer_segment_store_stats_s {
    size_t struct_size;
    uint64_t bytes_read;
    uint64_t media_bytes_read;
    uint64_t media_bytes_read_by_video[
        XPLAYER_SEGMENT_STORE_MAX_VIDEO_COUNT];
} xplayer_segment_store_stats_t;

XPLAYER_BRIDGE_EXPORT xplayer_segment_store_t *
xplayer_segment_store_create(void);

XPLAYER_BRIDGE_EXPORT void
xplayer_segment_store_retain(xplayer_segment_store_t *store);

XPLAYER_BRIDGE_EXPORT void
xplayer_segment_store_release(xplayer_segment_store_t *store);

/* Wakes all blocked readers and rejects subsequent begin/open/append calls. */
XPLAYER_BRIDGE_EXPORT void
xplayer_segment_store_shutdown(xplayer_segment_store_t *store);

XPLAYER_BRIDGE_EXPORT int
xplayer_segment_store_get_stats(xplayer_segment_store_t *store,
                                xplayer_segment_store_stats_t *out_stats);

/*
 * Producer API. Descriptor strings are copied before begin() returns;
 * video_index must be non-negative and visit_epoch must be positive.
 */
XPLAYER_BRIDGE_EXPORT int
xplayer_segment_store_begin(xplayer_segment_store_t *store,
                            const xplayer_segment_descriptor_t *descriptor,
                            xplayer_segment_writer_t **out_writer);

XPLAYER_BRIDGE_EXPORT int
xplayer_segment_writer_append(xplayer_segment_writer_t *writer,
                              const uint8_t *data,
                              size_t length);

XPLAYER_BRIDGE_EXPORT int
xplayer_segment_writer_finish(xplayer_segment_writer_t *writer);

XPLAYER_BRIDGE_EXPORT int
xplayer_segment_writer_fail(xplayer_segment_writer_t *writer, int error_code);

XPLAYER_BRIDGE_EXPORT int
xplayer_segment_writer_cancel(xplayer_segment_writer_t *writer);

/* Releases the writer handle; it does not implicitly mark success. */
XPLAYER_BRIDGE_EXPORT void
xplayer_segment_writer_release(xplayer_segment_writer_t *writer);

/*
 * Consumer API. position is the absolute byte position in uri. visit_epoch=0
 * selects the newest matching generation. requested_length=-1 reads through
 * the selected segment's eventual end. An explicit range may span adjacent
 * published segments (for Media3's merged init/index DataSpec). If the first
 * descriptor has not been published yet, open still creates a cancellable
 * reader and read() waits for begin(). No network or filesystem fallback is
 * attempted.
 */
XPLAYER_BRIDGE_EXPORT int
xplayer_segment_store_open(xplayer_segment_store_t *store,
                           int32_t video_index,
                           uint64_t visit_epoch,
                           const char *uri,
                           int64_t position,
                           int64_t requested_length,
                           xplayer_segment_reader_t **out_reader,
                           int64_t *out_resolved_length);

/*
 * Blocks until a matching descriptor plus at least one byte, terminal state,
 * reader cancellation, or store shutdown. Returns a positive byte count,
 * XPLAYER_BRIDGE_EOF, or another negative result.
 */
XPLAYER_BRIDGE_EXPORT int64_t
xplayer_segment_reader_read(xplayer_segment_reader_t *reader,
                            uint8_t *destination,
                            size_t capacity);

/* May be called concurrently with read() to wake it with CANCELLED. */
XPLAYER_BRIDGE_EXPORT void
xplayer_segment_reader_cancel(xplayer_segment_reader_t *reader);

XPLAYER_BRIDGE_EXPORT void
xplayer_segment_reader_close(xplayer_segment_reader_t *reader);

#ifdef __cplusplus
}
#endif

#endif /* XPLAYER_SEGMENT_STORE_H */
