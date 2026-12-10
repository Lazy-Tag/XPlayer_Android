#include "xqc_mp4_frag.h"
#include "xqc_video_ctx.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;
static int g_verbose = 0;

static void
test_print_case(const char *name)
{
    if (g_verbose) {
        printf("\n[CASE] %s\n", name);
    }
}

static void
test_fail(const char *name, const char *expr, double got, double expected,
          double tol)
{
    fprintf(stderr, "[FAIL] %s: %s got=%.9f expected=%.9f tol=%.9f\n",
            name, expr, got, expected, tol);
    g_failures++;
}

static void
test_check_near(const char *name, double got, double expected, double tol,
                const char *expr)
{
    if (!isfinite(got) || fabs(got - expected) > tol) {
        test_fail(name, expr, got, expected, tol);
    }
}

static xqc_chunk_t *
test_make_chunk(void)
{
    xqc_chunk_t *chunk = calloc(1, sizeof(*chunk));
    if (!chunk) return NULL;

    xqc_chunk_info_t *info = calloc(1, sizeof(*info));
    if (!info) {
        free(chunk);
        return NULL;
    }

    info->frame_count = 2;
    info->duration = 1.0;
    info->frames = calloc(info->frame_count, sizeof(*info->frames));
    if (!info->frames) {
        free(info);
        free(chunk);
        return NULL;
    }

    info->frames[0].start = 0.0;
    info->frames[0].dur = 0.5;
    info->frames[0].bytes = 500;
    info->frames[1].start = 0.5;
    info->frames[1].dur = 0.5;
    info->frames[1].bytes = 500;

    chunk->chunk_info = info;
    chunk->request_size = 1000;
    atomic_store_explicit(&chunk->state, XQC_CHUNK_INFLIGHT,
                          memory_order_release);
    return chunk;
}

static int
test_init_video(xqc_video_ctx_t *video, int chunk_count)
{
    memset(video, 0, sizeof(*video));
    video->chunk_count = chunk_count;
    video->consumed_index = -1;
    video->chunks = calloc((size_t)chunk_count, sizeof(*video->chunks));
    if (!video->chunks) return -1;

    for (int i = 0; i < chunk_count; ++i) {
        video->chunks[i] = test_make_chunk();
        if (!video->chunks[i]) return -1;
    }
    return 0;
}

static void
test_set_chunk_buffer(xqc_video_ctx_t *video, int chunk_idx, double seconds,
                      xqc_chunk_state_t state)
{
    if (!video || !video->chunks
        || chunk_idx < 0 || chunk_idx >= video->chunk_count) {
        return;
    }

    xqc_chunk_t *chunk = video->chunks[chunk_idx];
    if (!chunk || !chunk->chunk_info) return;

    chunk->chunk_info->buffered_time = seconds;
    chunk->recv_size = (size_t)(seconds * 1000.0 + 0.5);
    atomic_store_explicit(&chunk->state, state, memory_order_release);
}

static void
test_free_video(xqc_video_ctx_t *video)
{
    if (!video || !video->chunks) return;

    for (int i = 0; i < video->chunk_count; ++i) {
        xqc_chunk_t *chunk = video->chunks[i];
        if (!chunk) continue;
        if (chunk->chunk_info) {
            free(chunk->chunk_info->frames);
            free(chunk->chunk_info);
        }
        free(chunk);
    }
    free(video->chunks);
    video->chunks = NULL;
}

static void
test_video_ts_waits_for_gap(void)
{
    const char *name = "video_ts_waits_for_gap";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 3) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    video.chunks[1]->recv_size = 1000;
    (void)xqc_video_update(&video, 1);

    test_check_near(name, video.chunks[1]->chunk_info->buffered_time,
                    1.0, 1e-9, "chunk 1 fully buffered");
    test_check_near(name, video.video_ts, 0.0, 1e-9,
                    "video_ts does not jump over missing chunk 0");
    test_check_near(name, video.buffered_time, 0.0, 1e-9,
                    "buffered_time is zero before the gap is filled");

    test_free_video(&video);
}

static void
test_video_ts_advances_after_gap_filled(void)
{
    const char *name = "video_ts_advances_after_gap_filled";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 3) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    video.chunks[1]->recv_size = 1000;
    (void)xqc_video_update(&video, 1);
    video.chunks[0]->recv_size = 500;
    (void)xqc_video_update(&video, 0);

    test_check_near(name, video.video_ts, 0.5, 1e-9,
                    "partial chunk 0 exposes only its contiguous frames");
    test_check_near(name, video.buffered_time, 0.5, 1e-9,
                    "buffered_time follows video_ts - played_ts");

    video.chunks[0]->recv_size = 1000;
    (void)xqc_video_update(&video, 0);

    test_check_near(name, video.video_ts, 2.0, 1e-9,
                    "video_ts advances through already buffered chunk 1");
    test_check_near(name, video.buffered_time, 2.0, 1e-9,
                    "buffered_time covers chunks 0 and 1");

    test_free_video(&video);
}

static void
test_video_ts_stops_before_middle_gap(void)
{
    const char *name = "video_ts_stops_before_middle_gap";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 3) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    video.chunks[2]->recv_size = 1000;
    (void)xqc_video_update(&video, 2);
    video.chunks[0]->recv_size = 1000;
    (void)xqc_video_update(&video, 0);

    test_check_near(name, video.video_ts, 1.0, 1e-9,
                    "video_ts stops before missing chunk 1");
    test_check_near(name, video.buffered_time, 1.0, 1e-9,
                    "buffered_time includes only chunk 0");

    test_free_video(&video);
}

static void
test_refresh_skips_freed_consumed_chunk(void)
{
    const char *name = "refresh_skips_freed_consumed_chunk";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 2) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    test_set_chunk_buffer(&video, 1, 0.5, XQC_CHUNK_INIT_FINISH);
    free(video.chunks[0]->chunk_info->frames);
    free(video.chunks[0]->chunk_info);
    free(video.chunks[0]);
    video.chunks[0] = NULL;
    video.consumed_index = 0;
    video.played_ts = 0.8;

    (void)xqc_video_refresh_buffered_time(&video, 1.0);

    test_check_near(name, video.video_ts, 1.5, 1e-9,
                    "freed consumed chunk does not break continuity");
    test_check_near(name, video.buffered_time, 0.7, 1e-9,
                    "buffered_time starts from played_ts");

    test_free_video(&video);
}

static void
test_downloaded_state_counts_as_full_chunk(void)
{
    const char *name = "downloaded_state_counts_as_full_chunk";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 2) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    test_set_chunk_buffer(&video, 0, 0.25, XQC_CHUNK_DOWNLOADED);
    test_set_chunk_buffer(&video, 1, 1.0, XQC_CHUNK_INIT_FINISH);

    (void)xqc_video_refresh_buffered_time(&video, 1.0);

    test_check_near(name, video.video_ts, 2.0, 1e-9,
                    "downloaded chunk is treated as full duration");
    test_check_near(name, video.buffered_time, 2.0, 1e-9,
                    "buffered_time includes full downloaded chunk");

    test_free_video(&video);
}

static void
test_refresh_after_played_beyond_tail(void)
{
    const char *name = "refresh_after_played_beyond_tail";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 2) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    video.played_ts = 2.2;
    video.video_ts = 2.5;
    video.buffered_time = 0.3;

    (void)xqc_video_refresh_buffered_time(&video, 1.0);

    test_check_near(name, video.video_ts, 2.2, 1e-9,
                    "video_ts is clamped to played_ts after the last chunk");
    test_check_near(name, video.buffered_time, 0.0, 1e-9,
                    "buffered_time is zero beyond the tail");

    test_free_video(&video);
}

static void
test_refresh_without_chunk_array_fallback(void)
{
    const char *name = "refresh_without_chunk_array_fallback";
    test_print_case(name);

    xqc_video_ctx_t video;
    memset(&video, 0, sizeof(video));
    video.played_ts = 4.0;
    video.video_ts = 4.5;
    video.buffered_time = 1.25;

    (void)xqc_video_refresh_buffered_time(&video, 1.0);

    test_check_near(name, video.video_ts, 5.25, 1e-9,
                    "fallback preserves explicit buffered_time");
    test_check_near(name, video.buffered_time, 1.25, 1e-9,
                    "fallback keeps buffered_time");
}

static void
test_refresh_after_playback_progress(void)
{
    const char *name = "refresh_after_playback_progress";
    test_print_case(name);

    xqc_video_ctx_t video;
    if (test_init_video(&video, 2) < 0) {
        fprintf(stderr, "[FAIL] %s: init video failed\n", name);
        g_failures++;
        return;
    }

    video.chunks[0]->recv_size = 1000;
    video.chunks[1]->recv_size = 1000;
    (void)xqc_video_update(&video, 0);
    (void)xqc_video_update(&video, 1);

    video.played_ts = 1.2;
    video.consumed_index = 1;
    (void)xqc_video_refresh_buffered_time(&video, 1.0);

    test_check_near(name, video.video_ts, 2.0, 1e-9,
                    "video_ts stays at contiguous playable end");
    test_check_near(name, video.buffered_time, 0.8, 1e-9,
                    "buffered_time shrinks as played_ts advances");

    test_free_video(&video);
}

int
main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--verbose") == 0
            || strcmp(argv[i], "-v") == 0) {
            g_verbose = 1;
        }
    }

    test_video_ts_waits_for_gap();
    test_video_ts_advances_after_gap_filled();
    test_video_ts_stops_before_middle_gap();
    test_refresh_skips_freed_consumed_chunk();
    test_downloaded_state_counts_as_full_chunk();
    test_refresh_after_played_beyond_tail();
    test_refresh_without_chunk_array_fallback();
    test_refresh_after_playback_progress();

    if (g_failures) {
        fprintf(stderr, "[RESULT] FAIL failures=%d\n", g_failures);
        return 1;
    }

    printf("[RESULT] PASS video_ctx_unit_test\n");
    return 0;
}
