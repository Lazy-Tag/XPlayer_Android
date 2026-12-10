#include "xqc_smdp_memo.h"

#if XQC_SMDP_ENABLE_MEMO

typedef struct xqc_memo_entry_s {
    uint64_t key;
    int      used;
    int      horizon;
    int      depth;
    int64_t  Bq;
    int64_t  Lq;

    double   score;
    double   objective;
    double   bestB[XQC_FIXED_K];
    double   Q, D, W, T, U;
} xqc_memo_entry_t;

static xqc_memo_entry_t g_memo[XQC_SMDP_MEMO_CAP];

static inline void
xqc_collect_vids_for_key(const xqc_smdp_state_t *s, int vids[], int *nvids)
{
    int tmp[16];
    int n = 0;

    int cv = s->curr_vidx;
    int k = xqc_smdp_clamp_k(s->k);
    int begin = cv;
    if (begin < 0) begin = 0;
    int end = begin + k;
    if (end > VIDEO_SIZE) end = VIDEO_SIZE;
    for (int v = begin; v < end && n < (int)(sizeof(tmp) / sizeof(tmp[0])); ++v) {
        tmp[n++] = v;
    }

    for (int i = 0; i < XQC_FIXED_K; ++i) {
        if (s->a[i].valid) {
            int v = s->a[i].video_index;
            if (v >= 0 && v < VIDEO_SIZE
                && n < (int)(sizeof(tmp) / sizeof(tmp[0])))
            {
                tmp[n++] = v;
            }
        }
    }

    int w = 0;
    for (int i = 0; i < n; ++i) {
        int v = tmp[i];
        int seen = 0;
        for (int j = 0; j < w; ++j) {
            if (vids[j] == v) { seen = 1; break; }
        }
        if (!seen) vids[w++] = v;
        if (w >= 16) break;
    }
    *nvids = w;
}

static inline uint64_t
xqc_state_hash64_light(const xqc_smdp_state_t *s, int horizon, int64_t Bq,
                       int depth, int64_t Lq,
                       const double anchor_B[XQC_FIXED_K])
{
    uint64_t h = 0x123456789abcdef0ull;

    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)horizon);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)depth);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)xqc_smdp_clamp_k(s->k));
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)(s->curr_vidx));
    h = xqc_hash_mix_u64(h, (uint64_t)Bq);
    h = xqc_hash_mix_u64(h, (uint64_t)Lq);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)(anchor_B != NULL));
    if (anchor_B) {
        for (int i = 0; i < XQC_FIXED_K; ++i) {
            h = xqc_hash_mix_u64(h, (uint64_t)xqc_q_bps(anchor_B[i], XQC_Q_BPS));
        }
    }

    for (int i = 0; i < XQC_FIXED_K; ++i) {
        const xqc_inflight_t *a = &s->a[i];
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->valid);
        if (a->valid) {
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->video_index);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->chunk_index);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)a->rep_index);
            int64_t rbq = xqc_q_bits(a->remain_bits, XQC_Q_BITS);
            h = xqc_hash_mix_u64(h, (uint64_t)rbq);
            int64_t tbq = xqc_q_bits(a->total_bits, XQC_Q_BITS);
            h = xqc_hash_mix_u64(h, (uint64_t)tbq);
            int32_t bmq = xqc_q_s(a->buffered_media_s, XQC_Q_DUR_S);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)bmq);
            int32_t fdq = xqc_q_s(a->frame_duration_s, XQC_Q_DUR_S);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)fdq);
            int64_t fbq = xqc_q_bits(a->first_frame_bits, XQC_Q_BITS);
            h = xqc_hash_mix_u64(h, (uint64_t)fbq);
            int32_t ffdq = xqc_q_s(a->first_frame_duration_s, XQC_Q_DUR_S);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)ffdq);
            int32_t fprq = xqc_q_s(a->first_frame_ready_prob, XQC_Q_PROB);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)fprq);
            int64_t fppq = xqc_q_bits(a->first_frame_pending_bits,
                                     XQC_Q_BITS);
            h = xqc_hash_mix_u64(h, (uint64_t)fppq);
            int32_t dq = xqc_q_s(a->duration_s, XQC_Q_DUR_S);
            h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)dq);
        }
    }

    int vids[16];
    int nvids = 0;
    xqc_collect_vids_for_key(s, vids, &nvids);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)nvids);

    for (int i = 0; i < nvids; ++i) {
        int v = vids[i];
        int32_t wq = xqc_q_s(s->wall_ts[v], XQC_Q_WALL_S);
        int32_t bq = xqc_q_s(s->buffer_s[v], XQC_Q_BUFFER_S);
        int lr = s->last_rep_index[v];
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)v);
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)s->layout_next_chunk[v]);
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)wq);
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)bq);
        h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)lr);
    }

    return h;
}

int
xqc_memo_get(const xqc_smdp_state_t *s, int horizon, int depth, double B,
             double lambda,
             const double anchor_B[XQC_FIXED_K],
             xqc_value_t *out_v, double out_bestB[XQC_FIXED_K])
{
    int64_t Bq = xqc_q_bps(B, XQC_Q_BPS);
    int64_t Lq = xqc_q_s(lambda, XQC_Q_LAMBDA);
    uint64_t key = xqc_state_hash64_light(s, horizon, Bq, depth, Lq,
                                          anchor_B);

    uint32_t idx = (uint32_t)(key % XQC_SMDP_MEMO_CAP);
    for (uint32_t step = 0; step < XQC_SMDP_MEMO_CAP; ++step) {
        xqc_memo_entry_t *e = &g_memo[(idx + step) % XQC_SMDP_MEMO_CAP];
        if (!e->used) return 0;
        if (e->key == key && e->horizon == horizon
            && e->depth == depth && e->Bq == Bq && e->Lq == Lq)
        {
            if (out_v) {
                out_v->Q = e->Q;
                out_v->D = e->D;
                out_v->W = e->W;
                out_v->T = e->T;
                out_v->U = e->U;
                out_v->score = e->score;
                out_v->objective = e->objective;
            }
            if (out_bestB) memcpy(out_bestB, e->bestB, sizeof(double) * XQC_FIXED_K);
            return 1;
        }
    }
    return 0;
}

void
xqc_memo_put(const xqc_smdp_state_t *s, int horizon, int depth, double B,
             double lambda,
             const double anchor_B[XQC_FIXED_K],
             xqc_value_t v, const double bestB[XQC_FIXED_K])
{
    int64_t Bq = xqc_q_bps(B, XQC_Q_BPS);
    int64_t Lq = xqc_q_s(lambda, XQC_Q_LAMBDA);
    uint64_t key = xqc_state_hash64_light(s, horizon, Bq, depth, Lq,
                                          anchor_B);

    uint32_t idx = (uint32_t)(key % XQC_SMDP_MEMO_CAP);
    for (uint32_t step = 0; step < XQC_SMDP_MEMO_CAP; ++step) {
        xqc_memo_entry_t *e = &g_memo[(idx + step) % XQC_SMDP_MEMO_CAP];
        if (!e->used || e->key == key) {
            e->used = 1;
            e->key = key;
            e->horizon = horizon;
            e->depth = depth;
            e->Bq = Bq;
            e->Lq = Lq;
            e->Q = v.Q; e->D = v.D; e->W = v.W;
            e->T = v.T; e->U = v.U;
            e->score = v.score; e->objective = v.objective;
            if (bestB) memcpy(e->bestB, bestB, sizeof(double) * XQC_FIXED_K);
            else memset(e->bestB, 0, sizeof(e->bestB));
            return;
        }
    }
    xqc_memo_entry_t *e = &g_memo[idx];
    e->used = 1;
    e->key = key;
    e->horizon = horizon;
    e->depth = depth;
    e->Bq = Bq;
    e->Lq = Lq;
    e->Q = v.Q; e->D = v.D; e->W = v.W;
    e->T = v.T; e->U = v.U;
    e->score = v.score; e->objective = v.objective;
    if (bestB) memcpy(e->bestB, bestB, sizeof(double) * XQC_FIXED_K);
    else memset(e->bestB, 0, sizeof(e->bestB));
}

#endif /* XQC_SMDP_ENABLE_MEMO */
