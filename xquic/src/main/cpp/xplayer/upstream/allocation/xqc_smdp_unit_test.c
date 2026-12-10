#include "xqc_smdp_candidate.h"
#include "xqc_smdp_allocation.h"
#include "xqc_smdp_abr_cache.h"
#include "xqc_smdp_eval.h"
#include "xqc_smdp_opt.h"
#include "xqc_smdp_switch.h"
#include "xplayer_ctx.h"
#include "xqc_abr_amphi.h"
#include "xqc_abr_bandwidth_estimator.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#define TEST_MBIT 1000000.0

static int g_failures = 0;
static int g_verbose = 0;

static const char *
test_onoff(int enabled)
{
    return enabled ? "on" : "off";
}

static void
test_print_case(const char *name)
{
    if (g_verbose) {
        printf("\n[CASE] %s\n", name);
    }
}

static void
test_print_slot(const xqc_smdp_state_t *s, int slot)
{
    if (!g_verbose || !s || slot < 0 || slot >= XQC_FIXED_K) return;

    const xqc_inflight_t *a = &s->a[slot];
    if (!a->valid) {
        printf("  slot[%d]: invalid\n", slot);
        return;
    }

    printf("  slot[%d]: video=%d chunk=%d rep=%d bitrate=%.3fMbps "
           "dur=%.3fs total=%.3fMbit remain=%.3fMbit buffered_media=%.3fs\n",
           slot, a->video_index, a->chunk_index, a->rep_index,
           a->bitrate_mbps, a->duration_s,
           a->total_bits / TEST_MBIT, a->remain_bits / TEST_MBIT,
           a->buffered_media_s);
}

static void
test_print_state(const char *label, const xqc_smdp_state_t *s)
{
    if (!g_verbose || !s) return;

    printf("  %s: k=%d curr=%d", label, s->k, s->curr_vidx);
    int start = s->curr_vidx;
    if (start < 0) start = 0;
    int end = start + s->k + 1;
    if (end > VIDEO_SIZE) end = VIDEO_SIZE;
    for (int v = start; v < end; ++v) {
        printf(" | V[%d] wall=%.3f played=%.3f buffer=%.3f last_rep=%d next=%d",
               v, s->wall_ts[v], s->played_ts[v], s->buffer_s[v],
               s->last_rep_index[v], s->layout_next_chunk[v]);
    }
    printf("\n");

    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        test_print_slot(s, i);
    }
}

static void
test_print_action(const char *label, const double B[XQC_FIXED_K], int k)
{
    if (!g_verbose || !B) return;
    printf("  %s:", label);
    for (int i = 0; i < k && i < XQC_FIXED_K; ++i) {
        printf(" slot%d=%.3fMbps", i, B[i] / TEST_MBIT);
    }
    printf("\n");
}

static void
test_print_eval(const char *label, const xqc_step_eval_t *ev)
{
    if (!g_verbose || !ev) return;
    printf("  %s: fin_slot=%d t_finish=%.6fs Psw=%.6f E_U=%.6fs "
           "rebuf=%.6fs ttff=%.6fs total=%.6fMbit waste=%.6fMbit "
           "waste_rate=%.6f qoe=%.6f\n",
           label, ev->fin_slot, ev->t_finish, ev->Psw, ev->E_U,
           ev->E_rebuf, ev->E_ttff, ev->E_total_bits / TEST_MBIT,
           ev->E_waste_bits / TEST_MBIT, ev->waste_rate, ev->E_qoe);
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
test_check_true(const char *name, int ok, const char *expr)
{
    if (!ok) {
        fprintf(stderr, "[FAIL] %s: %s\n", name, expr);
        g_failures++;
    }
}

static void
test_check_near(const char *name, double got, double expected, double tol,
                const char *expr)
{
    if (!isfinite(got) || fabs(got - expected) > tol) {
        test_fail(name, expr, got, expected, tol);
    }
}

static xqc_switch_model_t *
test_make_switch_model(double total_len_s, int uniform)
{
    if (!(total_len_s > 0.0)) total_len_s = 10.0;

    xqc_switch_model_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;

    double dt = 0.05;
    int nbin = (int)ceil(total_len_s / dt);
    if (nbin < 1) nbin = 1;

    m->total_len_s = total_len_s;
    m->dt = dt;
    m->grid_dt = dt;
    m->grid_n = nbin + 1;
    m->grid_cdf = calloc((size_t)m->grid_n, sizeof(double));
    m->grid_int_surv = calloc((size_t)m->grid_n, sizeof(double));
    if (!m->grid_cdf || !m->grid_int_surv) {
        xqc_switch_model_destroy(m);
        return NULL;
    }

    for (int i = 0; i < m->grid_n; ++i) {
        double t = (double)i * dt;
        if (t > total_len_s) t = total_len_s;
        m->grid_cdf[i] = uniform ? (t / total_len_s)
                                 : (t >= total_len_s ? 1.0 : 0.0);
        if (m->grid_cdf[i] < 0.0) m->grid_cdf[i] = 0.0;
        if (m->grid_cdf[i] > 1.0) m->grid_cdf[i] = 1.0;
    }
    m->grid_cdf[m->grid_n - 1] = 1.0;

    m->grid_int_surv[0] = 0.0;
    for (int i = 1; i < m->grid_n; ++i) {
        double t0 = (double)(i - 1) * dt;
        double t1 = (double)i * dt;
        if (t0 > total_len_s) t0 = total_len_s;
        if (t1 > total_len_s) t1 = total_len_s;
        double h = t1 - t0;
        double s0 = 1.0 - m->grid_cdf[i - 1];
        double s1 = 1.0 - m->grid_cdf[i];
        m->grid_int_surv[i] = m->grid_int_surv[i - 1]
                            + 0.5 * (s0 + s1) * h;
    }

    return m;
}

typedef struct smdp_test_fixture_s {
    xqc_player_ctx_t player;
    xqc_abr_ctx_t abr;
    xqc_video_ctx_t videos[VIDEO_SIZE];
    xqc_switch_model_t *models[VIDEO_SIZE];
} smdp_test_fixture_t;

static xqc_sw_prefix_cache_t
test_build_switch_cache(const smdp_test_fixture_t *f,
                        const xqc_smdp_state_t *s,
                        double u_need);

static void
test_fixture_init(smdp_test_fixture_t *f)
{
    memset(f, 0, sizeof(*f));

    f->player.abr = &f->abr;
    f->player.duration = 2.0;
    f->player.config.smdp_k = 3;
    f->player.config.smdp_horizon = 3;
    f->player.config.download_video_count = VIDEO_SIZE;
    atomic_store(&f->player.curr_index, 0);

    f->abr.bitrate_nums = 3;
    f->abr.bitrates[0] = 1000.0;
    f->abr.bitrates[1] = 2000.0;
    f->abr.bitrates[2] = 3000.0;

    for (int i = 0; i < VIDEO_SIZE; ++i) {
        f->models[i] = test_make_switch_model(100.0, 0);
        f->videos[i].player = &f->player;
        f->videos[i].switch_model = f->models[i];
        f->videos[i].smdp_switch_model = NULL;
        f->videos[i].chunk_count = 20;
        f->videos[i].consumed_index = -1;
        f->videos[i].last_rep_index = 0;
        atomic_store(&f->videos[i].state, XQC_VIDEO_PAUSING);
        f->player.videos[i] = &f->videos[i];
    }
}

static void
test_fixture_set_uniform(smdp_test_fixture_t *f, int vid, double total_len_s)
{
    if (!f || vid < 0 || vid >= VIDEO_SIZE) return;
    xqc_switch_model_destroy(f->models[vid]);
    f->models[vid] = test_make_switch_model(total_len_s, 1);
    f->videos[vid].switch_model = f->models[vid];
}

static int
test_fixture_set_switch_file(smdp_test_fixture_t *f, int vid,
                             const char *switch_file)
{
    if (!f || vid < 0 || vid >= VIDEO_SIZE || !switch_file
        || switch_file[0] == '\0' || strcmp(switch_file, "-") == 0)
    {
        return 0;
    }

    xqc_switch_model_t *m = xqc_switch_model_create_from_file(switch_file);
    if (!m) {
        fprintf(stderr,
                "warning: failed to load switch model for video=%d from %s\n",
                vid, switch_file);
        return -1;
    }

    xqc_switch_model_destroy(f->models[vid]);
    f->models[vid] = m;
    f->videos[vid].switch_model = m;
    f->videos[vid].smdp_switch_model = NULL;
    return 1;
}

static void
test_fixture_cleanup(smdp_test_fixture_t *f)
{
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        xqc_video_chunks_free(&f->videos[i]);
        xqc_switch_model_destroy(f->models[i]);
        f->models[i] = NULL;
    }
}

static xqc_smdp_state_t
test_base_state(int k, int curr)
{
    xqc_smdp_state_t s;
    memset(&s, 0, sizeof(s));
    s.k = k;
    s.curr_vidx = curr;
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        s.last_rep_index[i] = 0;
        s.layout_next_chunk[i] = 0;
    }
    return s;
}

static void
test_set_slot(xqc_smdp_state_t *s, int slot, int vid, int chunk,
              int rep, double mbps, double duration_s,
              double total_bits, double remain_bits)
{
    xqc_inflight_t *a = &s->a[slot];
    memset(a, 0, sizeof(*a));
    a->valid = 1;
    a->video_index = vid;
    a->chunk_index = chunk;
    a->rep_index = rep;
    a->bitrate_mbps = mbps;
    a->duration_s = duration_s;
    a->total_bits = total_bits;
    a->remain_bits = remain_bits;
}

typedef struct smdp_log_video_s {
    int seen;
    int idx;
    char state[32];
    double wall_s;
    double played_s;
    double video_ts_s;
    double buffer_s;
    int consumed;
    int trans;
    int last_rep;
    int next_pending;
    int first_inflight;
    int chunk_count;
    uint64_t stream_id;
    int switch_id;
    char switch_file[1024];
} smdp_log_video_t;

typedef struct smdp_log_chunk_s {
    int seen;
    int video;
    int chunk;
    char state[32];
    int rep;
    double bitrate_mbps;
    size_t request_size;
    size_t recv_size;
    size_t remain_size;
    double done_ratio;
    uint64_t request_seq;
    int first_frame_ready;
    int pipeline_triggered;
} smdp_log_chunk_t;

typedef struct smdp_log_alloc_s {
    int seen;
    int slot;
    int video;
    int chunk;
    double ratio;
    double bw_mbps;
} smdp_log_alloc_t;

typedef struct smdp_log_replay_s {
    int have_input;
    uint64_t version;

    double bandwidth_mbps;
    int horizon;
    double delay_s;
    int curr;
    int k;
    double duration_s;
    int download_videos;
    int first_chunk_done;
    uint64_t next_req_seq;

    int rate_count;
    double rates_mbps[MAX_BITRATES];

    smdp_log_video_t videos[VIDEO_SIZE];
    smdp_log_chunk_t chunks[VIDEO_SIZE * 8];
    int chunk_count;

    smdp_log_alloc_t allocs[XQC_FIXED_K];
    int alloc_count;
} smdp_log_replay_t;

static const char *
test_find_payload(const char *line, const char *tag)
{
    if (!line || !tag) return NULL;
    const char *p = strstr(line, tag);
    if (!p) return NULL;
    return p + strlen(tag);
}

static xqc_video_state_t
test_parse_video_state(const char *state)
{
    if (!state) return XQC_VIDEO_PAUSING;
    if (strcmp(state, "TRANSMITTING") == 0) return XQC_VIDEO_TRANSMITTING;
    if (strcmp(state, "FINISH") == 0) return XQC_VIDEO_FINISH;
    return XQC_VIDEO_PAUSING;
}

static xqc_chunk_state_t
test_parse_chunk_state(const char *state)
{
    if (!state) return XQC_CHUNK_PENDING;
    if (strcmp(state, "INFLIGHT") == 0) return XQC_CHUNK_INFLIGHT;
    if (strcmp(state, "INIT_FINISH") == 0) return XQC_CHUNK_INIT_FINISH;
    if (strcmp(state, "DOWNLOADED") == 0) return XQC_CHUNK_DOWNLOADED;
    return XQC_CHUNK_PENDING;
}

static void
test_log_replay_init(smdp_log_replay_t *r)
{
    memset(r, 0, sizeof(*r));
    r->curr = -1;
    r->k = XQC_SMDP_DEFAULT_K;
    r->duration_s = 2.0;
    r->download_videos = VIDEO_SIZE;
    for (int i = 0; i < VIDEO_SIZE; ++i) {
        r->videos[i].switch_id = -1;
    }
}

static void
test_log_replay_copy(smdp_log_replay_t *dst,
                     const smdp_log_replay_t *src,
                     uint64_t version)
{
    *dst = *src;
    dst->version = version;
}

static int
test_parse_player_input_line(const char *line, smdp_log_replay_t *r)
{
    const char *p = test_find_payload(line, "PLAYER_INPUT ");
    if (!p || !r) return 0;

    test_log_replay_init(r);
    unsigned long long next_seq = 0;
    int n = sscanf(p,
                   "B=%lfMbps horizon=%d delay=%lfs curr=%d "
                   "k=%d duration=%lfs download_videos=%d "
                   "first_chunk_done=%d next_req_seq=%llu",
                   &r->bandwidth_mbps, &r->horizon, &r->delay_s,
                   &r->curr, &r->k, &r->duration_s, &r->download_videos,
                   &r->first_chunk_done, &next_seq);
    if (n == 9) {
        r->next_req_seq = (uint64_t)next_seq;
        r->have_input = 1;
        return 1;
    }
    r->have_input = 0;
    return -1;
}

static int
test_parse_player_rate_line(const char *line, smdp_log_replay_t *r)
{
    const char *p = test_find_payload(line, "PLAYER_RATE ");
    if (!p || !r || !r->have_input) return 0;

    int idx = -1;
    double mbps = 0.0;
    if (sscanf(p, "idx=%d bitrate=%lfMbps", &idx, &mbps) != 2) return -1;
    if (idx < 0 || idx >= MAX_BITRATES) return -1;
    r->rates_mbps[idx] = mbps;
    if (idx + 1 > r->rate_count) r->rate_count = idx + 1;
    return 1;
}

static int
test_parse_player_video_line(const char *line, smdp_log_replay_t *r)
{
    const char *p = test_find_payload(line, "PLAYER_VIDEO ");
    if (!p || !r || !r->have_input) return 0;

    smdp_log_video_t v;
    memset(&v, 0, sizeof(v));
    v.switch_id = -1;
    unsigned long long stream = 0;
    int n = sscanf(p,
                   "idx=%d state=%31s wall=%lfs played=%lfs "
                   "video_ts=%lfs buffer=%lfs consumed=%d trans=%d "
                   "last_rep=%d next_pending=%d first_inflight=%d "
                   "chunk_count=%d stream=%llu",
                   &v.idx, v.state, &v.wall_s, &v.played_s,
                   &v.video_ts_s, &v.buffer_s, &v.consumed, &v.trans,
                   &v.last_rep, &v.next_pending, &v.first_inflight,
                   &v.chunk_count, &stream);
    if (n != 13) return -1;
    if (v.idx < 0 || v.idx >= VIDEO_SIZE) return -1;
    v.stream_id = (uint64_t)stream;
    const char *sid = strstr(p, " switch_id=");
    if (sid) {
        (void)sscanf(sid, " switch_id=%d", &v.switch_id);
    }
    const char *sf = strstr(p, " switch_file=");
    if (sf) {
        sf += strlen(" switch_file=");
        size_t len = strcspn(sf, " \t\r\n");
        if (len >= sizeof(v.switch_file)) len = sizeof(v.switch_file) - 1;
        memcpy(v.switch_file, sf, len);
        v.switch_file[len] = '\0';
    }
    v.seen = 1;
    r->videos[v.idx] = v;
    return 1;
}

static int
test_parse_player_chunk_line(const char *line, smdp_log_replay_t *r)
{
    const char *p = test_find_payload(line, "PLAYER_CHUNK ");
    if (!p || !r || !r->have_input) return 0;
    if (r->chunk_count >= (int)(sizeof(r->chunks) / sizeof(r->chunks[0]))) {
        return -1;
    }

    smdp_log_chunk_t c;
    memset(&c, 0, sizeof(c));
    unsigned long long seq = 0;
    int n = sscanf(p,
                   "video=%d chunk=%d state=%31s rep=%d bitrate=%lfMbps "
                   "request=%zu recv=%zu remain=%zu done=%lf "
                   "request_seq=%llu first_frame_ready=%d pipeline=%d",
                   &c.video, &c.chunk, c.state, &c.rep, &c.bitrate_mbps,
                   &c.request_size, &c.recv_size, &c.remain_size,
                   &c.done_ratio, &seq, &c.first_frame_ready,
                   &c.pipeline_triggered);
    if (n != 12) return -1;
    c.request_seq = (uint64_t)seq;
    c.seen = 1;
    r->chunks[r->chunk_count++] = c;
    return 1;
}

static int
test_parse_alloc_video_line(const char *line, smdp_log_replay_t *r)
{
    const char *p = test_find_payload(line, "ALLOC_VIDEO ");
    if (!p || !r || !r->have_input) return 0;
    if (r->alloc_count >= XQC_FIXED_K) return -1;

    smdp_log_alloc_t a;
    memset(&a, 0, sizeof(a));
    int n = sscanf(p, "slot=%d video=%d chunk=%d ratio=%lf bw=%lfMbps",
                   &a.slot, &a.video, &a.chunk, &a.ratio, &a.bw_mbps);
    if (n != 5) return -1;
    a.seen = 1;
    r->allocs[r->alloc_count++] = a;
    return 1;
}

static int
test_parse_client_version_line(const char *line, uint64_t *version)
{
    const char *p = strstr(line, "CLIENT QoE Allocation]");
    if (!p) return 0;
    p = strstr(p, "version=");
    if (!p) return 0;
    p += strlen("version=");

    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p) return -1;
    *version = (uint64_t)v;
    return 1;
}

static int
test_load_replay_from_log(const char *path,
                          uint64_t version,
                          smdp_log_replay_t *out)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        perror(path);
        return -1;
    }

    smdp_log_replay_t curr;
    test_log_replay_init(&curr);

    char line[8192];
    int malformed = 0;
    while (fgets(line, sizeof(line), fp)) {
        int rc = test_parse_player_input_line(line, &curr);
        if (rc < 0) malformed++;
        if (rc != 0) continue;

        rc = test_parse_player_rate_line(line, &curr);
        if (rc < 0) malformed++;
        if (rc != 0) continue;

        rc = test_parse_player_video_line(line, &curr);
        if (rc < 0) malformed++;
        if (rc != 0) continue;

        rc = test_parse_player_chunk_line(line, &curr);
        if (rc < 0) malformed++;
        if (rc != 0) continue;

        rc = test_parse_alloc_video_line(line, &curr);
        if (rc < 0) malformed++;
        if (rc != 0) continue;

        uint64_t v = 0;
        rc = test_parse_client_version_line(line, &v);
        if (rc < 0) malformed++;
        if (rc > 0 && v == version) {
            if (!curr.have_input) {
                fclose(fp);
                fprintf(stderr,
                        "version=%" PRIu64 " found, but no preceding "
                        "SMDP_IO PLAYER_INPUT block was found\n",
                        version);
                return -1;
            }
            test_log_replay_copy(out, &curr, version);
            fclose(fp);
            if (malformed > 0) {
                fprintf(stderr, "warning: ignored %d malformed SMDP_IO lines\n",
                        malformed);
            }
            return 0;
        }
    }

    fclose(fp);
    fprintf(stderr,
            "version=%" PRIu64 " with SMDP_IO snapshot not found in %s\n",
            version, path);
    return -1;
}

static void
test_print_log_replay(const smdp_log_replay_t *r)
{
    printf("[REPLAY] version=%" PRIu64 " B=%.9fMbps horizon=%d "
           "delay=%.9fs curr=%d k=%d duration=%.9fs\n",
           r->version, r->bandwidth_mbps, r->horizon, r->delay_s,
           r->curr, r->k, r->duration_s);
    printf("[REPLAY] download_videos=%d first_chunk_done=%d "
           "next_req_seq=%" PRIu64 " rates=%d chunks=%d expected_allocs=%d\n",
           r->download_videos, r->first_chunk_done, r->next_req_seq,
           r->rate_count, r->chunk_count, r->alloc_count);

    if (r->rate_count > 0) {
        printf("[REPLAY] ladder:");
        for (int i = 0; i < r->rate_count; ++i) {
            printf(" %d=%.9fMbps", i, r->rates_mbps[i]);
        }
        printf("\n");
    }

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        if (!r->videos[v].seen) continue;
        const smdp_log_video_t *lv = &r->videos[v];
        printf("[REPLAY] video=%d state=%s wall=%.9f played=%.9f "
               "video_ts=%.9f buffer=%.9f last_rep=%d next_pending=%d "
               "first_inflight=%d switch_id=%d switch_file=%s\n",
               v, lv->state, lv->wall_s, lv->played_s, lv->video_ts_s,
               lv->buffer_s, lv->last_rep, lv->next_pending,
               lv->first_inflight, lv->switch_id,
               lv->switch_file[0] ? lv->switch_file : "-");
    }

    for (int i = 0; i < r->chunk_count; ++i) {
        const smdp_log_chunk_t *c = &r->chunks[i];
        printf("[REPLAY] chunk=(v=%d,c=%d) state=%s rep=%d "
               "bitrate=%.9fMbps request=%zu recv=%zu remain=%zu "
               "done=%.9f seq=%" PRIu64 "\n",
               c->video, c->chunk, c->state, c->rep, c->bitrate_mbps,
               c->request_size, c->recv_size, c->remain_size,
               c->done_ratio, c->request_seq);
    }
}

static void
test_apply_replay_rates(smdp_test_fixture_t *f, const smdp_log_replay_t *r)
{
    int n = r->rate_count;
    if (n <= 0) {
        static const double fallback_mbps[] = {
            0.300, 0.750, 1.200, 1.850, 2.850, 4.300, 7.500
        };
        n = (int)(sizeof(fallback_mbps) / sizeof(fallback_mbps[0]));
        for (int i = 0; i < n; ++i) {
            f->abr.bitrates[i] = fallback_mbps[i] * 1000.0;
        }
        f->abr.bitrate_nums = n;
        return;
    }

    if (n > MAX_BITRATES) n = MAX_BITRATES;
    f->abr.bitrate_nums = n;
    for (int i = 0; i < n; ++i) {
        double mbps = r->rates_mbps[i];
        if (!(mbps > 0.0) || !isfinite(mbps)) mbps = 0.3;
        f->abr.bitrates[i] = mbps * 1000.0;
    }
}

static void
test_fixture_ensure_chunks(smdp_test_fixture_t *f, int vid, int chunk_count)
{
    if (!f || vid < 0 || vid >= VIDEO_SIZE) return;
    if (chunk_count <= 0) chunk_count = 1;

    xqc_video_ctx_t *video = &f->videos[vid];
    if (video->chunks && video->chunk_count >= chunk_count) return;

    xqc_video_chunks_free(video);
    video->chunks = calloc((size_t)chunk_count, sizeof(xqc_chunk_t *));
    video->chunk_count = chunk_count;
}

static xqc_chunk_t *
test_fixture_ensure_chunk(smdp_test_fixture_t *f, int vid, int chunk)
{
    if (!f || vid < 0 || vid >= VIDEO_SIZE || chunk < 0) return NULL;
    xqc_video_ctx_t *video = &f->videos[vid];
    if (!video->chunks || chunk >= video->chunk_count) {
        test_fixture_ensure_chunks(f, vid, chunk + 1);
    }
    if (!video->chunks) return NULL;
    if (!video->chunks[chunk]) {
        video->chunks[chunk] = calloc(1, sizeof(xqc_chunk_t));
    }
    return video->chunks[chunk];
}

static void
test_apply_log_replay_to_fixture(smdp_test_fixture_t *f,
                                 const smdp_log_replay_t *r)
{
    f->player.duration = r->duration_s > 0.0 ? r->duration_s : 2.0;
    f->player.config.smdp_k = r->k;
    f->player.config.smdp_horizon = r->horizon;
    f->player.config.download_video_count =
        r->download_videos > 0 ? r->download_videos : VIDEO_SIZE;
    if (f->player.config.download_video_count > VIDEO_SIZE) {
        f->player.config.download_video_count = VIDEO_SIZE;
    }
    f->player.config.enable_smdp_allocation = 1;
    f->player.config.amphi_min_play_prob = 0.0;
    atomic_store(&f->player.curr_index, r->curr);
    atomic_store(&f->player.first_chunk_completed, r->first_chunk_done);
    atomic_store(&f->player.next_request_seq, r->next_req_seq);

    test_apply_replay_rates(f, r);

    for (int v = 0; v < VIDEO_SIZE; ++v) {
        if (!r->videos[v].seen) continue;
        const smdp_log_video_t *lv = &r->videos[v];
        xqc_video_ctx_t *video = &f->videos[v];
        (void)test_fixture_set_switch_file(f, v, lv->switch_file);
        video->wall_ts = lv->wall_s;
        video->played_ts = lv->played_s;
        video->video_ts = lv->video_ts_s;
        video->buffered_time = lv->buffer_s;
        video->consumed_index = lv->consumed;
        video->trans_index = lv->trans;
        video->last_rep_index = lv->last_rep;
        video->stream_id = lv->stream_id;
        atomic_store(&video->state, test_parse_video_state(lv->state));

        int count = lv->chunk_count > 0 ? lv->chunk_count : 1;
        if (lv->next_pending >= count) count = lv->next_pending + 1;
        if (lv->first_inflight >= count) count = lv->first_inflight + 1;
        test_fixture_ensure_chunks(f, v, count);

        for (int c = 0; c < lv->next_pending && c < video->chunk_count; ++c) {
            xqc_chunk_t *chunk = test_fixture_ensure_chunk(f, v, c);
            if (!chunk) continue;
            atomic_store(&chunk->state, XQC_CHUNK_DOWNLOADED);
            if (chunk->request_size == 0) {
                int rep = lv->last_rep >= 0 ? lv->last_rep : 0;
                if (rep >= f->abr.bitrate_nums) rep = f->abr.bitrate_nums - 1;
                if (rep < 0) rep = 0;
                double mbps = xqc_abr_ladder_mbps_at(&f->player, rep);
                chunk->request_size =
                    (size_t)(mbps * TEST_MBIT * f->player.duration / 8.0);
                chunk->recv_size = chunk->request_size;
            }
        }
    }

    for (int i = 0; i < r->chunk_count; ++i) {
        const smdp_log_chunk_t *lc = &r->chunks[i];
        xqc_chunk_t *chunk =
            test_fixture_ensure_chunk(f, lc->video, lc->chunk);
        if (!chunk) continue;

        chunk->request_size = lc->request_size;
        chunk->recv_size = lc->recv_size;
        chunk->request_seq = lc->request_seq;
        atomic_store(&chunk->first_frame_ready, lc->first_frame_ready);
        atomic_store(&chunk->pipeline_triggered, lc->pipeline_triggered);
        atomic_store(&chunk->state, test_parse_chunk_state(lc->state));
    }
}

static double
test_state_tfin_upper_bound(const xqc_smdp_state_t *s, double B_total_bps)
{
    if (!s || B_total_bps <= XQC_EPS) return 1.0;
    double sum = 0.0;
    int valid = 0;
    int k = xqc_smdp_clamp_k(s->k);
    for (int i = 0; i < k; ++i) {
        if (!s->a[i].valid) continue;
        sum += s->a[i].remain_bits;
        valid++;
    }
    if (valid <= 0 || sum <= 0.0) return 1.0;
    return sum / B_total_bps;
}

static int
test_run_log_replay(const char *path, uint64_t version)
{
    smdp_log_replay_t replay;
    if (test_load_replay_from_log(path, version, &replay) != 0) {
        return 1;
    }

    test_print_log_replay(&replay);

    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_apply_log_replay_to_fixture(&f, &replay);

    double B_total_bps = replay.bandwidth_mbps * TEST_MBIT;
    xqc_smdp_state_t s;
    xqc_smdp_state_init_from_player(&s, &f.player, B_total_bps);

    int old_verbose = g_verbose;
    g_verbose = 1;
    test_print_state("RECONSTRUCTED root state", &s);

    double bestB[XQC_FIXED_K] = {0.0};
    xqc_bb_ctx_t bb = { .best_score = -DBL_MAX };
    xqc_smdp_abr_cache_reset();
    xqc_value_t v = xqc_smdp_opt_value_bb(&f.player, &s, B_total_bps,
                                          replay.horizon, replay.delay_s,
                                          bestB, &bb);
    test_print_action("OPT best action", bestB, xqc_smdp_clamp_k(s.k));

    xqc_sw_prefix_cache_t swc = test_build_switch_cache(
        &f, &s, test_state_tfin_upper_bound(&s, B_total_bps));
    xqc_step_eval_t ev;
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc, B_total_bps,
                                    bestB, &ev);
    test_print_eval("ONE_STEP eval for best action", &ev);
    xqc_sw_cache_reset(&swc);

    printf("[REPLAY] OPT value Q=%.9f D=%.9fMbit W=%.9fMbit "
           "T=%.9fs U=%.9f score=%.9f objective=%.9f bb=%.9f\n",
           v.Q, v.D / TEST_MBIT, v.W / TEST_MBIT, v.T, v.U,
           v.score, v.objective, bb.best_score);

    double out_Bi[VIDEO_SIZE] = {0.0};
    int wrote = xqc_player_allocate_bandwidth_smdp(
        &f.player, B_total_bps, out_Bi, replay.horizon, replay.delay_s);
    printf("[REPLAY] allocation wrote=%d\n", wrote);

    for (int i = 0; i < replay.alloc_count; ++i) {
        const smdp_log_alloc_t *a = &replay.allocs[i];
        double got = (a->video >= 0 && a->video < VIDEO_SIZE)
                   ? out_Bi[a->video] : 0.0;
        printf("[REPLAY] compare video=%d chunk=%d expected=%.9f got=%.9f "
               "diff=%+.9f\n",
               a->video, a->chunk, a->ratio, got, got - a->ratio);
    }

    for (int vid = 0; vid < VIDEO_SIZE; ++vid) {
        if (out_Bi[vid] > 0.0) {
            printf("[REPLAY] output video=%d ratio=%.9f bw=%.9fMbps\n",
                   vid, out_Bi[vid], out_Bi[vid] * replay.bandwidth_mbps);
        }
    }

    g_verbose = old_verbose;
    test_fixture_cleanup(&f);
    return 0;
}

static xqc_sw_prefix_cache_t
test_build_switch_cache(const smdp_test_fixture_t *f,
                        const xqc_smdp_state_t *s,
                        double u_need)
{
    xqc_sw_prefix_cache_t swc;
    memset(&swc, 0, sizeof(swc));
    const xqc_switch_model_t *m = xqc_get_switch_model(&f->player,
                                                       s->curr_vidx);
    int ok = xqc_sw_cache_build(&swc, m, s->wall_ts[s->curr_vidx], u_need);
    test_check_true("switch_cache", ok == 0, "xqc_sw_cache_build succeeds");
    return swc;
}

typedef struct candidate_check_s {
    int count;
    double B;
    int k;
} candidate_check_t;

static void
test_candidate_cb(void *user_data, const double action[XQC_FIXED_K])
{
    candidate_check_t *c = user_data;
    double sum = 0.0;
    for (int i = 0; i < XQC_FIXED_K; ++i) {
        if (i >= c->k) {
            test_check_near("candidate_generation", action[i], 0.0, 1e-6,
                            "inactive slot bandwidth is zero");
        }
        sum += action[i];
        test_check_true("candidate_generation", action[i] >= -1e-6,
                        "candidate bandwidth is non-negative");
    }
    test_check_near("candidate_generation", sum, c->B, 1e-3,
                    "candidate bandwidth sums to total");
    c->count++;
}

static void
test_candidate_generation(void)
{
    test_print_case("candidate_generation");
    xqc_smdp_state_t s = test_base_state(2, 0);
    test_set_slot(&s, 0, 0, 1, 1, 2.0, 2.0, 4.0 * TEST_MBIT, 4.0 * TEST_MBIT);
    test_set_slot(&s, 1, 1, 1, 1, 2.0, 2.0, 4.0 * TEST_MBIT, 4.0 * TEST_MBIT);

    candidate_check_t c = { .B = 2.0 * TEST_MBIT, .k = 2 };
    test_print_state("INPUT state", &s);
    if (g_verbose) {
        printf("  INPUT total_bandwidth=%.3fMbps root_max_candidates=%d\n",
               c.B / TEST_MBIT, XQC_SMDP_ROOT_MAX_CANDIDATES);
    }
    int ret = xqc_smdp_generate_candidates(&s, c.B, NULL,
                                           test_candidate_cb, &c);
    int expected = XQC_SMDP_ROOT_MAX_CANDIDATES >= 2
                 ? XQC_SMDP_ROOT_MAX_CANDIDATES : 1;
    if (g_verbose) {
        printf("  OUTPUT generated=%d callback_count=%d\n", ret, c.count);
        printf("  EXPECT generated=%d, every action non-negative and sums to %.3fMbps\n",
               expected, c.B / TEST_MBIT);
    }
    test_check_true("candidate_generation", ret == c.count,
                    "return count matches callback count");
    test_check_true("candidate_generation", c.count == expected,
                    "two-stream root grid count matches configured cap");
}

static void
test_zero_based_chunk_probability(void)
{
    test_print_case("zero_based_chunk_probability");
    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 1, 10.0);

    xqc_smdp_state_t s = test_base_state(1, 0);
    double dur = 2.0;

    double seen0 = xqc_prob_chunk_seen_cached(&f.player, &s, 1, 0, dur);
    double seen1 = xqc_prob_chunk_seen_cached(&f.player, &s, 1, 1, dur);
    double seen2 = xqc_prob_chunk_seen_cached(&f.player, &s, 1, 2, dur);
    double used0 = xqc_prob_chunk_used(&f.player, &s, 1, 0, dur);
    double used1 = xqc_prob_chunk_used(&f.player, &s, 1, 1, dur);
    if (g_verbose) {
        printf("  INPUT future video=1 uniform_switch=[0,10] chunk_dur=2.000s\n");
        printf("  OUTPUT seen: chunk0=%.6f chunk1=%.6f chunk2=%.6f\n",
               seen0, seen1, seen2);
        printf("  OUTPUT used: chunk0=%.6f chunk1=%.6f\n", used0, used1);
        printf("  EXPECT seen uses starts {0,2,4}s => {1.0,0.8,0.6}; "
               "used uses ends {2,4}s => {0.8,0.6}\n");
    }
    test_check_near("zero_based_seen", xqc_prob_chunk_seen_cached(&f.player, &s, 1, 0, dur),
                    1.0, 1e-6, "future chunk0 starts at 0s");
    test_check_near("zero_based_seen", xqc_prob_chunk_seen_cached(&f.player, &s, 1, 1, dur),
                    0.8, 1e-6, "future chunk1 starts at 2s");
    test_check_near("zero_based_seen", xqc_prob_chunk_seen_cached(&f.player, &s, 1, 2, dur),
                    0.6, 1e-6, "future chunk2 starts at 4s");

    test_check_near("zero_based_used", xqc_prob_chunk_used(&f.player, &s, 1, 0, dur),
                    0.8, 1e-6, "future chunk0 ends at 2s");
    test_check_near("zero_based_used", xqc_prob_chunk_used(&f.player, &s, 1, 1, dur),
                    0.6, 1e-6, "future chunk1 ends at 4s");

    s.curr_vidx = 1;
    s.wall_ts[1] = 1.0;
    double curr_seen1 = xqc_prob_chunk_seen_cached(&f.player, &s, 1, 1, dur);
    if (g_verbose) {
        printf("  INPUT current video=1 wall_ts=1.000s chunk1 start=2.000s\n");
        printf("  OUTPUT current_seen_chunk1=%.6f\n", curr_seen1);
        printf("  EXPECT conditional survival=(1-0.2)/(1-0.1)=%.6f\n",
               (1.0 - 0.2) / (1.0 - 0.1));
    }
    test_check_near("zero_based_seen_current",
                    xqc_prob_chunk_seen_cached(&f.player, &s, 1, 1, dur),
                    (1.0 - 0.2) / (1.0 - 0.1), 1e-6,
                    "current chunk1 uses survival conditional on wall_ts");

    test_fixture_cleanup(&f);
}

static void
test_bitrate_reward_matches_reported_qoe(void)
{
    test_print_case("bitrate_reward_matches_reported_qoe");

    const double bitrate_mbps = 4.3;
    double reward_1s = xqc_abr_bitrate_reward_mbps(bitrate_mbps, 1.0);
    double reward_2s = xqc_abr_bitrate_reward_mbps(bitrate_mbps, 2.0);
    double reward_4s = xqc_abr_bitrate_reward_mbps(bitrate_mbps, 4.0);
    double switch_penalty = xqc_abr_switch_penalty_mbps(bitrate_mbps);

    if (g_verbose) {
        printf("  INPUT bitrate=%.3fMbps durations={1,2,4}s norm=%ds\n",
               bitrate_mbps, XQC_NORM_DURATION);
        printf("  OUTPUT rewards={%.3f,%.3f,%.3f}\n",
               reward_1s, reward_2s, reward_4s);
        printf("  OUTPUT duration-independent switch penalty=%.3f\n",
               switch_penalty);
        printf("  EXPECT bitrate*media_duration/norm={2.150,4.300,8.600}\n");
        printf("  EXPECT abs(bitrate_delta)=4.300 for every chunk duration\n");
    }

    test_check_near("bitrate_reward_1s", reward_1s, 2.15, 1e-9,
                    "one-second media earns half of a two-second unit");
    test_check_near("bitrate_reward_2s", reward_2s, 4.30, 1e-9,
                    "two-second media preserves the existing QoE scale");
    test_check_near("bitrate_reward_4s", reward_4s, 8.60, 1e-9,
                    "four-second media earns two normalized units");
    test_check_near("switch_penalty", switch_penalty, 4.30, 1e-9,
                    "switch cost is independent of chunk duration");
}

static void
test_per_video_rebuffer_penalty_uses_local_ladder(void)
{
    const char *name = "per-video rebuffer penalty uses local ladder";
    test_print_case(name);

    smdp_test_fixture_t f;
    test_fixture_init(&f);

    static const int rep_counts[] = {3, 2, 3};
    static const double ladders[][3] = {
        {500.0, 1300.0, 4200.0},
        {600.0, 5500.0, 0.0},
        {700.0, 3500.0, 6500.0},
    };
    for (int video = 0; video < 3; ++video) {
        f.videos[video].rep_count = rep_counts[video];
        for (int rep = 0; rep < rep_counts[video]; ++rep) {
            f.videos[video].rep_bitrates_kbps[rep] = ladders[video][rep];
        }
    }

    double global_max = xqc_abr_ladder_max_mbps(&f.player);
    test_check_near(name, global_max, 6.5, 1e-9,
                    "playlist maximum is 6.5 Mbps");
    test_check_near(name,
        xqc_abr_video_max_bitrate_mbps(&f.player, 0, global_max),
        4.2, 1e-9,
        "video 0 ignores a larger global fallback when metadata exists");
    test_check_near(name,
        xqc_abr_video_max_bitrate_mbps(&f.player, 1, global_max),
        5.5, 1e-9,
        "video 1 uses its own maximum");
    test_check_near(name,
        xqc_abr_video_max_bitrate_mbps(&f.player, 2, global_max),
        6.5, 1e-9,
        "video 2 uses its own maximum");
    test_check_near(name,
        xqc_abr_video_max_bitrate_mbps(&f.player, 3, 4.3),
        4.3, 1e-9,
        "fallback is used only when local metadata is unavailable");
    test_check_near(name,
        xqc_abr_player_min_media_bitrate_mbps(&f.player, 1.0),
        0.5, 1e-9,
        "playlist minimum comes from media metadata");

    xqc_request_state_t requests[4];
    memset(requests, 0, sizeof(requests));
    requests[0].video_index = 0;
    requests[1].video_index = 2;
    requests[1].is_inflight = 1;
    requests[2].video_index = 1;
    requests[3].video_index = 2;
    xqc_request_queue_t queue = {
        .data = requests,
        .capacity = 4,
        .head = 0,
        .tail = 0,
        .size = 4,
    };
    int pending_rep_counts[3] = {0};
    int pending_count = xqc_abr_request_queue_local_rep_counts(
        &f.player, &queue, 4, pending_rep_counts, 3);
    test_check_true(name, pending_count == 3,
                    "Amphi enumerates the three pending requests");
    test_check_true(name,
        pending_rep_counts[0] == 3
        && pending_rep_counts[1] == 2
        && pending_rep_counts[2] == 3,
        "each pending request keeps its video's local action cardinality");

    test_fixture_cleanup(&f);
}

static void
test_max_error_sample_filter_switch(void)
{
    const char *name = "max_error_sample_filter_switch";
    test_print_case(name);

    xqc_abr_bandwidth_estimator_t est;
    xqc_abr_bw_estimator_init(&est);

    xqc_abr_bandwidth_update_t first;
    (void)xqc_abr_bw_update(&est, 10.0, MIN_BW_Mbps, 0, &first);
    test_check_true(name, !first.discarded && est.tp_len == 1,
                    "initial sample enters the throughput window");

    xqc_abr_bandwidth_update_t high_error;
    (void)xqc_abr_bw_update(&est, 0.5, MIN_BW_Mbps, 0, &high_error);
    test_check_true(name,
                    high_error.uncapped_relative_error
                        >= XQC_ABR_MAX_RELATIVE_ERROR,
                    "second sample exceeds the relative-error threshold");
#if XQC_ABR_SKIP_MAX_ERROR_SAMPLE
    test_check_true(name, high_error.discarded && est.tp_len == 1,
                    "enabled filter discards the first high-error sample");
#else
    test_check_true(name, !high_error.discarded && est.tp_len == 2,
                    "disabled filter keeps the high-error sample");
#endif
}

static void
test_smdp_bitrate_reward_uses_media_duration(void)
{
    test_print_case("smdp_bitrate_reward_uses_media_duration");
    smdp_test_fixture_t f;
    test_fixture_init(&f);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.wall_ts[0] = 1.0;
    s.played_ts[0] = 1.0;
    s.buffer_s[0] = 20.0;
    xqc_sw_prefix_cache_t swc = test_build_switch_cache(&f, &s, 3.0);
    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT};
    xqc_step_eval_t ev_1s;
    xqc_step_eval_t ev_2s;

    test_set_slot(&s, 0, 0, 1, 0, 1.0, 1.0,
                  1.0 * TEST_MBIT, 1.0 * TEST_MBIT);
    xqc_eval_one_step_strict_cached(
        &f.player, &s, &swc, B[0], B, &ev_1s);

    test_set_slot(&s, 0, 0, 1, 0, 1.0, 2.0,
                  2.0 * TEST_MBIT, 2.0 * TEST_MBIT);
    xqc_eval_one_step_strict_cached(
        &f.player, &s, &swc, B[0], B, &ev_2s);

    if (g_verbose) {
        test_print_eval("OUTPUT one-second chunk", &ev_1s);
        test_print_eval("OUTPUT two-second chunk", &ev_2s);
        printf("  EXPECT qoe={0.500,1.000}; no stall or switch penalty\n");
    }

    test_check_near("smdp_bitrate_reward_1s", ev_1s.E_qoe, 0.5, 1e-6,
                    "one second at 1Mbps earns half a normalized unit");
    test_check_near("smdp_bitrate_reward_2s", ev_2s.E_qoe, 1.0, 1e-6,
                    "two seconds at 1Mbps earns one normalized unit");

    xqc_sw_cache_reset(&swc);
    test_fixture_cleanup(&f);
}

static void
test_future_video_bitrate_reward_is_deferred_until_switch(void)
{
    test_print_case("future_video_bitrate_reward_is_deferred_until_switch");
    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 2, 10.0);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.buffer_s[0] = 20.0;
    test_set_slot(&s, 0, 2, 0, 0, 1.0, 2.0,
                  2.0 * TEST_MBIT, 2.0 * TEST_MBIT);
    xqc_sw_prefix_cache_t swc = test_build_switch_cache(&f, &s, 2.0);
    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT};

    xqc_step_eval_t ev;
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc, B[0], B, &ev);
    test_print_eval("OUTPUT future-video eval", &ev);

    test_check_near(
        "future_bitrate_reward", ev.E_qoe, 0.0, 1e-6,
        "future-video bitrate reward is deferred until the SMDP switches");

    xqc_sw_cache_reset(&swc);
    test_fixture_cleanup(&f);
}

static void
test_mock_abr_uses_position_bandwidth_not_candidate(void)
{
    test_print_case("mock_abr_uses_position_bandwidth_not_candidate");
    smdp_test_fixture_t f;
    test_fixture_init(&f);

    atomic_store(&f.player.first_chunk_completed, 1);
    f.player.amphi_abr_pos_ratio_len = 1;
    f.player.amphi_abr_pos_ratio_valid[0] = 1;
    f.player.amphi_abr_pos_ratio_avg[0] = 0.9;

    xqc_smdp_state_t s = test_base_state(2, 0);
    s.buffer_s[0] = 0.0;
    test_set_slot(&s, 0, 0, 0, 0, 1.0, 2.0,
                  2.0 * TEST_MBIT, 2.0 * TEST_MBIT);
    test_set_slot(&s, 1, 1, 0, 0, 1.0, 2.0,
                  2.0 * TEST_MBIT, 2.0 * TEST_MBIT);

    double candidate_a[XQC_FIXED_K] = {
        0.1 * TEST_MBIT, 3.9 * TEST_MBIT, 0.0
    };
    double candidate_b[XQC_FIXED_K] = {
        3.9 * TEST_MBIT, 0.1 * TEST_MBIT, 0.0
    };
    double total_bps = 4.0 * TEST_MBIT;

    int rep_a = xqc_abr_amphi_select_rep_smdp(
        &f.player, &s, 0, 0, 0, candidate_a, total_bps);
    int rep_b = xqc_abr_amphi_select_rep_smdp(
        &f.player, &s, 0, 0, 0, candidate_b, total_bps);

    if (g_verbose) {
        printf("  OUTPUT mock ABR rep_a=%d rep_b=%d position_bw=3.600Mbps\n",
               rep_a, rep_b);
    }
    test_check_true(
        "mock_abr_position_bandwidth", rep_a == rep_b,
        "mock ABR representation is independent of candidate allocation");

    test_fixture_cleanup(&f);
}

static void
test_waste_uses_chunk_position(void)
{
    test_print_case("waste_uses_chunk_position");
    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 2, 10.0);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.buffer_s[0] = 20.0;
    xqc_sw_prefix_cache_t swc = test_build_switch_cache(&f, &s, 4.0);

    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT};
    xqc_step_eval_t ev0, ev1;

    test_set_slot(&s, 0, 2, 0, 0, 1.0, 2.0, 2.0 * TEST_MBIT, 2.0 * TEST_MBIT);
    test_print_state("INPUT state for chunk0", &s);
    test_print_action("INPUT action", B, 1);
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc, B[0], B, &ev0);
    test_print_eval("OUTPUT eval chunk0", &ev0);

    test_set_slot(&s, 0, 2, 1, 0, 1.0, 2.0, 2.0 * TEST_MBIT, 2.0 * TEST_MBIT);
    test_print_state("INPUT state for chunk1", &s);
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc, B[0], B, &ev1);
    test_print_eval("OUTPUT eval chunk1", &ev1);
    if (g_verbose) {
        printf("  EXPECT chunk0 downloads [0,2]s -> waste ~=0.200Mbit; "
               "chunk1 downloads [2,4]s -> waste ~=0.600Mbit\n");
    }

    test_check_near("waste_chunk_position", ev0.E_waste_bits,
                    0.2 * TEST_MBIT, 2e4,
                    "chunk0 [0,2] waste under uniform switch model");
    test_check_near("waste_chunk_position", ev1.E_waste_bits,
                    0.6 * TEST_MBIT, 2e4,
                    "chunk1 [2,4] waste under uniform switch model");
    test_check_true("waste_chunk_position",
                    ev1.E_waste_bits > ev0.E_waste_bits + 0.3 * TEST_MBIT,
                    "later chunk has larger expected waste");

    test_fixture_cleanup(&f);
}

static void
test_streaming_rebuffer_model(void)
{
    test_print_case("streaming_rebuffer_model");
    smdp_test_fixture_t f;
    test_fixture_init(&f);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.buffer_s[0] = 1.0;
    xqc_sw_prefix_cache_t swc = test_build_switch_cache(&f, &s, 5.0);

    test_set_slot(&s, 0, 0, 1, 1, 2.0, 2.0, 4.0 * TEST_MBIT, 4.0 * TEST_MBIT);
    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT};

    xqc_step_eval_t ev;
    test_print_state("INPUT state", &s);
    test_print_action("INPUT action", B, 1);
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc, B[0], B, &ev);
    test_print_eval("OUTPUT eval", &ev);
    if (g_verbose) {
        printf("  EXPECT t_finish=4s, media arrives at 0.5x realtime, "
               "initial_buffer=1s => rebuf=1s\n");
    }

    test_check_near("streaming_rebuffer", ev.t_finish, 4.0, 1e-6,
                    "2Mbps chunk over 1Mbps link finishes in 4s");
    test_check_near("streaming_rebuffer", ev.E_rebuf, 1.0, 1e-6,
                    "4s download, 1s buffer, 2s streaming media causes 1s rebuffer");

    test_fixture_cleanup(&f);
}

static void
test_switch_state_projection(void)
{
    const char *name = "switch_state_projection";
    test_print_case(name);

    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 0, 10.0);
    f.player.config.download_video_count = 2;

    xqc_smdp_state_t s = test_base_state(2, 0);
    test_set_slot(&s, 0, 0, 1, 0, 1.0, 2.0,
                  2.0 * TEST_MBIT, 2.0 * TEST_MBIT);
    test_set_slot(&s, 1, 1, 0, 0, 2.0, 2.0,
                  4.0 * TEST_MBIT, 4.0 * TEST_MBIT);
    s.layout_next_chunk[0] = 2;
    s.layout_next_chunk[1] = 1;
    s.a[1].first_frame_bits = 1.5 * TEST_MBIT;
    s.a[1].first_frame_duration_s = 0.5;
    s.a[1].frame_duration_s = 0.5;
    s.a[1].first_frame_ready_prob = 0.0;
    s.a[1].first_frame_pending_bits = 1.5 * TEST_MBIT;

    const xqc_smdp_state_t before = s;
    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT, 1.0 * TEST_MBIT};
    xqc_sw_prefix_cache_t swc = test_build_switch_cache(&f, &s, 2.0);
    xqc_step_eval_t ev;
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc,
                                    2.0 * TEST_MBIT, B, &ev);

    test_check_near(name, ev.t_finish, 2.0, 1e-9,
                    "earliest completion is two seconds");
    test_check_near(name, ev.Psw, 0.2, 1e-9,
                    "uniform switch probability before completion");
    test_check_near(name, ev.sw_E_u, 1.0, 1e-9,
                    "conditional switch-time mean");

    xqc_smdp_delta_t projected_delta;
    xqc_smdp_apply_switch_projected_delta(
        &f.player, &s, &swc, &ev, B, 2.0 * TEST_MBIT,
        &projected_delta);

    test_print_state("OUTPUT projected switch state", &s);
    test_check_true(name, s.curr_vidx == 1,
                    "switch advances the current video");
    test_check_true(name, s.a[1].valid && s.a[1].video_index == 1,
                    "future-video chunk survives the switch");
    test_check_near(name, s.a[1].remain_bits, 3.0 * TEST_MBIT, 1e-6,
                    "remaining bytes equal their conditional expectation");
    test_check_near(name, s.a[1].buffered_media_s, 0.5, 1e-9,
                    "visible media equals its conditional expectation");
    test_check_near(name, s.buffer_s[1], 0.5, 1e-9,
                    "future-video buffer receives expected visible media");
    test_check_near(name, s.a[1].first_frame_ready_prob, 0.25, 1e-9,
                    "first-frame threshold crossing probability is projected");
    test_check_near(name, s.a[1].first_frame_pending_bits,
                    0.75 * TEST_MBIT, 1e-6,
                    "pending first-frame work is conditioned on not ready");

    const int samples = 20000;
    double sum_remain = 0.0;
    double sum_visible = 0.0;
    double sum_ready = 0.0;
    double sum_pending_not_ready = 0.0;
    int not_ready_samples = 0;
    for (int i = 0; i < samples; ++i) {
        double u = 2.0 * ((double)i + 0.5) / (double)samples;
        double done = TEST_MBIT * u;
        sum_remain += 4.0 * TEST_MBIT - done;
        sum_visible += 2.0 * done / (4.0 * TEST_MBIT);
        if (done >= 1.5 * TEST_MBIT) {
            sum_ready += 1.0;
        } else {
            sum_pending_not_ready += 1.5 * TEST_MBIT - done;
            not_ready_samples++;
        }
    }
    test_check_near(name, s.a[1].remain_bits,
                    sum_remain / samples, 1e-3,
                    "projected bytes match numerical integration");
    test_check_near(name, s.a[1].buffered_media_s,
                    sum_visible / samples, 1e-9,
                    "projected media matches numerical integration");
    test_check_near(name, s.a[1].first_frame_ready_prob,
                    sum_ready / samples, 1e-9,
                    "projected readiness matches numerical integration");
    test_check_near(name, s.a[1].first_frame_pending_bits,
                    sum_pending_not_ready / not_ready_samples, 1e-3,
                    "projected pending work matches numerical integration");

    xqc_smdp_undo_delta(&s, &projected_delta);
    test_check_true(name, memcmp(&s, &before, sizeof(s)) == 0,
                    "undo restores every projected state field");

    xqc_smdp_state_t mean_state = before;
    xqc_smdp_delta_t mean_delta;
    xqc_smdp_apply_switch_delta(&f.player, &mean_state, ev.u_bar, B,
                                2.0 * TEST_MBIT, &mean_delta);
    test_check_near(name, mean_state.a[1].first_frame_ready_prob, 0.0, 1e-9,
                    "mean-time substitution misses threshold crossings");

    xqc_sw_cache_reset(&swc);
    test_fixture_cleanup(&f);
}

static void
test_projected_ttff_uses_readiness_moments(void)
{
    const char *name = "projected_ttff_uses_readiness_moments";
    test_print_case(name);

    smdp_test_fixture_t f;
    test_fixture_init(&f);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.buffer_s[0] = 0.5;
    test_set_slot(&s, 0, 0, 0, 0, 2.0, 2.0,
                  4.0 * TEST_MBIT, 3.0 * TEST_MBIT);
    s.a[0].buffered_media_s = 0.5;
    s.a[0].first_frame_bits = 1.5 * TEST_MBIT;
    s.a[0].first_frame_duration_s = 0.5;
    s.a[0].frame_duration_s = 0.5;
    s.a[0].first_frame_ready_prob = 0.25;
    s.a[0].first_frame_pending_bits = 0.75 * TEST_MBIT;

    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT};
    xqc_sw_prefix_cache_t swc = test_build_switch_cache(&f, &s, 3.0);
    xqc_step_eval_t ev;
    xqc_eval_one_step_strict_cached(&f.player, &s, &swc, B[0], B, &ev);
    test_print_eval("OUTPUT projected-startup eval", &ev);

    test_check_near(name, ev.E_ttff, 0.5625, 1e-9,
                    "TTFF weights 0.75s pending time by 0.75 not-ready probability");

    xqc_sw_cache_reset(&swc);
    test_fixture_cleanup(&f);
}

static void
test_admission_switch_penalty_uses_zero_based_probability(void)
{
    test_print_case("admission_switch_penalty_uses_zero_based_probability");
    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 3, 10.0);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.last_rep_index[3] = 0;
    test_set_slot(&s, 0, 3, 1, 2, 3.0, 2.0, 6.0 * TEST_MBIT, 6.0 * TEST_MBIT);

    xqc_inflight_t before[XQC_FIXED_K];
    memset(before, 0, sizeof(before));

    double loss = xqc_qoe_admission_switch_loss_from_before(&f.player, &s, before);
    double expected = -0.8 * (3.0 - 1.0) * XQC_QOE_SWITCH_PEN;
    if (g_verbose) {
        test_print_state("INPUT state after admission", &s);
        printf("  INPUT before slot invalid, new chunk=(v=3,c=1,rep=2), "
               "last_rep=0, uniform_switch=[0,10]\n");
        printf("  OUTPUT switch_loss=%.6f\n", loss);
        printf("  EXPECT -p_seen(2s)*abs(3Mbps-1Mbps)*smooth = %.6f\n",
               expected);
    }
    test_check_near("admission_switch_penalty", loss, expected, 1e-6,
                    "chunk1 switch penalty is weighted by survival at 2s");

    test_fixture_cleanup(&f);
}

static void
test_finish_delta_and_undo(void)
{
    test_print_case("finish_delta_and_undo");
    smdp_test_fixture_t f;
    test_fixture_init(&f);

    xqc_smdp_state_t s = test_base_state(1, 0);
    s.buffer_s[0] = 1.0;
    s.played_ts[0] = 1.0;
    s.layout_next_chunk[0] = 2;
    test_set_slot(&s, 0, 0, 1, 1, 1.0, 2.0, 2.0 * TEST_MBIT, 2.0 * TEST_MBIT);

    xqc_smdp_state_t before = s;
    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT};
    xqc_smdp_delta_t d;
    test_print_state("INPUT state before finish", &s);
    test_print_action("INPUT action", B, 1);
    xqc_smdp_apply_finish_delta(&f.player, &s, 2.0, B, 0, B[0], &d);
    test_print_state("OUTPUT state after finish", &s);
    if (g_verbose) {
        printf("  EXPECT played_ts advances by 1s available buffer; "
               "2s media completes, final buffer remains 1s; undo restores input\n");
    }

    test_check_near("finish_delta", s.played_ts[0], 2.0, 1e-6,
                    "finish advances playable timestamp by available buffer");
    test_check_near("finish_delta", s.buffer_s[0], 1.0, 1e-6,
                    "streaming arrival keeps 1s buffer after finish");
    test_check_true("finish_delta", s.last_rep_index[0] == 1,
                    "finish updates last representation");

    xqc_smdp_undo_delta(&s, &d);
    test_print_state("OUTPUT state after undo", &s);
    test_check_near("finish_undo", s.buffer_s[0], before.buffer_s[0], 1e-9,
                    "undo restores buffer");
    test_check_near("finish_undo", s.played_ts[0], before.played_ts[0], 1e-9,
                    "undo restores played timestamp");
    test_check_true("finish_undo", s.a[0].valid == before.a[0].valid,
                    "undo restores slot validity");

    test_fixture_cleanup(&f);
}

static void
test_finish_refills_every_inactive_slot(void)
{
    const char *name = "finish_refills_every_inactive_slot";
    test_print_case(name);

    smdp_test_fixture_t f;
    test_fixture_init(&f);

    xqc_smdp_state_t s = test_base_state(3, 0);
    s.layout_next_chunk[0] = 1;
    test_set_slot(&s, 0, 0, 0, 0, 1.0, 2.0,
                  1.0 * TEST_MBIT, 1.0 * TEST_MBIT);
    xqc_smdp_state_t before = s;

    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT, 0.0, 0.0};
    xqc_smdp_delta_t d;
    xqc_smdp_apply_finish_delta(
        &f.player, &s, 1.0, B, 0, B[0], &d);

    test_print_state("OUTPUT state after refill", &s);
    test_check_true(name, s.a[0].valid && s.a[0].video_index == 0,
                    "finished position refills the current video");
    test_check_true(name, s.a[1].valid && s.a[1].video_index == 1,
                    "first inactive position is checked and refilled");
    test_check_true(name, s.a[2].valid && s.a[2].video_index == 2,
                    "second inactive position is checked and refilled");

    xqc_smdp_undo_delta(&s, &d);
    test_check_true(name, memcmp(&s, &before, sizeof(s)) == 0,
                    "refill transition remains fully reversible");

    test_fixture_cleanup(&f);
}

static void
test_per_video_idle_rechecks_on_send_opportunity(void)
{
    const char *name = "per_video_idle_rechecks_on_send_opportunity";
    test_print_case(name);

    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 0, 10.0);
    test_fixture_set_uniform(&f, 1, 10.0);
    f.player.config.download_video_count = 3;
    f.player.config.amphi_min_play_prob = 0.9;

    xqc_smdp_state_t s = test_base_state(3, 0);
    s.layout_next_chunk[0] = 1;
    s.layout_next_chunk[1] = 1;
    s.layout_next_chunk[2] = 1;
    test_set_slot(&s, 0, 2, 0, 0, 1.0, 2.0,
                  1.5 * TEST_MBIT, 1.5 * TEST_MBIT);

    double B[XQC_FIXED_K] = {1.0 * TEST_MBIT, 0.0, 0.0};
    xqc_smdp_delta_t fill_delta;
    xqc_delta_init(&fill_delta);
    xqc_smdp_fill_idle_slots_delta(
        &f.player, &s, B, B[0], &fill_delta);

#if XQC_SMDP_ENABLE_IDLE_PERIOD
    test_check_true(name, s.a[0].valid && s.a[0].video_index == 2,
                    "another active video keeps transmitting");
    test_check_true(name, !s.a[1].valid && !s.a[2].valid,
                    "videos below the play-probability threshold stay idle");

    xqc_smdp_state_t before_finish = s;
    xqc_smdp_delta_t finish_delta;
    xqc_smdp_apply_finish_delta(
        &f.player, &s, 1.5, B, 0, B[0], &finish_delta);

    int has_v0 = 0;
    int has_v1 = 0;
    int has_v2 = 0;
    for (int i = 0; i < s.k; ++i) {
        if (!s.a[i].valid) continue;
        has_v0 |= s.a[i].video_index == 0;
        has_v1 |= s.a[i].video_index == 1;
        has_v2 |= s.a[i].video_index == 2;
    }

    test_print_state("OUTPUT state after next send opportunity", &s);
    test_check_true(name, has_v0,
                    "current video is rechecked and admitted at the next opportunity");
    test_check_true(name, !has_v1,
                    "an ineligible future video remains independently idle");
    test_check_true(name, has_v2,
                    "the other video can refill and continue transmitting");

    xqc_smdp_undo_delta(&s, &finish_delta);
    test_check_true(name, memcmp(&s, &before_finish, sizeof(s)) == 0,
                    "per-video idle transition remains reversible");
#else
    test_check_true(name, s.a[1].valid && s.a[2].valid,
                    "disabled idle handling refills every available video");
#endif

    test_fixture_cleanup(&f);
}

static void
test_horizon_one_prefers_current_under_low_buffer(void)
{
    test_print_case("horizon_one_prefers_current_under_low_buffer");
    smdp_test_fixture_t f;
    test_fixture_init(&f);
    test_fixture_set_uniform(&f, 4, 10.0);

    xqc_smdp_state_t s = test_base_state(2, 0);
    s.buffer_s[0] = 0.2;
    test_set_slot(&s, 0, 0, 1, 1, 2.0, 2.0, 4.0 * TEST_MBIT, 4.0 * TEST_MBIT);
    test_set_slot(&s, 1, 4, 1, 1, 2.0, 2.0, 4.0 * TEST_MBIT, 4.0 * TEST_MBIT);

    double outB[XQC_FIXED_K] = {0.0};
    xqc_bb_ctx_t bb = {0};
    test_print_state("INPUT state", &s);
    xqc_value_t v = xqc_smdp_opt_value_bb(&f.player, &s, 2.0 * TEST_MBIT,
                                          1, 0.0, outB, &bb);
    test_print_action("OUTPUT best_action", outB, 2);
    if (g_verbose) {
        printf("  OUTPUT value: Q=%.6f D=%.6fMbit W=%.6fMbit T=%.6fs "
               "U=%.6f score=%.6f objective=%.6f bb=%.6f\n",
               v.Q, v.D / TEST_MBIT, v.W / TEST_MBIT, v.T, v.U,
               v.score, v.objective, bb.best_score);
        printf("  EXPECT current slot bandwidth > future slot bandwidth "
               "because current buffer is 0.2s\n");
    }

    test_check_true("horizon_one_opt", isfinite(v.score),
                    "optimizer returns finite score");
    test_check_true("horizon_one_opt", outB[0] > outB[1],
                    "low-buffer current video receives more bandwidth than future video");
    test_check_near("horizon_one_opt", outB[0] + outB[1],
                    2.0 * TEST_MBIT, 1e-3,
                    "chosen action uses total bandwidth");

    test_fixture_cleanup(&f);
}

static void
test_mpc_buffer_commit_boundaries(void)
{
    const char *name = "mpc_buffer_commit_boundaries";
    test_print_case(name);

    double committed = 0.0;
    double next = xqc_abr_mpc_next_buffer_checkpoint_s(
        0.0, 1.0, &committed);
    test_check_near(name, next, 1.0, 1e-9,
                    "a 1s chunk commits at its end");
    test_check_near(name, committed, 1.0, 1e-9,
                    "the 1s tail is committed");

    next = xqc_abr_mpc_next_buffer_checkpoint_s(
        0.0, 3.0, &committed);
    test_check_near(name, next, 2.0, 1e-9,
                    "the first 3s-chunk commit is at 2s");
    test_check_near(name, committed, 2.0, 1e-9,
                    "that checkpoint commits 2s");

    next = xqc_abr_mpc_next_buffer_checkpoint_s(
        next, 3.0, &committed);
    test_check_near(name, next, 3.0, 1e-9,
                    "the second 3s-chunk checkpoint is its end");
    test_check_near(name, committed, 1.0, 1e-9,
                    "the 1s chunk tail is committed separately");

    next = xqc_abr_mpc_next_buffer_checkpoint_s(
        0.5, 2.0, &committed);
    test_check_near(name, next, 2.0, 1e-9,
                    "the 2s compatibility commit stays at chunk completion");
    test_check_near(name, committed, 1.5, 1e-9,
                    "the 2s compatibility path only adds unseen media");
}

static void
test_mpc_fixed_horizon(void)
{
    const char *name = "mpc_fixed_horizon";
    test_print_case(name);

    test_check_true(name,
        xqc_abr_mpc_horizon_for_duration(2.0, HORIZON) == HORIZON,
        "2s chunks use the fixed horizon");
    test_check_true(name,
        xqc_abr_mpc_horizon_for_duration(3.0, HORIZON) == HORIZON,
        "3s chunks use the fixed horizon");
    test_check_true(name,
        xqc_abr_mpc_horizon_for_duration(6.0, HORIZON) == HORIZON,
        "6s chunks use the fixed horizon");
    test_check_near(name,
        xqc_abr_mpc_qoe_media_duration_s(9.0, 3.0),
        3.0, 1e-9,
        "the complete pending chunk is scored");
    test_check_near(name,
        xqc_abr_mpc_qoe_media_duration_s(10.0, 3.0),
        3.0, 1e-9,
        "elapsed media does not truncate the fixed horizon");

    xqc_request_state_t requests[7];
    memset(requests, 0, sizeof(requests));
    requests[0].is_inflight = 1;
    requests[1].is_inflight = 1;
    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        requests[i].duration = 2.0;
    }

    xqc_request_queue_t q;
    memset(&q, 0, sizeof(q));
    q.data = requests;
    q.capacity = sizeof(requests) / sizeof(requests[0]);
    q.size = q.capacity;
    test_check_true(name,
        xqc_abr_mpc_queue_sim_len(&q, 2.0, HORIZON) == 7,
        "inflight prefix remains ahead of five pending decisions");
    test_check_true(name,
        xqc_abr_mpc_queue_sim_len(&q, 3.0, HORIZON) == 7,
        "chunk duration does not shorten the fixed pending horizon");
}

static void
test_print_usage(const char *prog)
{
    printf("usage: %s [--verbose|-v]\n", prog ? prog : "smdp_unit_test");
    printf("       %s --log <xplayer.log> --version <n>\n",
           prog ? prog : "smdp_unit_test");
    printf("  default      run assertions and print only the final result\n");
    printf("  --verbose    print each built-in test case input/output\n");
    printf("  --log        replay one SMDP_IO snapshot from an xplayer log\n");
    printf("  --version    CLIENT QoE Allocation version to replay\n");
}

int
main(int argc, char **argv)
{
    const char *log_path = NULL;
    uint64_t replay_version = 0;
    int have_replay_version = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            g_verbose = 1;
        } else if (strcmp(argv[i], "--log") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--log requires a file path\n");
                test_print_usage(argv[0]);
                return 2;
            }
            log_path = argv[++i];
        } else if (strcmp(argv[i], "--version") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--version requires an integer\n");
                test_print_usage(argv[0]);
                return 2;
            }
            char *end = NULL;
            replay_version = (uint64_t)strtoull(argv[++i], &end, 10);
            if (!end || *end != '\0') {
                fprintf(stderr, "bad --version value: %s\n", argv[i]);
                return 2;
            }
            have_replay_version = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            test_print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[i]);
            test_print_usage(argv[0]);
            return 2;
        }
    }

    if (log_path || have_replay_version) {
        if (!log_path || !have_replay_version) {
            fprintf(stderr, "--log and --version must be used together\n");
            test_print_usage(argv[0]);
            return 2;
        }
        return test_run_log_replay(log_path, replay_version);
    }

    if (g_verbose) {
        printf("SMDP unit tests verbose=%s\n", test_onoff(g_verbose));
    }

    test_candidate_generation();
    test_zero_based_chunk_probability();
    test_bitrate_reward_matches_reported_qoe();
    test_per_video_rebuffer_penalty_uses_local_ladder();
    test_max_error_sample_filter_switch();
    test_smdp_bitrate_reward_uses_media_duration();
    test_future_video_bitrate_reward_is_deferred_until_switch();
    test_mock_abr_uses_position_bandwidth_not_candidate();
    test_waste_uses_chunk_position();
    test_streaming_rebuffer_model();
    test_switch_state_projection();
    test_projected_ttff_uses_readiness_moments();
    test_admission_switch_penalty_uses_zero_based_probability();
    test_finish_delta_and_undo();
    test_finish_refills_every_inactive_slot();
    test_per_video_idle_rechecks_on_send_opportunity();
    test_horizon_one_prefers_current_under_low_buffer();
    test_mpc_buffer_commit_boundaries();
    test_mpc_fixed_horizon();

    if (g_failures != 0) {
        fprintf(stderr, "SMDP unit tests failed: %d\n", g_failures);
        return 1;
    }

    printf("SMDP unit tests passed\n");
    return 0;
}
