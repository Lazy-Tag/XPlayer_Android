#include "xqc_smdp_abr_cache.h"

typedef struct xqc_smdp_abr_cache_entry_s {
    int used;
    uint64_t key;
    int rep;
} xqc_smdp_abr_cache_entry_t;

static _Thread_local xqc_smdp_abr_cache_entry_t
    xqc_smdp_abr_cache[XQC_SMDP_ABR_CACHE_CAP];

static uint64_t
xqc_smdp_abr_cache_hash(const xqc_smdp_state_t *s,
                        int slot,
                        int vid,
                        int chunk,
                        const double B_slot_bps[XQC_FIXED_K],
                        double B_total_bps)
{
    uint64_t h = 0x6d2b79f5aa31d3c7ull;

    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)xqc_smdp_clamp_k(s->k));
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)s->curr_vidx);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)slot);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)vid);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)chunk);
    h = xqc_hash_mix_u64(h, (uint64_t)xqc_q_bps(B_total_bps, XQC_Q_BPS));

    for (int i = 0; i < XQC_FIXED_K; ++i) {
        double b = B_slot_bps ? B_slot_bps[i] : 0.0;
        h = xqc_hash_mix_u64(h, (uint64_t)xqc_q_bps(b, XQC_Q_BPS));
    }

    for (int i = 0; i < XQC_FIXED_K; ++i) {
        const xqc_inflight_t *a = &s->a[i];
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->valid);
        if (!a->valid) continue;

        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->video_index);
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->chunk_index);
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->rep_index);
        h = xqc_hash_mix_u64(h,
                             (uint64_t)xqc_q_bits(a->remain_bits,
                                                  XQC_Q_BITS));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)xqc_q_bits(a->total_bits,
                                                  XQC_Q_BITS));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)xqc_q_bits(a->first_frame_bits,
                                                  XQC_Q_BITS));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)xqc_q_s(
                                 a->first_frame_duration_s, XQC_Q_DUR_S));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)xqc_q_s(
                                 a->first_frame_ready_prob, XQC_Q_PROB));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)xqc_q_bits(
                                 a->first_frame_pending_bits, XQC_Q_BITS));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)xqc_q_s(a->duration_s,
                                                         XQC_Q_DUR_S));
    }

    int curr = s->curr_vidx;
    if (curr < 0) curr = 0;
    int end = curr + xqc_smdp_clamp_k(s->k);
    if (vid >= end) end = vid + 1;
    if (end > VIDEO_SIZE) end = VIDEO_SIZE;

    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)curr);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)end);
    for (int v = curr; v < end; ++v) {
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)v);
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)xqc_q_s(s->wall_ts[v],
                                                         XQC_Q_WALL_S));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)xqc_q_s(s->played_ts[v],
                                                         XQC_Q_WALL_S));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)xqc_q_s(s->buffer_s[v],
                                                         XQC_Q_BUFFER_S));
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)s->last_rep_index[v]);
        h = xqc_hash_mix_u64(h,
                             (uint64_t)(uint32_t)s->layout_next_chunk[v]);
    }

    return h;
}

void
xqc_smdp_abr_cache_reset(void)
{
    memset(xqc_smdp_abr_cache, 0, sizeof(xqc_smdp_abr_cache));
}

int
xqc_smdp_abr_cache_get(const xqc_smdp_state_t *s,
                       int slot,
                       int vid,
                       int chunk,
                       const double B_slot_bps[XQC_FIXED_K],
                       double B_total_bps,
                       int *out_rep)
{
    if (!s || !out_rep || XQC_SMDP_ABR_CACHE_CAP <= 0) return 0;

    uint64_t key = xqc_smdp_abr_cache_hash(s, slot, vid, chunk,
                                           B_slot_bps, B_total_bps);
    uint32_t idx = (uint32_t)(key % XQC_SMDP_ABR_CACHE_CAP);
    for (uint32_t i = 0; i < XQC_SMDP_ABR_CACHE_CAP; ++i) {
        xqc_smdp_abr_cache_entry_t *e =
            &xqc_smdp_abr_cache[(idx + i) % XQC_SMDP_ABR_CACHE_CAP];
        if (!e->used) return 0;
        if (e->key == key) {
            *out_rep = e->rep;
            return 1;
        }
    }

    return 0;
}

void
xqc_smdp_abr_cache_put(const xqc_smdp_state_t *s,
                       int slot,
                       int vid,
                       int chunk,
                       const double B_slot_bps[XQC_FIXED_K],
                       double B_total_bps,
                       int rep)
{
    if (!s || XQC_SMDP_ABR_CACHE_CAP <= 0) return;

    uint64_t key = xqc_smdp_abr_cache_hash(s, slot, vid, chunk,
                                           B_slot_bps, B_total_bps);
    uint32_t idx = (uint32_t)(key % XQC_SMDP_ABR_CACHE_CAP);
    for (uint32_t i = 0; i < XQC_SMDP_ABR_CACHE_CAP; ++i) {
        xqc_smdp_abr_cache_entry_t *e =
            &xqc_smdp_abr_cache[(idx + i) % XQC_SMDP_ABR_CACHE_CAP];
        if (!e->used || e->key == key) {
            e->used = 1;
            e->key = key;
            e->rep = rep;
            return;
        }
    }

    xqc_smdp_abr_cache[idx].used = 1;
    xqc_smdp_abr_cache[idx].key = key;
    xqc_smdp_abr_cache[idx].rep = rep;
}
