#include "xqc_mp4_box.h"
#include "xqc_mp4_frag.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct xqc_mp4_test_fixture_s {
    xqc_box_t moov;
    xqc_box_t trak;
    xqc_box_t mdia;
    xqc_box_t mdhd;
    xqc_box_t mvex;
    xqc_box_t trex;

    xqc_box_t *moov_children[2];
    xqc_box_t *trak_children[1];
    xqc_box_t *mdia_children[1];
    xqc_box_t *mvex_children[1];

    uint8_t mdhd_payload[16];
    uint8_t trex_payload[24];
} xqc_mp4_test_fixture_t;

typedef struct xqc_mp4_test_sample_s {
    uint32_t duration;
    uint32_t size;
    uint32_t flags;
    uint32_t composition_offset;
} xqc_mp4_test_sample_t;

static int g_failures = 0;

static void
xqc_test_put_u32(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value >> 24);
    dst[1] = (uint8_t)(value >> 16);
    dst[2] = (uint8_t)(value >> 8);
    dst[3] = (uint8_t)value;
}

static void
xqc_test_init_box(xqc_box_t *box, const char *type,
                  const uint8_t *payload, size_t payload_size)
{
    memset(box, 0, sizeof(*box));
    memcpy(box->type, type, 4);
    box->type[4] = '\0';
    box->size = payload_size + 8;
    box->payload = payload;
    box->payload_size = payload_size;
}

static void
xqc_test_init_fixture(xqc_mp4_test_fixture_t *fixture, uint32_t timescale,
                      uint32_t trex_duration, uint32_t trex_size)
{
    memset(fixture, 0, sizeof(*fixture));

    xqc_test_put_u32(fixture->mdhd_payload + 12, timescale);
    xqc_test_put_u32(fixture->trex_payload + 12, trex_duration);
    xqc_test_put_u32(fixture->trex_payload + 16, trex_size);

    xqc_test_init_box(&fixture->moov, "moov", NULL, 0);
    xqc_test_init_box(&fixture->trak, "trak", NULL, 0);
    xqc_test_init_box(&fixture->mdia, "mdia", NULL, 0);
    xqc_test_init_box(&fixture->mdhd, "mdhd", fixture->mdhd_payload,
                      sizeof(fixture->mdhd_payload));
    xqc_test_init_box(&fixture->mvex, "mvex", NULL, 0);
    xqc_test_init_box(&fixture->trex, "trex", fixture->trex_payload,
                      sizeof(fixture->trex_payload));

    fixture->moov_children[0] = &fixture->trak;
    fixture->moov_children[1] = &fixture->mvex;
    fixture->moov.children = fixture->moov_children;
    fixture->moov.child_count = 2;

    fixture->trak_children[0] = &fixture->mdia;
    fixture->trak.children = fixture->trak_children;
    fixture->trak.child_count = 1;

    fixture->mdia_children[0] = &fixture->mdhd;
    fixture->mdia.children = fixture->mdia_children;
    fixture->mdia.child_count = 1;

    fixture->mvex_children[0] = &fixture->trex;
    fixture->mvex.children = fixture->mvex_children;
    fixture->mvex.child_count = 1;
}

static int
xqc_test_append_u32(uint8_t *buf, size_t capacity, size_t *offset,
                    uint32_t value)
{
    if (*offset > capacity || sizeof(uint32_t) > capacity - *offset) {
        return 0;
    }
    xqc_test_put_u32(buf + *offset, value);
    *offset += sizeof(uint32_t);
    return 1;
}

static int
xqc_test_begin_box(uint8_t *buf, size_t capacity, size_t *offset,
                   const char *type, size_t *box_offset)
{
    if (*offset > capacity || 8 > capacity - *offset) {
        return 0;
    }
    *box_offset = *offset;
    memset(buf + *offset, 0, 4);
    memcpy(buf + *offset + 4, type, 4);
    *offset += 8;
    return 1;
}

static int
xqc_test_end_box(uint8_t *buf, size_t box_offset, size_t offset)
{
    size_t size = offset - box_offset;
    if (size > UINT32_MAX) {
        return 0;
    }
    xqc_test_put_u32(buf + box_offset, (uint32_t)size);
    return 1;
}

static int
xqc_test_append_full_box_header(uint8_t *buf, size_t capacity,
                                size_t *offset, uint32_t flags)
{
    return xqc_test_append_u32(buf, capacity, offset, flags & 0x00ffffff);
}

static size_t
xqc_test_build_moof(uint8_t *buf, size_t capacity,
                    uint32_t tfhd_flags, uint32_t tfhd_duration,
                    uint32_t tfhd_size, uint32_t trun_flags,
                    const xqc_mp4_test_sample_t *samples,
                    uint32_t sample_count)
{
    size_t offset = 0;
    size_t moof_offset;
    size_t traf_offset;
    size_t tfhd_offset;
    size_t trun_offset;

    if (!xqc_test_begin_box(buf, capacity, &offset, "moof", &moof_offset)
        || !xqc_test_begin_box(buf, capacity, &offset, "traf", &traf_offset)
        || !xqc_test_begin_box(buf, capacity, &offset, "tfhd", &tfhd_offset)
        || !xqc_test_append_full_box_header(buf, capacity, &offset, tfhd_flags)
        || !xqc_test_append_u32(buf, capacity, &offset, 1)) {
        return 0;
    }

    if ((tfhd_flags & 0x000001)
        && (!xqc_test_append_u32(buf, capacity, &offset, 0)
            || !xqc_test_append_u32(buf, capacity, &offset, 0))) {
        return 0;
    }
    if ((tfhd_flags & 0x000002)
        && !xqc_test_append_u32(buf, capacity, &offset, 1)) {
        return 0;
    }
    if ((tfhd_flags & 0x000008)
        && !xqc_test_append_u32(buf, capacity, &offset, tfhd_duration)) {
        return 0;
    }
    if ((tfhd_flags & 0x000010)
        && !xqc_test_append_u32(buf, capacity, &offset, tfhd_size)) {
        return 0;
    }
    if ((tfhd_flags & 0x000020)
        && !xqc_test_append_u32(buf, capacity, &offset, 0)) {
        return 0;
    }
    if (!xqc_test_end_box(buf, tfhd_offset, offset)
        || !xqc_test_begin_box(buf, capacity, &offset, "trun",
                               &trun_offset)
        || !xqc_test_append_full_box_header(buf, capacity, &offset, trun_flags)
        || !xqc_test_append_u32(buf, capacity, &offset, sample_count)) {
        return 0;
    }

    if ((trun_flags & 0x000001)
        && !xqc_test_append_u32(buf, capacity, &offset, 0)) {
        return 0;
    }
    if ((trun_flags & 0x000004)
        && !xqc_test_append_u32(buf, capacity, &offset, 0)) {
        return 0;
    }

    for (uint32_t i = 0; i < sample_count; ++i) {
        if ((trun_flags & 0x000100)
            && !xqc_test_append_u32(buf, capacity, &offset,
                                    samples[i].duration)) {
            return 0;
        }
        if ((trun_flags & 0x000200)
            && !xqc_test_append_u32(buf, capacity, &offset, samples[i].size)) {
            return 0;
        }
        if ((trun_flags & 0x000400)
            && !xqc_test_append_u32(buf, capacity, &offset,
                                    samples[i].flags)) {
            return 0;
        }
        if ((trun_flags & 0x000800)
            && !xqc_test_append_u32(buf, capacity, &offset,
                                    samples[i].composition_offset)) {
            return 0;
        }
    }

    if (!xqc_test_end_box(buf, trun_offset, offset)
        || !xqc_test_end_box(buf, traf_offset, offset)
        || !xqc_test_end_box(buf, moof_offset, offset)) {
        return 0;
    }
    return offset;
}

static void
xqc_test_fail(const char *name, const char *message)
{
    fprintf(stderr, "[FAIL] %s: %s\n", name, message);
    g_failures++;
}

static void
xqc_test_check_u64(const char *name, const char *field,
                   uint64_t got, uint64_t expected)
{
    if (got != expected) {
        fprintf(stderr, "[FAIL] %s: %s got=%llu expected=%llu\n",
                name, field, (unsigned long long)got,
                (unsigned long long)expected);
        g_failures++;
    }
}

static void
xqc_test_check_near(const char *name, const char *field,
                    double got, double expected)
{
    if (!isfinite(got) || fabs(got - expected) > 1e-9) {
        fprintf(stderr, "[FAIL] %s: %s got=%.12f expected=%.12f\n",
                name, field, got, expected);
        g_failures++;
    }
}

static void
xqc_test_tfhd_defaults_override_trex(void)
{
    const char *name = "tfhd_defaults_override_trex";
    xqc_mp4_test_fixture_t fixture;
    xqc_test_init_fixture(&fixture, 1000, 80, 2000);

    xqc_mp4_test_sample_t samples[2] = {{0}};
    uint8_t moof[256];
    size_t chunk_len = xqc_test_build_moof(
        moof, sizeof(moof), 0x000018, 40, 1000, 0, samples, 2);
    if (chunk_len == 0) {
        xqc_test_fail(name, "failed to build test moof");
        return;
    }

    size_t moof_size = 0;
    double duration = 2.0;
    xqc_chunk_info_t *info = xqc_mp4_get_chunk_info(
        &fixture.moov, moof, chunk_len, &moof_size, &duration);
    if (!info) {
        xqc_test_fail(name, "parser returned NULL");
        return;
    }

    xqc_test_check_u64(name, "frame_count", info->frame_count, 2);
    xqc_test_check_near(name, "duration", duration, 0.08);
    xqc_test_check_near(name, "frame[0].dur", info->frames[0].dur, 0.04);
    xqc_test_check_u64(name, "frame[0].bytes", info->frames[0].bytes, 1000);
    xqc_test_check_u64(name, "frame[1].bytes", info->frames[1].bytes, 1000);

    free(info->frames);
    free(info);
}

static void
xqc_test_ffmpeg_tfhd_duration(void)
{
    const char *name = "ffmpeg_tfhd_duration";
    xqc_mp4_test_fixture_t fixture;
    xqc_test_init_fixture(&fixture, 12800, 0, 0);

    xqc_mp4_test_sample_t samples[25];
    memset(samples, 0, sizeof(samples));
    for (uint32_t i = 0; i < 25; ++i) {
        samples[i].size = 1000 + i;
    }

    uint8_t moof[1024];
    size_t chunk_len = xqc_test_build_moof(
        moof, sizeof(moof), 0x020038, 512, 932, 0x000a05,
        samples, 25);
    if (chunk_len == 0) {
        xqc_test_fail(name, "failed to build test moof");
        return;
    }

    size_t moof_size = 0;
    double duration = 2.0;
    xqc_chunk_info_t *info = xqc_mp4_get_chunk_info(
        &fixture.moov, moof, chunk_len, &moof_size, &duration);
    if (!info) {
        xqc_test_fail(name, "parser returned NULL");
        return;
    }

    xqc_test_check_u64(name, "moof_size", moof_size, chunk_len);
    xqc_test_check_u64(name, "frame_count", info->frame_count, 25);
    xqc_test_check_near(name, "duration", duration, 1.0);
    xqc_test_check_near(name, "frame[0].dur", info->frames[0].dur, 0.04);
    xqc_test_check_near(name, "frame[24].start",
                        info->frames[24].start, 0.96);
    xqc_test_check_u64(name, "frame[0].bytes", info->frames[0].bytes, 1000);
    xqc_test_check_u64(name, "frame[24].bytes", info->frames[24].bytes, 1024);

    free(info->frames);
    free(info);
}

static void
xqc_test_trun_values_override_defaults(void)
{
    const char *name = "trun_values_override_defaults";
    xqc_mp4_test_fixture_t fixture;
    xqc_test_init_fixture(&fixture, 1000, 80, 2000);

    xqc_mp4_test_sample_t samples[2] = {
        {.duration = 500, .size = 10},
        {.duration = 250, .size = 20},
    };
    uint8_t moof[256];
    size_t chunk_len = xqc_test_build_moof(
        moof, sizeof(moof), 0x000018, 40, 1000, 0x000300,
        samples, 2);
    if (chunk_len == 0) {
        xqc_test_fail(name, "failed to build test moof");
        return;
    }

    size_t moof_size = 0;
    double duration = 2.0;
    xqc_chunk_info_t *info = xqc_mp4_get_chunk_info(
        &fixture.moov, moof, chunk_len, &moof_size, &duration);
    if (!info) {
        xqc_test_fail(name, "parser returned NULL");
        return;
    }

    xqc_test_check_near(name, "duration", duration, 0.75);
    xqc_test_check_near(name, "frame[0].dur", info->frames[0].dur, 0.5);
    xqc_test_check_near(name, "frame[1].dur", info->frames[1].dur, 0.25);
    xqc_test_check_u64(name, "frame[0].bytes", info->frames[0].bytes, 10);
    xqc_test_check_u64(name, "frame[1].bytes", info->frames[1].bytes, 20);

    free(info->frames);
    free(info);
}

int
main(void)
{
    xqc_test_tfhd_defaults_override_trex();
    xqc_test_ffmpeg_tfhd_duration();
    xqc_test_trun_values_override_defaults();

    if (g_failures > 0) {
        fprintf(stderr, "[RESULT] FAIL failures=%d\n", g_failures);
        return 1;
    }

    printf("[RESULT] PASS mp4_frag_unit_test\n");
    return 0;
}
