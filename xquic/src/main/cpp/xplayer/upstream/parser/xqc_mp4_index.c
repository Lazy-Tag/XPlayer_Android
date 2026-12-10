#include "xqc_mp4_index.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
xqc_sidx_ticks_to_usec(uint64_t ticks, uint32_t timescale, int round_up,
                       uint64_t *out)
{
    if (!out || timescale == 0) return -1;
    uint64_t seconds = ticks / timescale;
    uint64_t remainder = ticks % timescale;
    if (seconds > UINT64_MAX / 1000000u) return -1;
    uint64_t usec = seconds * 1000000u;
    uint64_t fraction = remainder * 1000000u / timescale;
    if (usec > UINT64_MAX - fraction) return -1;
    usec += fraction;
    if (round_up && remainder * 1000000u % timescale != 0) {
        if (usec == UINT64_MAX) return -1;
        usec++;
    }
    *out = usec;
    return 0;
}

static void
xqc_media_ranges_destroy(xqc_video_range_t *ranges)
{
    if (!ranges) return;
    if (ranges->chunks) {
        for (size_t i = 0; i < ranges->count; ++i) free(ranges->chunks[i]);
    }
    free(ranges->chunks);
    free(ranges->start_time_us);
    free(ranges->end_time_us);
    memset(ranges, 0, sizeof(*ranges));
}

int
xqc_parse_index_chunk(uint64_t idx_end, const uint8_t *buf, size_t buf_size,
                      xqc_video_range_t *out_ranges)
{
    if (!buf || !out_ranges || buf_size < 32 || out_ranges->chunks
        || out_ranges->start_time_us || out_ranges->end_time_us
        || out_ranges->count != 0) {
        return -1;
    }

    const uint8_t *p = buf;
    const uint8_t *limit = buf + buf_size;
    uint32_t box_size = xqc_be32(p);
    p += 4;
    if (box_size < 32 || box_size > buf_size || p + 4 > limit
        || memcmp(p, "sidx", 4) != 0) {
        return -1;
    }
    limit = buf + box_size;
    p += 4;
    if (p + 12 > limit) return -1;
    uint8_t version = *p++;
    p += 3; /* flags */
    p += 4; /* reference_ID */
    uint32_t timescale = xqc_be32(p);
    p += 4;
    if (timescale == 0 || (version != 0 && version != 1)) return -1;

    uint64_t earliest = 0;
    uint64_t first_offset = 0;
    if (version == 0) {
        if (p + 8 > limit) return -1;
        earliest = xqc_be32(p);
        p += 4;
        first_offset = xqc_be32(p);
        p += 4;
    } else {
        if (p + 16 > limit) return -1;
        earliest = xqc_be64(p);
        p += 8;
        first_offset = xqc_be64(p);
        p += 8;
    }
    if (p + 4 > limit) return -1;
    p += 2; /* reserved */
    uint32_t count = ((uint32_t)p[0] << 8) | p[1];
    p += 2;
    if (count == 0 || (size_t)(limit - p) < (size_t)count * 12u
        || first_offset > UINT64_MAX - idx_end - 1u) {
        return -1;
    }

    xqc_video_range_t ranges;
    memset(&ranges, 0, sizeof(ranges));
    ranges.count = count;
    ranges.chunks = (char **)calloc(count, sizeof(*ranges.chunks));
    ranges.start_time_us =
        (uint64_t *)calloc(count, sizeof(*ranges.start_time_us));
    ranges.end_time_us =
        (uint64_t *)calloc(count, sizeof(*ranges.end_time_us));
    if (!ranges.chunks || !ranges.start_time_us || !ranges.end_time_us) {
        xqc_media_ranges_destroy(&ranges);
        return -1;
    }

    uint64_t byte_offset = idx_end + 1u + first_offset;
    uint64_t presentation_tick = earliest;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t size_field = xqc_be32(p);
        p += 4;
        uint32_t duration = xqc_be32(p);
        p += 4;
        p += 4; /* SAP */
        if ((size_field & 0x80000000u) != 0 || duration == 0) {
            xqc_media_ranges_destroy(&ranges);
            return -1;
        }
        uint64_t size = size_field & 0x7fffffffu;
        if (size == 0 || byte_offset > UINT64_MAX - size
            || presentation_tick > UINT64_MAX - duration) {
            xqc_media_ranges_destroy(&ranges);
            return -1;
        }
        uint64_t byte_end = byte_offset + size - 1u;
        char value[64];
        int n = snprintf(value, sizeof(value), "bytes=%" PRIu64 "-%" PRIu64,
                         byte_offset, byte_end);
        if (n <= 0 || (size_t)n >= sizeof(value)) {
            xqc_media_ranges_destroy(&ranges);
            return -1;
        }
        ranges.chunks[i] = strdup(value);
        if (!ranges.chunks[i]
            || xqc_sidx_ticks_to_usec(presentation_tick, timescale, 0,
                                      &ranges.start_time_us[i]) < 0
            || xqc_sidx_ticks_to_usec(presentation_tick + duration,
                                      timescale, 1,
                                      &ranges.end_time_us[i]) < 0
            || ranges.end_time_us[i] <= ranges.start_time_us[i]) {
            xqc_media_ranges_destroy(&ranges);
            return -1;
        }
        byte_offset += size;
        presentation_tick += duration;
    }
    ranges.cur_req = 0;
    *out_ranges = ranges;
    return 0;
}

int
xqc_media_range_overlap_span(const xqc_video_range_t *video_ranges,
                             size_t video_index,
                             const xqc_video_range_t *audio_ranges,
                             size_t *out_first_audio,
                             size_t *out_last_audio)
{
    if (!video_ranges || !audio_ranges || !out_first_audio || !out_last_audio
        || video_index >= video_ranges->count
        || !video_ranges->start_time_us || !video_ranges->end_time_us
        || !audio_ranges->start_time_us || !audio_ranges->end_time_us
        || audio_ranges->count == 0) {
        return -1;
    }
    uint64_t video_start = video_ranges->start_time_us[video_index];
    uint64_t video_end = video_ranges->end_time_us[video_index];
    if (video_end <= video_start) return -1;

    size_t first = SIZE_MAX;
    size_t last = SIZE_MAX;
    for (size_t i = 0; i < audio_ranges->count; ++i) {
        uint64_t audio_start = audio_ranges->start_time_us[i];
        uint64_t audio_end = audio_ranges->end_time_us[i];
        if (audio_start < video_end && audio_end > video_start) {
            if (first == SIZE_MAX) first = i;
            last = i;
        } else if (first != SIZE_MAX && audio_start >= video_end) {
            break;
        }
    }
    if (first == SIZE_MAX) return 0;
    *out_first_audio = first;
    *out_last_audio = last;
    return 1;
}
