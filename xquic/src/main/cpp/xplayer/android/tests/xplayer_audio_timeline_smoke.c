#include "xqc_mp4_index.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void
put_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void
free_ranges(xqc_video_range_t *ranges)
{
    for (size_t i = 0; i < ranges->count; ++i) free(ranges->chunks[i]);
    free(ranges->chunks);
    free(ranges->start_time_us);
    free(ranges->end_time_us);
    memset(ranges, 0, sizeof(*ranges));
}

int
main(void)
{
    /* version/flags, reference id, timescale, earliest, first offset,
     * reserved/count, and three 12-byte direct references. */
    uint8_t sidx[68] = {0};
    put_u32(sidx, sizeof(sidx));
    memcpy(sidx + 4, "sidx", 4);
    put_u32(sidx + 12, 1);
    put_u32(sidx + 16, 48000);
    put_u32(sidx + 20, 0);
    put_u32(sidx + 24, 0);
    sidx[30] = 0;
    sidx[31] = 3;
    const uint32_t durations[] = {96256, 96256, 93440};
    for (size_t i = 0; i < 3; ++i) {
        size_t offset = 32 + i * 12;
        put_u32(sidx + offset, 100 + (uint32_t)i);
        put_u32(sidx + offset + 4, durations[i]);
        put_u32(sidx + offset + 8, 0x90000000u);
    }

    xqc_video_range_t audio = {0};
    assert(xqc_parse_index_chunk(999, sidx, sizeof(sidx), &audio) == 0);
    assert(audio.count == 3);
    assert(strcmp(audio.chunks[0], "bytes=1000-1099") == 0);
    assert(strcmp(audio.chunks[1], "bytes=1100-1200") == 0);
    assert(audio.start_time_us[0] == 0);
    assert(audio.end_time_us[0] == 2005334);
    assert(audio.start_time_us[1] == 2005333);
    assert(audio.end_time_us[1] == 4010667);

    uint64_t video_starts[] = {0, 2000000, 4000000};
    uint64_t video_ends[] = {2000000, 4000000, 6000000};
    xqc_video_range_t video = {
        .count = 3,
        .start_time_us = video_starts,
        .end_time_us = video_ends,
    };
    size_t first = 99;
    size_t last = 99;
    assert(xqc_media_range_overlap_span(&video, 0, &audio,
                                        &first, &last) == 1);
    assert(first == 0 && last == 0);
    assert(xqc_media_range_overlap_span(&video, 1, &audio,
                                        &first, &last) == 1);
    assert(first == 0 && last == 1);
    assert(xqc_media_range_overlap_span(&video, 2, &audio,
                                        &first, &last) == 1);
    assert(first == 1 && last == 2);

    free_ranges(&audio);
    return 0;
}
