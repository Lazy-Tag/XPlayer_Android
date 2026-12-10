#include "xqc_smdp_switch.h"
#include "xqc_abr_util.h"
#include "xqc_smdp_eval.h"
#include "xqc_smdp_abr.h"
#include "xqc_video_switch_model.h"

/* ========================= switch cache ========================= */

void
xqc_sw_cache_reset(xqc_sw_prefix_cache_t *c)
{
    if (!c) return;
    memset(c, 0, sizeof(*c));
}

int
xqc_sw_cache_build(xqc_sw_prefix_cache_t *c,
                   const xqc_switch_model_t *m,
                   double ts,
                   double u_need)
{
    xqc_sw_cache_reset(c);
    c->m = m;
    c->ts = ts;

    if (!m) return -1;

    double Ttotal = m->total_len_s;
    c->Ttotal = Ttotal;

    if (!(Ttotal > 0.0)) return -1;
    if (ts < 0.0) ts = 0.0;
    if (ts >= Ttotal) return -1;

    c->Fts = xqc_switch_model_cdf(m, ts);
    c->S0  = 1.0 - c->Fts;
    if (c->S0 < XQC_EPS_DEN) c->S0 = XQC_EPS_DEN;

    double u_cap = Ttotal - ts;
    if (u_cap <= 0.0) return -1;

    if (u_need <= 0.0) u_need = u_cap;
    if (u_need > u_cap) u_need = u_cap;
    c->u_cap = u_need;

    return 0;
}

void
xqc_sw_cache_query(const xqc_sw_prefix_cache_t *c,
                   double u_max,
                   double *out_Psw,
                   double *out_A,
                   double *out_u_bar)
{
    if (out_Psw)   *out_Psw   = 0.0;
    if (out_A)     *out_A     = 0.0;
    if (out_u_bar) *out_u_bar = 0.0;

    if (!c || !c->m) return;

    if (!(u_max > 0.0)) return;
    if (u_max > c->u_cap) u_max = c->u_cap;

    const xqc_switch_model_t *m = c->m;
    double ts = c->ts;
    double t  = ts + u_max;

    double Psw = xqc_switch_model_cond_cdf(m, t, ts);
    if (Psw < 0.0) Psw = 0.0; else if (Psw > 1.0) Psw = 1.0;

    double Pgt = xqc_switch_model_cond_survival(m, t, ts);
    if (Pgt < 0.0) Pgt = 0.0; else if (Pgt > 1.0) Pgt = 1.0;

    double M = xqc_switch_model_expect_interval(m, ts, t);
    if (!isfinite(M) || M < 0.0) M = 0.0;
    if (M > u_max) M = u_max;

    double A = M - u_max * Pgt;
    if (A < 0.0) A = 0.0;

    double u_bar = 0.0;
    if (Psw > 1e-12) {
        u_bar = A / Psw;
        if (u_bar < 0.0) u_bar = 0.0;
        if (u_bar > u_max) u_bar = u_max;
    }

    if (out_Psw)   *out_Psw   = Psw;
    if (out_A)     *out_A     = A;
    if (out_u_bar) *out_u_bar = u_bar;
}

/* ========================= prob cache for chunk_seen ========================= */

typedef struct {
    uint64_t key;
    uint8_t  used;
    float    val;
} xqc_prob_cache_entry_t;

static xqc_prob_cache_entry_t g_prob_cache[XQC_PROB_CACHE_CAP];

static inline uint64_t
xqc_prob_key_seen(int vid, int chunk, int32_t tsq, int32_t durq, int curr_vid_flag)
{
    uint64_t h = 0xfeedbeefcafebabeull;
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)vid);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)chunk);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)tsq);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)durq);
    h = xqc_hash_mix_u64(h, (uint64_t)(uint32_t)curr_vid_flag);
    return h;
}

static inline int
xqc_prob_cache_get(uint64_t key, double *out)
{
    uint32_t idx = (uint32_t)(key % XQC_PROB_CACHE_CAP);
    for (uint32_t step = 0; step < XQC_PROB_CACHE_CAP; ++step) {
        xqc_prob_cache_entry_t *e = &g_prob_cache[(idx + step) % XQC_PROB_CACHE_CAP];
        if (!e->used) return 0;
        if (e->key == key) {
            if (out) *out = (double)e->val;
            return 1;
        }
    }
    return 0;
}

static inline void
xqc_prob_cache_put(uint64_t key, double val)
{
    if (val < 0.0) val = 0.0; else if (val > 1.0) val = 1.0;
    uint32_t idx = (uint32_t)(key % XQC_PROB_CACHE_CAP);
    for (uint32_t step = 0; step < XQC_PROB_CACHE_CAP; ++step) {
        xqc_prob_cache_entry_t *e = &g_prob_cache[(idx + step) % XQC_PROB_CACHE_CAP];
        if (!e->used || e->key == key) {
            e->used = 1;
            e->key = key;
            e->val = (float)val;
            return;
        }
    }
    g_prob_cache[idx].used = 1;
    g_prob_cache[idx].key = key;
    g_prob_cache[idx].val = (float)val;
}

/* ========================= probabilities (ONLY via switch_model APIs) ========================= */

double
xqc_prob_chunk_seen_cached(const xqc_player_ctx_t *player,
                           const xqc_smdp_state_t *s,
                           int vid,
                           int chunk_index,
                           double dur_s)
{
    if (!player || !s) return 1.0;
    if (vid < 0 || vid >= VIDEO_SIZE) return 1.0;
    if (dur_s <= 1e-9) dur_s = 1.0;
    if (chunk_index < 0) chunk_index = 0;

    const xqc_switch_model_t *m = xqc_get_switch_model(player, vid);
    if (!m) return 1.0;

    int32_t durq = xqc_q_s(dur_s, XQC_Q_DUR_S);
    int curr = (vid == s->curr_vidx);

    double ts = 0.0;
    if (curr) ts = s->wall_ts[vid];
    if (ts < 0.0) ts = 0.0;
    int32_t tsq = xqc_q_s(ts, XQC_Q_WALL_S);

    uint64_t key = xqc_prob_key_seen(vid, chunk_index, tsq, durq, curr);
    double cached = 0.0;
    if (xqc_prob_cache_get(key, &cached)) {
        if (cached < 0.0) cached = 0.0; else if (cached > 1.0) cached = 1.0;
        return cached;
    }

    double T_start = (double)chunk_index * dur_s;
    if (T_start < 0.0) T_start = 0.0;

    double p;
    if (!curr) {
        p = xqc_switch_model_cond_survival(m, T_start, 0.0);
    } else {
        if (T_start <= ts + 1e-12) p = 1.0;
        else p = xqc_switch_model_cond_survival(m, T_start, ts);
    }
    if (p < 0.0) p = 0.0; else if (p > 1.0) p = 1.0;
    xqc_prob_cache_put(key, p);
    return p;
}

double
xqc_prob_chunk_used(const xqc_player_ctx_t *player,
                    const xqc_smdp_state_t *s,
                    int vid,
                    int chunk_index,
                    double dur_s)
{
    if (!player || !s) return 1.0;
    if (vid < 0 || vid >= VIDEO_SIZE) return 1.0;
    if (dur_s <= 1e-9) dur_s = 1.0;
    if (chunk_index < 0) chunk_index = 0;

    const xqc_switch_model_t *m = xqc_get_switch_model(player, vid);
    if (!m) return 1.0;

    double T_end = (double)(chunk_index + 1) * dur_s;
    if (T_end < 0.0) T_end = 0.0;

    double p;
    if (vid != s->curr_vidx) {
        p = xqc_switch_model_cond_survival(m, T_end, 0.0);
    } else {
        double ts = s->wall_ts[vid];
        if (ts < 0.0) ts = 0.0;
        if (T_end <= ts + 1e-12) return 1.0;
        p = xqc_switch_model_cond_survival(m, T_end, ts);
    }
    if (p < 0.0) p = 0.0; else if (p > 1.0) p = 1.0;
    return p;
}

/* ========================= event transitions (delta apply) ========================= */

static double
xqc_smdp_done_bits(const xqc_inflight_t *a)
{
    if (!a || !(a->total_bits > 0.0)) return 0.0;
    double done = a->total_bits - a->remain_bits;
    if (!isfinite(done) || done < 0.0) done = 0.0;
    if (done > a->total_bits) done = a->total_bits;
    return done;
}

static double
xqc_smdp_visible_media_s(const xqc_inflight_t *a, double done_bits)
{
    if (!a || !(a->duration_s > 1e-9) || !(a->total_bits > XQC_EPS)) {
        return 0.0;
    }

    return xqc_abr_chunk_visible_duration_s(
        done_bits, a->total_bits, a->duration_s);
}

static double
xqc_smdp_current_video_stream_add(double visible_before,
                                  double visible_after,
                                  double dt_wall,
                                  double current_buffer_before)
{
    if (visible_after <= visible_before + XQC_EPS) return 0.0;

    double buf = current_buffer_before;
    if (!isfinite(buf) || buf < 0.0) buf = 0.0;

    double media_add = visible_after - visible_before;
    double base_after = xqc_pos(buf - dt_wall);
    double stream_after = xqc_pos(buf + media_add - dt_wall);
    double add = stream_after - base_after;
    return add > 0.0 ? add : 0.0;
}

static void
xqc_smdp_apply_download_progress(xqc_smdp_state_t *s,
                                 int slot,
                                 double dt_wall,
                                 double bi,
                                 int current_vid,
                                 double current_buffer_before,
                                 xqc_smdp_delta_t *d)
{
    if (!s || slot < 0 || slot >= XQC_FIXED_K) return;

    xqc_inflight_t *a = &s->a[slot];
    if (!a->valid) return;
    double progress_bits = bi * dt_wall;
    if (!isfinite(progress_bits) || progress_bits < 0.0) progress_bits = 0.0;

    double done_before = xqc_smdp_done_bits(a);
    double done_after = done_before + progress_bits;
    if (done_after > a->total_bits) done_after = a->total_bits;

    double visible_before = a->buffered_media_s;
    if (!isfinite(visible_before) || visible_before < 0.0) {
        visible_before = xqc_smdp_visible_media_s(a, done_before);
    }
    double visible_after = xqc_smdp_visible_media_s(a, done_after);
    if (visible_after < visible_before) visible_after = visible_before;
    if (visible_after > a->duration_s) visible_after = a->duration_s;

    if (visible_after > visible_before + XQC_EPS) {
        int vid = a->video_index;
        if (vid >= 0 && vid < VIDEO_SIZE) {
            xqc_delta_save_vid(d, s, vid);
            double add_dur = vid == current_vid
                ? xqc_smdp_current_video_stream_add(
                    visible_before, visible_after, dt_wall,
                    current_buffer_before)
                : visible_after - visible_before;
            if (add_dur > 0.0) s->buffer_s[vid] += add_dur;
        }
        a->buffered_media_s = visible_after;
    }

    xqc_smdp_advance_first_frame(a, progress_bits);
    a->remain_bits = xqc_pos(a->total_bits - done_after);
}

static void
xqc_smdp_project_first_frame_progress(xqc_inflight_t *a,
                                      double mean_dt,
                                      double t_finish,
                                      double p_switch,
                                      const xqc_sw_prefix_cache_t *swc,
                                      double bi,
                                      double done_before)
{
    if (!a || a->chunk_index != 0 || !(a->first_frame_bits > XQC_EPS)) {
        return;
    }

    double p_ready = xqc_smdp_first_frame_ready_probability(a);
    if (p_ready >= 1.0 - XQC_EPS) {
        a->first_frame_ready_prob = 1.0;
        a->first_frame_pending_bits = 0.0;
        return;
    }

    double pending = a->first_frame_pending_bits;
    if (!isfinite(pending) || pending <= XQC_EPS) {
        pending = xqc_pos(a->first_frame_bits - done_before);
    }
    if (pending <= XQC_EPS) {
        a->first_frame_ready_prob = 1.0;
        a->first_frame_pending_bits = 0.0;
        return;
    }

    if (!(bi > XQC_EPS) || !(t_finish > XQC_EPS)
        || !swc || !isfinite(p_switch) || p_switch <= XQC_EPS_DEN)
    {
        a->first_frame_pending_bits = pending;
        xqc_smdp_advance_first_frame(a, bi * mean_dt);
        return;
    }

    p_switch = clamp(p_switch, 0.0, 1.0);
    double t_cross = pending / bi;
    double p_not_ready = 1.0;
    double e_pending = pending - bi * mean_dt;

    /* Under C={U <= t_finish}, project the startup indicator and its
     * conditional outstanding work:
     *   P(not-ready | C) = P(U < t_cross) / P(C)
     *   E[pending | not-ready,C] = E[(pending-bi*U)+ | C]
     *                                / P(not-ready | C).
     * The normal grid-interpolated model is continuous, so < and <= differ
     * only by zero mass; a discrete model would require a left-limit CDF. */
    if (t_cross < t_finish - XQC_EPS) {
        double p_before = 0.0;
        double a_before = 0.0;
        double ignored_mean = 0.0;
        xqc_sw_cache_query(swc, t_cross, &p_before, &a_before,
                           &ignored_mean);
        p_before = clamp(p_before, 0.0, p_switch);
        if (!isfinite(a_before) || a_before < 0.0) a_before = 0.0;

        p_not_ready = p_before / p_switch;
        e_pending = (pending * p_before - bi * a_before) / p_switch;
    }

    p_not_ready = clamp(p_not_ready, 0.0, 1.0);
    if (!isfinite(e_pending) || e_pending < 0.0) e_pending = 0.0;
    if (e_pending > pending * p_not_ready) {
        e_pending = pending * p_not_ready;
    }

    double not_ready_after = (1.0 - p_ready) * p_not_ready;
    if (not_ready_after <= XQC_EPS || p_not_ready <= XQC_EPS_DEN) {
        a->first_frame_ready_prob = 1.0;
        a->first_frame_pending_bits = 0.0;
        return;
    }

    a->first_frame_ready_prob = clamp(1.0 - not_ready_after, 0.0, 1.0);
    a->first_frame_pending_bits = e_pending / p_not_ready;
    if (!isfinite(a->first_frame_pending_bits)
        || a->first_frame_pending_bits <= XQC_EPS)
    {
        a->first_frame_ready_prob = 1.0;
        a->first_frame_pending_bits = 0.0;
    }
}

static void
xqc_smdp_apply_download_progress_projected(xqc_smdp_state_t *s,
                                           int slot,
                                           double mean_dt,
                                           double t_finish,
                                           double p_switch,
                                           const xqc_sw_prefix_cache_t *swc,
                                           double bi,
                                           xqc_smdp_delta_t *d)
{
    if (!s || slot < 0 || slot >= XQC_FIXED_K) return;

    xqc_inflight_t *a = &s->a[slot];
    if (!a->valid) return;

    double progress_bits = bi * mean_dt;
    if (!isfinite(progress_bits) || progress_bits < 0.0) progress_bits = 0.0;

    double done_before = xqc_smdp_done_bits(a);
    double done_after = done_before + progress_bits;
    if (done_after > a->total_bits) done_after = a->total_bits;

    double visible_before = a->buffered_media_s;
    if (!isfinite(visible_before) || visible_before < 0.0) {
        visible_before = xqc_smdp_visible_media_s(a, done_before);
    }
    double visible_after = xqc_smdp_visible_media_s(a, done_after);
    if (visible_after < visible_before) visible_after = visible_before;
    if (visible_after > a->duration_s) visible_after = a->duration_s;

    if (visible_after > visible_before + XQC_EPS) {
        int vid = a->video_index;
        if (vid >= 0 && vid < VIDEO_SIZE) {
            xqc_delta_save_vid(d, s, vid);
            s->buffer_s[vid] += visible_after - visible_before;
        }
        a->buffered_media_s = visible_after;
    }

    xqc_smdp_project_first_frame_progress(a, mean_dt, t_finish,
                                          p_switch, swc, bi, done_before);

    a->remain_bits = xqc_pos(a->total_bits - done_after);
}

void
xqc_smdp_apply_finish_delta(const xqc_player_ctx_t *player,
                           xqc_smdp_state_t *s,
                           double dt_wall,
                           const double B_slot_bps[XQC_FIXED_K],
                           int finished_slot,
                           double B_total_bps,
                           xqc_smdp_delta_t *d)
{
    xqc_delta_init(d);
    d->old_curr_vidx = s->curr_vidx;
    xqc_delta_save_slots(d, s);

    int cv = s->curr_vidx;
    double cv_buffer_before = 0.0;
    if (cv >= 0 && cv < VIDEO_SIZE) {
        xqc_delta_save_vid(d, s, cv);
        if (dt_wall > 0.0) s->wall_ts[cv] += dt_wall;

        double b = s->buffer_s[cv];
        cv_buffer_before = b;
        double adv_play = (dt_wall < b ? dt_wall : b);
        if (adv_play < 0.0) adv_play = 0.0;
        s->played_ts[cv] += adv_play;
        s->buffer_s[cv] = xqc_pos(b - dt_wall);
    }

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        double bi = B_slot_bps ? B_slot_bps[i] : 0.0;
        if (bi < 0.0) bi = 0.0;
        xqc_smdp_apply_download_progress(s, i, dt_wall, bi, cv,
                                         cv_buffer_before, d);
    }

    int fin_vid = -1;
    double fin_dur = 0.0;
    double fin_buffered_media = 0.0;
    int fin_rep = -1;
    if (finished_slot >= 0 && finished_slot < k && s->a[finished_slot].valid) {
        fin_vid = s->a[finished_slot].video_index;
        fin_dur = s->a[finished_slot].duration_s;
        fin_buffered_media = s->a[finished_slot].buffered_media_s;
        fin_rep = s->a[finished_slot].rep_index;
    }

    if (finished_slot >= 0 && finished_slot < k) {
        s->a[finished_slot].remain_bits = 0.0;
        s->a[finished_slot].valid = 0;
        s->a[finished_slot].rep_index = -1;
        s->a[finished_slot].bitrate_mbps = 0.0;
        s->a[finished_slot].total_bits = 0.0;
        s->a[finished_slot].buffered_media_s = 0.0;
        s->a[finished_slot].frame_duration_s = 0.0;
        s->a[finished_slot].first_frame_bits = 0.0;
        s->a[finished_slot].first_frame_duration_s = 0.0;
        s->a[finished_slot].first_frame_ready_prob = 0.0;
        s->a[finished_slot].first_frame_pending_bits = 0.0;
    }

    if (fin_vid >= 0 && fin_vid < VIDEO_SIZE && fin_dur > 0.0) {
        xqc_delta_save_vid(d, s, fin_vid);
        double add_dur = fin_dur - fin_buffered_media;
        if (add_dur < 0.0) add_dur = 0.0;
        s->buffer_s[fin_vid] += add_dur;
        s->last_rep_index[fin_vid] = fin_rep;
    }

    if (finished_slot >= 0 && finished_slot < k) {
        xqc_smdp_fill_slot_for_video_delta(player, s, finished_slot,
                                           fin_vid, B_slot_bps,
                                           B_total_bps, d);
        /* Every completion is a request opportunity for every idle slot. */
        xqc_smdp_fill_idle_slots_delta(player, s, B_slot_bps,
                                       B_total_bps, d);
    }
}

void
xqc_smdp_apply_switch_delta(const xqc_player_ctx_t *player,
                           xqc_smdp_state_t *s,
                           double dt_wall,
                           const double B_slot_bps[XQC_FIXED_K],
                           double B_total_bps,
                           xqc_smdp_delta_t *d)
{
    xqc_delta_init(d);
    d->old_curr_vidx = s->curr_vidx;
    xqc_delta_save_slots(d, s);

    int old_vid = s->curr_vidx;
    double old_buffer_before = 0.0;

    if (old_vid >= 0 && old_vid < VIDEO_SIZE) {
        xqc_delta_save_vid(d, s, old_vid);
        if (dt_wall > 0.0) s->wall_ts[old_vid] += dt_wall;

        double b = s->buffer_s[old_vid];
        old_buffer_before = b;
        double adv_play = (dt_wall < b ? dt_wall : b);
        if (adv_play < 0.0) adv_play = 0.0;
        s->played_ts[old_vid] += adv_play;
        s->buffer_s[old_vid] = xqc_pos(b - dt_wall);
    }

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        double bi = B_slot_bps ? B_slot_bps[i] : 0.0;
        if (bi < 0.0) bi = 0.0;
        xqc_smdp_apply_download_progress(s, i, dt_wall, bi, old_vid,
                                         old_buffer_before, d);
    }

    s->curr_vidx = old_vid + 1;
    int limit = xqc_player_download_video_count(player);
    if (s->curr_vidx >= limit) s->curr_vidx = limit - 1;

    if (old_vid >= 0 && old_vid < VIDEO_SIZE) {
        s->buffer_s[old_vid] = 0.0;
        s->played_ts[old_vid] = 0.0;
        s->wall_ts[old_vid] = 0.0;
    }

    if (s->curr_vidx >= 0 && s->curr_vidx < VIDEO_SIZE) {
        xqc_delta_save_vid(d, s, s->curr_vidx);
        s->played_ts[s->curr_vidx] = 0.0;
        s->wall_ts[s->curr_vidx] = 0.0;
    }

    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        if (s->a[i].video_index == old_vid) {
            s->a[i].valid = 0;
            s->a[i].remain_bits = 0.0;
            s->a[i].total_bits = 0.0;
            s->a[i].buffered_media_s = 0.0;
            s->a[i].frame_duration_s = 0.0;
            s->a[i].rep_index = -1;
            s->a[i].bitrate_mbps = 0.0;
            s->a[i].first_frame_bits = 0.0;
            s->a[i].first_frame_duration_s = 0.0;
            s->a[i].first_frame_ready_prob = 0.0;
            s->a[i].first_frame_pending_bits = 0.0;
        }
    }

    xqc_smdp_fill_idle_slots_delta(player, s, B_slot_bps,
                                   B_total_bps, d);
}

void
xqc_smdp_apply_switch_projected_delta(const xqc_player_ctx_t *player,
                                      xqc_smdp_state_t *s,
                                      const xqc_sw_prefix_cache_t *swc,
                                      const xqc_step_eval_t *ev,
                                      const double B_slot_bps[XQC_FIXED_K],
                                      double B_total_bps,
                                      xqc_smdp_delta_t *d)
{
    if (!ev) {
        xqc_smdp_apply_switch_delta(player, s, 0.0, B_slot_bps,
                                    B_total_bps, d);
        return;
    }

    xqc_delta_init(d);
    d->old_curr_vidx = s->curr_vidx;
    xqc_delta_save_slots(d, s);

    int old_vid = s->curr_vidx;
    double dt_mean = ev->sw_E_u;
    if (!isfinite(dt_mean) || dt_mean < 0.0) dt_mean = ev->u_bar;
    if (!isfinite(dt_mean) || dt_mean < 0.0) dt_mean = 0.0;
    if (ev->t_finish > 0.0 && dt_mean > ev->t_finish) {
        dt_mean = ev->t_finish;
    }

    if (old_vid >= 0 && old_vid < VIDEO_SIZE) {
        xqc_delta_save_vid(d, s, old_vid);
        if (dt_mean > 0.0) s->wall_ts[old_vid] += dt_mean;

        double adv_play = ev->sw_E_play;
        if (!isfinite(adv_play) || adv_play < 0.0) {
            double b = s->buffer_s[old_vid];
            adv_play = (dt_mean < b ? dt_mean : b);
        }
        if (adv_play < 0.0) adv_play = 0.0;
        s->played_ts[old_vid] += adv_play;
        s->buffer_s[old_vid] = xqc_pos(s->buffer_s[old_vid] - adv_play);
    }

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        double bi = B_slot_bps ? B_slot_bps[i] : 0.0;
        if (bi < 0.0) bi = 0.0;
        xqc_smdp_apply_download_progress_projected(
            s, i, dt_mean, ev->t_finish, ev->Psw, swc, bi, d);
    }

    s->curr_vidx = old_vid + 1;
    int limit = xqc_player_download_video_count(player);
    if (s->curr_vidx >= limit) s->curr_vidx = limit - 1;

    if (old_vid >= 0 && old_vid < VIDEO_SIZE) {
        s->buffer_s[old_vid] = 0.0;
        s->played_ts[old_vid] = 0.0;
        s->wall_ts[old_vid] = 0.0;
    }

    if (s->curr_vidx >= 0 && s->curr_vidx < VIDEO_SIZE) {
        xqc_delta_save_vid(d, s, s->curr_vidx);
        s->played_ts[s->curr_vidx] = 0.0;
        s->wall_ts[s->curr_vidx] = 0.0;
    }

    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        if (s->a[i].video_index == old_vid) {
            s->a[i].valid = 0;
            s->a[i].remain_bits = 0.0;
            s->a[i].total_bits = 0.0;
            s->a[i].buffered_media_s = 0.0;
            s->a[i].frame_duration_s = 0.0;
            s->a[i].rep_index = -1;
            s->a[i].bitrate_mbps = 0.0;
            s->a[i].first_frame_bits = 0.0;
            s->a[i].first_frame_duration_s = 0.0;
            s->a[i].first_frame_ready_prob = 0.0;
            s->a[i].first_frame_pending_bits = 0.0;
        }
    }

    xqc_smdp_fill_idle_slots_delta(player, s, B_slot_bps,
                                   B_total_bps, d);
}
