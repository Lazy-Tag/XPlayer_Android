#include "xqc_video_gamora.h"

#include "xqc_gamora_policy.h"
#include "xplayer_ctx.h"
#include "xplayer_init.h"
#include "xplayer_log.h"
#include "xplayer_request.h"
#include "xplayer_util.h"
#include "xqc_abr_common.h"
#include "xqc_abr_dashlet_mpc.h"
#include "xqc_abr_util.h"
#include "xqc_mpd.h"
#include "xqc_preload.h"
#include "xqc_request_queue.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define XQC_GAMORA_SOCKET_ENV      "XQC_GAMORA_SOCKET"
#define XQC_GAMORA_DEFAULT_SOCKET  "/tmp/xqc_gamora.sock"
#define XQC_GAMORA_RPC_TIMEOUT_MS  200
#define XQC_GAMORA_JSON_MAX        16384

typedef struct xqc_gamora_candidate_s {
    int    video_index;
    int    chunk_index;
    int    priority;
    double play_prob;
    double buffered_time;
    double expected_start_s;
    int    last_rep_index;
} xqc_gamora_candidate_t;

typedef struct xqc_gamora_action_log_s {
    int  raw_candidate;
    int  raw_rep;
    int  adjusted;
    char reason[64];
} xqc_gamora_action_log_t;

static void
xqc_gamora_policy_ready_owner_task(void *opaque)
{
    xqc_player_ctx_t *player = (xqc_player_ctx_t *)opaque;
    if (!player
        || atomic_load_explicit(&player->stop_requested,
                                memory_order_acquire)) {
        return;
    }
    (void)xqc_player_send_pending_chunks(player);
}

static void
xqc_gamora_policy_ready(void *opaque)
{
    xqc_player_ctx_t *player = (xqc_player_ctx_t *)opaque;
    if (!player || !player->downloader
        || atomic_load_explicit(&player->stop_requested,
                                memory_order_acquire)) {
        return;
    }
    if (xqc_downloader_post(player->downloader,
                            xqc_gamora_policy_ready_owner_task, player) < 0) {
        LOGW("Gamora", "native policy result wakeup enqueue failed");
    }
}

int
xqc_gamora_native_worker_start(xqc_player_ctx_t *player)
{
    if (!player || !player->gamora_policy) return -1;
    if (player->gamora_policy_executor) return 0;

    char error[192];
    player->gamora_policy_executor = xqc_gamora_policy_executor_create(
        player->gamora_policy, xqc_gamora_policy_ready, player,
        error, sizeof(error));
    if (!player->gamora_policy_executor) {
        LOGE("Gamora", "native policy worker creation failed: %s", error);
        return -1;
    }
    LOGI("Gamora", "native policy worker started mode=async-batched");
    return 0;
}

void
xqc_gamora_native_worker_stop(xqc_player_ctx_t *player)
{
    if (!player || !player->gamora_policy_executor) return;
    xqc_gamora_policy_executor_destroy(player->gamora_policy_executor);
    player->gamora_policy_executor = NULL;
    LOGI("Gamora", "native policy worker stopped");
}

static void
xqc_gamora_queue_clear(xqc_request_queue_t *q)
{
    if (!q) return;
    q->head = 0;
    q->tail = 0;
    q->size = 0;
}

static double
xqc_gamora_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > 1e-9) || !isfinite(dur)) dur = XPLAYER_DURATION;
    if (!(dur > 1e-9) || !isfinite(dur)) dur = 1.0;
    return dur;
}

static double
xqc_gamora_video_duration_s(const xqc_video_ctx_t *video, double chunk_dur)
{
    if (!video || video->chunk_count <= 0) return 0.0;
    return (double)video->chunk_count * chunk_dur;
}

static double
xqc_gamora_expected_leave_delay(const xqc_video_ctx_t *video,
                                double start_ts,
                                double chunk_dur)
{
    if (!video) return 0.0;

    double video_dur = xqc_gamora_video_duration_s(video, chunk_dur);
    if (!(video_dur > 0.0)) return 0.0;
    if (start_ts < 0.0) start_ts = 0.0;
    if (start_ts >= video_dur) return 0.0;

    const xqc_switch_model_t *model =
        video->smdp_switch_model ? video->smdp_switch_model
                                 : video->switch_model;
    if (model && model->total_len_s > start_ts) {
        return xqc_switch_model_expect_interval(model, start_ts,
                                                model->total_len_s);
    }

    return video_dur - start_ts;
}

static double
xqc_gamora_expected_video_start_s(xqc_player_ctx_t *player, int target_video)
{
    if (!player) return 0.0;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;
    if (target_video <= curr) return 0.0;
    if (target_video >= VIDEO_SIZE) target_video = VIDEO_SIZE - 1;

    double dur = xqc_gamora_chunk_duration_s(player);
    double delay = 0.0;
    for (int v = curr; v < target_video; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        double start_ts = (v == curr) ? video->wall_ts : 0.0;
        delay += xqc_gamora_expected_leave_delay(video, start_ts, dur);
    }

    if (!isfinite(delay) || delay < 0.0) delay = 0.0;
    return delay;
}

static double
xqc_gamora_expected_chunk_start_s(xqc_player_ctx_t *player,
                                  int video_index,
                                  int chunk_index)
{
    if (!player || chunk_index < 0) return 0.0;

    double dur = xqc_gamora_chunk_duration_s(player);
    double chunk_start = (double)chunk_index * dur;
    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (video_index <= curr) {
        xqc_video_ctx_t *video =
            (curr >= 0 && curr < VIDEO_SIZE) ? player->videos[curr] : NULL;
        double played = video ? video->played_ts : 0.0;
        if (!isfinite(played) || played < 0.0) played = 0.0;
        double d = chunk_start - played;
        return d > 0.0 ? d : 0.0;
    }

    return xqc_gamora_expected_video_start_s(player, video_index)
           + chunk_start;
}

static double
xqc_gamora_play_prob(const xqc_player_ctx_t *player, int vid, int chunk)
{
    if (!player || vid < 0 || vid >= VIDEO_SIZE || chunk < 0) return 1.0;

    xqc_video_ctx_t *video = player->videos[vid];
    if (!video) return 1.0;

    const xqc_switch_model_t *model =
        video->smdp_switch_model ? video->smdp_switch_model
                                 : video->switch_model;
    if (!model) return 1.0;

    double chunk_dur = xqc_gamora_chunk_duration_s(player);
    double chunk_start = (double)chunk * chunk_dur;
    if (chunk_start < 0.0) chunk_start = 0.0;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    double p = 1.0;
    if (vid == curr) {
        double ts = video->wall_ts;
        if (!isfinite(ts) || ts < 0.0) ts = 0.0;
        p = chunk_start <= ts + 1e-12
            ? 1.0
            : xqc_switch_model_cond_survival(model, chunk_start, ts);
    } else {
        p = xqc_switch_model_cond_survival(model, chunk_start, 0.0);
    }

    if (!isfinite(p) || p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    return p;
}

static int
xqc_gamora_collect_candidates(xqc_player_ctx_t *player,
                              xqc_gamora_candidate_t *cands,
                              int max_cands)
{
    if (!player || !cands || max_cands <= 0) return 0;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;
    int limit = xqc_player_download_video_count(player);
    if (limit > VIDEO_SIZE) limit = VIDEO_SIZE;

    int n = 0;
    for (int vid = curr; vid < limit && n < max_cands; ++vid) {
        xqc_video_ctx_t *video = player->videos[vid];
        if (!video) continue;

        xqc_video_state_t state =
            atomic_load_explicit(&video->state, memory_order_acquire);
        if (state != XQC_VIDEO_PAUSING) continue;

        int chunk = xqc_video_next_pending_chunk_index(video);
        if (chunk < 0 || chunk >= video->chunk_count) continue;

        cands[n].video_index = vid;
        cands[n].chunk_index = chunk;
        cands[n].priority = vid - curr;
        if (cands[n].priority < 0) cands[n].priority = 0;
        cands[n].play_prob = xqc_gamora_play_prob(player, vid, chunk);
        cands[n].buffered_time = video->buffered_time;
        cands[n].expected_start_s =
            xqc_gamora_expected_chunk_start_s(player, vid, chunk);
        cands[n].last_rep_index = video->last_rep_index;
        n++;
    }

    return n;
}

static int
xqc_gamora_rates_count(xqc_player_ctx_t *player)
{
    if (player && player->abr && player->abr->bitrate_nums > 0) {
        int n = player->abr->bitrate_nums;
        return n > MAX_BITRATES ? MAX_BITRATES : n;
    }

    xqc_mpd_adaptation_set_t *aset =
        player ? xqc_mpd_video_adaptation_set(player->mpd) : NULL;
    if (!aset || aset->representation_count <= 0) return 0;
    return aset->representation_count > MAX_BITRATES
        ? MAX_BITRATES : aset->representation_count;
}

static double
xqc_gamora_rate_kbps(xqc_player_ctx_t *player, int rep)
{
    if (!player || rep < 0) return 0.0;
    if (player->abr && rep < player->abr->bitrate_nums) {
        return player->abr->bitrates[rep];
    }

    xqc_mpd_adaptation_set_t *aset = xqc_mpd_video_adaptation_set(player->mpd);
    if (!aset || rep >= aset->representation_count) return 0.0;
    return (double)aset->representations[rep].bandwidth / 1000.0;
}

static double
xqc_gamora_bandwidth_mbps(xqc_player_ctx_t *player)
{
    if (!player || !player->abr) return MIN_BW_Mbps;
    return xqc_abr_bw_estimate(
        &player->abr->bw_estimator, MIN_BW_Mbps, 0, NULL, NULL);
}

static double
xqc_gamora_latency_s(xqc_player_ctx_t *player)
{
    if (!player) return 0.0;
    uint64_t rtt_usec = atomic_load_explicit(
        &player->avg_response_header_rtt_usec, memory_order_acquire);
    double latency_s = (double)rtt_usec / 1000000.0;
    return (isfinite(latency_s) && latency_s > 0.0) ? latency_s : 0.0;
}

static double
xqc_gamora_candidate_rep_chunk_mbit(xqc_player_ctx_t *player,
                                    const xqc_gamora_candidate_t *cand,
                                    double dur,
                                    int rep_index)
{
    if (!player || !cand || !(dur > 0.0) || !isfinite(dur)) return 0.0;

    int rates_count = xqc_gamora_rates_count(player);
    if (rates_count <= 0 || rep_index < 0 || rep_index >= rates_count) {
        return 0.0;
    }

    xqc_mpd_ctx_t *mpd =
        xqc_player_mpd_for_video(player, cand->video_index);
    const xqc_mpd_adaptation_set_t *aset =
        xqc_mpd_video_adaptation_set_const(mpd);
    int local_rep = xqc_abr_action_to_video_rep(
        player, cand->video_index, rep_index);
    if (aset && local_rep < aset->representation_count) {
        const xqc_mpd_representation_t *rep =
            &aset->representations[local_rep];
        int chunk = cand->chunk_index;
        if (rep->ranges.chunks && chunk >= 0
            && (size_t)chunk < rep->ranges.count)
        {
            size_t start = 0;
            size_t end = 0;
            if (sscanf(rep->ranges.chunks[chunk], "bytes=%zu-%zu",
                       &start, &end) == 2
                && end >= start)
            {
                return (double)(end - start + 1) * 8.0 / 1000000.0;
            }
        }
    }

    return xqc_abr_video_action_bitrate_kbps(
        player, cand->video_index, rep_index) * dur / 1000.0;
}

static double
xqc_gamora_candidate_chunk_mbit(xqc_player_ctx_t *player,
                                const xqc_gamora_candidate_t *cand,
                                double dur)
{
    int rates_count = xqc_gamora_rates_count(player);
    if (rates_count <= 0) return 0.0;

    double sum_mbit = 0.0;
    int count = 0;
    for (int rep = 0; rep < rates_count; ++rep) {
        double mbit = xqc_gamora_candidate_rep_chunk_mbit(
            player, cand, dur, rep);
        if (mbit > 0.0 && isfinite(mbit)) {
            sum_mbit += mbit;
            count++;
        }
    }
    if (count <= 0) return 0.0;
    return sum_mbit / (double)count;
}

static double
xqc_gamora_total_buffer_s(xqc_player_ctx_t *player,
                          const xqc_gamora_candidate_t *cands,
                          int cand_cnt)
{
    if (!player || !cands || cand_cnt <= 0) return 0.0;

    double total = 0.0;
    int last_video = -1;
    for (int i = 0; i < cand_cnt; ++i) {
        int vid = cands[i].video_index;
        if (vid == last_video) continue;
        last_video = vid;
        if (vid < 0 || vid >= VIDEO_SIZE || !player->videos[vid]) continue;
        double b = player->videos[vid]->buffered_time;
        if (isfinite(b) && b > 0.0) total += b;
    }
    return total;
}

static int
xqc_gamora_append(char *buf, size_t cap, size_t *off, const char *fmt, ...)
{
    if (!buf || !off || *off >= cap) return -1;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t)n >= cap - *off) {
        return -1;
    }

    *off += (size_t)n;
    return 0;
}

static int
xqc_gamora_build_request_json(xqc_player_ctx_t *player,
                              const xqc_gamora_candidate_t *cands,
                              int cand_cnt,
                              char *buf,
                              size_t cap)
{
    if (!player || !cands || !buf || cap == 0) return -1;

    size_t off = 0;
    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    int rates_count = xqc_gamora_rates_count(player);
    double bw_mbps = xqc_gamora_bandwidth_mbps(player);
    double dur = xqc_gamora_chunk_duration_s(player);
    double latency_s = xqc_gamora_latency_s(player);
    double packet_loss = 0.0;
    double curr_buffer = 0.0;
    if (curr >= 0 && curr < VIDEO_SIZE && player->videos[curr]) {
        curr_buffer = player->videos[curr]->buffered_time;
        if (!isfinite(curr_buffer) || curr_buffer < 0.0) curr_buffer = 0.0;
    }
    double total_buffer = xqc_gamora_total_buffer_s(player, cands, cand_cnt);
    double buffer_max = dur * (double)(cand_cnt > 0 ? cand_cnt : 1);
    double min_play_prob = player->config.amphi_min_play_prob;
    if (!isfinite(min_play_prob) || min_play_prob < 0.0) min_play_prob = 0.0;
    if (min_play_prob > 1.0) min_play_prob = 1.0;

    if (xqc_gamora_append(buf, cap, &off,
                          "{\"version\":1,\"curr\":%d,\"duration\":%.6f,"
                          "\"bandwidth_mbps\":%.6f,"
                          "\"latency_s\":%.6f,\"packet_loss\":%.6f,"
                          "\"curr_buffer\":%.6f,\"total_buffer\":%.6f,"
                          "\"buffer_max\":%.6f,\"min_play_prob\":%.6f,"
                          "\"queue_size\":%d,"
                          "\"candidates\":[",
                          curr, dur, bw_mbps, latency_s, packet_loss,
                          curr_buffer, total_buffer, buffer_max,
                          min_play_prob, cand_cnt) < 0) {
        return -1;
    }

    for (int i = 0; i < cand_cnt; ++i) {
        const char *sep = i == 0 ? "" : ",";
        double chunk_mbit =
            xqc_gamora_candidate_chunk_mbit(player, &cands[i], dur);
        double download_time =
            chunk_mbit / fmax(bw_mbps, MIN_BW_Mbps);
        if (xqc_gamora_append(
                buf, cap, &off,
                "%s{\"idx\":%d,\"video\":%d,\"chunk\":%d,"
                "\"priority\":%d,\"play_prob\":%.6f,"
                "\"buffer\":%.6f,\"expected_start\":%.6f,"
                "\"last_rep\":%d,\"aoi\":%.6f,"
                "\"chunk_size_mbit\":%.6f,\"download_time\":%.6f,"
                "\"rep_chunk_mbits\":[",
                sep, i, cands[i].video_index, cands[i].chunk_index,
                cands[i].priority, cands[i].play_prob,
                cands[i].buffered_time, cands[i].expected_start_s,
                cands[i].last_rep_index, (double)cands[i].priority,
                chunk_mbit, download_time) < 0) {
            return -1;
        }
        for (int rep = 0; rep < rates_count; ++rep) {
            const char *rep_sep = rep == 0 ? "" : ",";
            double rep_mbit = xqc_gamora_candidate_rep_chunk_mbit(
                player, &cands[i], dur, rep);
            if (xqc_gamora_append(buf, cap, &off, "%s%.6f",
                                  rep_sep, rep_mbit) < 0) {
                return -1;
            }
        }
        if (xqc_gamora_append(buf, cap, &off, "]}") < 0) {
            return -1;
        }
    }

    if (xqc_gamora_append(buf, cap, &off, "],\"rates_kbps\":[") < 0) {
        return -1;
    }
    for (int i = 0; i < rates_count; ++i) {
        const char *sep = i == 0 ? "" : ",";
        if (xqc_gamora_append(buf, cap, &off, "%s%.3f", sep,
                              xqc_gamora_rate_kbps(player, i)) < 0) {
            return -1;
        }
    }

    if (xqc_gamora_append(buf, cap, &off, "]}\n") < 0) {
        return -1;
    }
    return 0;
}

static int
xqc_gamora_json_int(const char *json, const char *key, int *out)
{
    if (!json || !key || !out) return -1;

    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (!p) return -1;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return -1;
    p++;

    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) return -1;
    *out = (int)v;
    return 0;
}

static int
xqc_gamora_json_string(const char *json, const char *key,
                       char *out, size_t cap)
{
    if (!json || !key || !out || cap == 0) return -1;

    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (!p) return -1;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return -1;
    p++;

    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return -1;
    p++;

    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n > 0 ? 0 : -1;
}

static int
xqc_gamora_call_policy(const char *socket_path,
                       const char *request_json,
                       char *response,
                       size_t response_cap)
{
    if (!socket_path || !request_json || !response || response_cap == 0) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = XQC_GAMORA_RPC_TIMEOUT_MS * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);

    int ret = -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        goto out;
    }

    size_t len = strlen(request_json);
    ssize_t n = send(fd, request_json, len, 0);
    if (n < 0 || (size_t)n != len) {
        goto out;
    }

    ssize_t got = recv(fd, response, response_cap - 1, 0);
    if (got <= 0) {
        goto out;
    }
    response[got] = '\0';
    ret = 0;

out:
    close(fd);
    return ret;
}

static int
xqc_gamora_find_candidate(const xqc_gamora_candidate_t *cands,
                          int cand_cnt,
                          int video,
                          int chunk)
{
    if (!cands || cand_cnt <= 0) return -1;
    for (int i = 0; i < cand_cnt; ++i) {
        if (cands[i].video_index == video && cands[i].chunk_index == chunk) {
            return i;
        }
    }
    return -1;
}

static int
xqc_gamora_parse_action(const char *json,
                        const xqc_gamora_candidate_t *cands,
                        int cand_cnt,
                        int rates_count,
                        int *cand_idx,
                        int *rep_idx,
                        xqc_gamora_action_log_t *log_info)
{
    if (!json || !cands || !cand_idx || !rep_idx || cand_cnt <= 0) {
        return -1;
    }

    if (log_info) {
        log_info->raw_candidate = -1;
        log_info->raw_rep = -1;
        log_info->adjusted = 0;
        snprintf(log_info->reason, sizeof(log_info->reason), "%s", "policy");
        (void)xqc_gamora_json_int(json, "raw_candidate",
                                  &log_info->raw_candidate);
        (void)xqc_gamora_json_int(json, "raw_rep", &log_info->raw_rep);
        (void)xqc_gamora_json_int(json, "adjusted", &log_info->adjusted);
        (void)xqc_gamora_json_string(json, "reason", log_info->reason,
                                     sizeof(log_info->reason));
    }

    int candidate = -1;
    if (xqc_gamora_json_int(json, "candidate", &candidate) == 0
        && candidate >= 0 && candidate < cand_cnt)
    {
        *cand_idx = candidate;
    } else {
        int video = -1, chunk = -1;
        if (xqc_gamora_json_int(json, "video", &video) < 0
            || xqc_gamora_json_int(json, "chunk", &chunk) < 0)
        {
            return -1;
        }
        *cand_idx = xqc_gamora_find_candidate(cands, cand_cnt, video, chunk);
        if (*cand_idx < 0) return -1;
    }

    int rep = 0;
    if (xqc_gamora_json_int(json, "rep", &rep) < 0) {
        xqc_gamora_json_int(json, "bitrate", &rep);
    }
    *rep_idx = xqc_abr_clamp_rep_index(rep, rates_count);

    if (log_info) {
        if (log_info->raw_candidate < 0) log_info->raw_candidate = *cand_idx;
        if (log_info->raw_rep < 0) log_info->raw_rep = *rep_idx;
    }
    return 0;
}

static int
xqc_gamora_enqueue_action(xqc_player_ctx_t *player,
                          const xqc_gamora_candidate_t *cand,
                          int rep)
{
    if (!player || !cand) return -1;

    xqc_request_state_t req;
    memset(&req, 0, sizeof(req));
    req.video_index = cand->video_index;
    req.chunk_index = cand->chunk_index;
    req.rep_index = rep;
    req.duration = xqc_gamora_chunk_duration_s(player);
    req.play_prob = cand->play_prob;
    double chunk_mbit = xqc_gamora_candidate_rep_chunk_mbit(
        player, cand, req.duration, rep);
    req.request_size = chunk_mbit > 0.0
        ? (size_t)(chunk_mbit * 1000000.0 / 8.0 + 0.5)
        : xqc_abr_estimate_chunk_bytes(xqc_gamora_rate_kbps(player, rep),
                                       req.duration);
    xqc_abr_prepare_request_first_frame(player, &req);

    return xqc_request_queue_enqueue(&player->request_queue, &req);
}

/* Match the six/three-decimal JSON wire used by gamora_policy_server.py. */
static double
xqc_gamora_wire_round(double value, double scale)
{
    if (!isfinite(value)) return 0.0;
    return round(value * scale) / scale;
}

static int
xqc_gamora_build_native_state(xqc_player_ctx_t *player,
                              const xqc_gamora_candidate_t *candidates,
                              int candidate_count,
                              xqc_gamora_policy_state_t *state)
{
    if (!player || !candidates || candidate_count <= 0 || !state) return -1;
    int rate_count = xqc_gamora_rates_count(player);
    if (rate_count <= 0 || rate_count > XQC_GAMORA_POLICY_MAX_RATES
        || candidate_count > XQC_GAMORA_POLICY_MAX_CANDIDATES) {
        return -1;
    }

    memset(state, 0, sizeof(*state));
    state->current_video_index = atomic_load_explicit(
        &player->curr_index, memory_order_acquire);
    if (state->current_video_index < 0) state->current_video_index = 0;
    state->duration_s = xqc_gamora_wire_round(
        xqc_gamora_chunk_duration_s(player), 1000000.0);
    state->bandwidth_mbps = xqc_gamora_wire_round(
        xqc_gamora_bandwidth_mbps(player), 1000000.0);
    state->latency_s = xqc_gamora_wire_round(
        xqc_gamora_latency_s(player), 1000000.0);
    state->packet_loss = 0.0;
    if (state->current_video_index < VIDEO_SIZE
        && player->videos[state->current_video_index]) {
        state->current_buffer_s = xqc_gamora_wire_round(
            player->videos[state->current_video_index]->buffered_time,
            1000000.0);
        if (!isfinite(state->current_buffer_s)
            || state->current_buffer_s < 0.0) {
            state->current_buffer_s = 0.0;
        }
    }
    state->total_buffer_s = xqc_gamora_wire_round(
        xqc_gamora_total_buffer_s(player, candidates, candidate_count),
        1000000.0);
    state->buffer_max_s = xqc_gamora_wire_round(
        state->duration_s * (double)candidate_count, 1000000.0);
    state->min_play_probability = xqc_gamora_wire_round(
        player->config.amphi_min_play_prob, 1000000.0);
    if (!isfinite(state->min_play_probability)
        || state->min_play_probability < 0.0) {
        state->min_play_probability = 0.0;
    }
    if (state->min_play_probability > 1.0) {
        state->min_play_probability = 1.0;
    }
    state->queue_size = candidate_count;
    state->rate_count = rate_count;
    state->candidate_count = candidate_count;
    for (int rep = 0; rep < rate_count; ++rep) {
        state->rates_kbps[rep] = xqc_gamora_wire_round(
            xqc_gamora_rate_kbps(player, rep), 1000.0);
    }
    for (int i = 0; i < candidate_count; ++i) {
        xqc_gamora_policy_candidate_t *output = &state->candidates[i];
        output->video_index = candidates[i].video_index;
        output->chunk_index = candidates[i].chunk_index;
        output->priority = candidates[i].priority;
        output->play_prob = xqc_gamora_wire_round(
            candidates[i].play_prob, 1000000.0);
        output->buffered_time_s = xqc_gamora_wire_round(
            candidates[i].buffered_time, 1000000.0);
        output->expected_start_s = xqc_gamora_wire_round(
            candidates[i].expected_start_s, 1000000.0);
        output->last_rep_index = candidates[i].last_rep_index;
        for (int rep = 0; rep < rate_count; ++rep) {
            output->rep_chunk_mbits[rep] = xqc_gamora_wire_round(
                xqc_gamora_candidate_rep_chunk_mbit(
                    player, &candidates[i], state->duration_s, rep),
                1000000.0);
        }
    }
    return 0;
}

static int
xqc_gamora_state_identity_matches(
    const xqc_gamora_policy_state_t *submitted,
    const xqc_gamora_policy_state_t *current)
{
    if (!submitted || !current
        || submitted->current_video_index != current->current_video_index
        || submitted->rate_count != current->rate_count
        || submitted->candidate_count != current->candidate_count) {
        return 0;
    }
    for (int i = 0; i < current->candidate_count; ++i) {
        const xqc_gamora_policy_candidate_t *left =
            &submitted->candidates[i];
        const xqc_gamora_policy_candidate_t *right =
            &current->candidates[i];
        if (left->video_index != right->video_index
            || left->chunk_index != right->chunk_index
            || left->priority != right->priority
            || left->last_rep_index != right->last_rep_index) {
            return 0;
        }
    }
    return 1;
}

static int
xqc_gamora_run_native_policy(xqc_player_ctx_t *player,
                             const xqc_gamora_candidate_t *candidates,
                             int candidate_count)
{
    xqc_gamora_policy_state_t current_state;
    if (!player->gamora_policy_executor) {
        LOGE("Gamora", "native policy worker is unavailable");
        return -1;
    }
    if (xqc_gamora_build_native_state(player, candidates, candidate_count,
                                      &current_state) < 0) {
        LOGE("Gamora", "native policy state construction failed");
        return -1;
    }

    uint64_t request_epoch = atomic_load_explicit(
        &player->active_request_epoch, memory_order_acquire);
    uint64_t request_sequence = atomic_load_explicit(
        &player->next_request_seq, memory_order_acquire);
    xqc_gamora_policy_result_t result;
    int take_result = xqc_gamora_policy_executor_take(
        player->gamora_policy_executor, &result);
    if (take_result < 0) {
        LOGE("Gamora", "native policy result retrieval failed");
        return -1;
    }
    if (take_result > 0) {
        int current = result.request_epoch == request_epoch
            && result.request_sequence == request_sequence
            && xqc_gamora_state_identity_matches(&result.state,
                                                  &current_state);
        if (!current) {
            LOGI("Gamora",
                 "native policy result discarded reason=stale "
                 "submitted_epoch=%" PRIu64 " current_epoch=%" PRIu64 " "
                 "submitted_seq=%" PRIu64 " current_seq=%" PRIu64,
                 result.request_epoch, request_epoch,
                 result.request_sequence, request_sequence);
        } else if (result.status < 0) {
            LOGE("Gamora", "native policy inference failed: %s",
                 result.error[0] ? result.error : "unknown error");
            return -1;
        } else {
            xqc_gamora_policy_decision_t *decision = &result.decision;
            if (decision->candidate_index < 0
                || decision->candidate_index >= candidate_count
                || decision->representation_index < 0
                || decision->representation_index
                   >= current_state.rate_count) {
                LOGE("Gamora",
                     "native policy returned invalid action candidate=%d rep=%d",
                     decision->candidate_index,
                     decision->representation_index);
                return -1;
            }
            const xqc_gamora_candidate_t *candidate =
                &candidates[decision->candidate_index];
            if (xqc_gamora_enqueue_action(
                    player, candidate,
                    decision->representation_index) < 0) {
                LOGE("Gamora", "native policy action enqueue failed");
                return -1;
            }
            LOGI("Gamora",
                 "native policy action checkpoint=%s raw=%d/%d final=%d "
                 "video=%d chunk=%d rep=%d score=%.6f p=%.3f buf=%.3fs "
                 "start=%.3fs adj=%d reason=%s inference_us=%" PRIu64 " "
                 "execution=async-batched",
                 xqc_gamora_policy_checkpoint_sha256(player->gamora_policy),
                 decision->raw_candidate_index,
                 decision->raw_representation_index,
                 decision->candidate_index, candidate->video_index,
                 candidate->chunk_index, decision->representation_index,
                 decision->raw_score, candidate->play_prob,
                 candidate->buffered_time, candidate->expected_start_s,
                 decision->adjusted, decision->reason,
                 result.inference_us);
            return 1;
        }
    }

    int submit_result = xqc_gamora_policy_executor_submit(
        player->gamora_policy_executor, request_epoch, request_sequence,
        &current_state);
    if (submit_result < 0) {
        LOGE("Gamora", "native policy state submission failed");
        return -1;
    }
    if (submit_result > 0) {
        LOGD("Gamora",
             "native policy state queued epoch=%" PRIu64
             " request_seq=%" PRIu64 " candidates=%d",
             request_epoch, request_sequence, candidate_count);
    }
    return 0;
}

static int
xqc_gamora_fallback(xqc_player_ctx_t *player)
{
    int n = xqc_preload_select_dashlet(player);
    if (n > 0) {
        (void)xqc_abr_select_mpc(player);
    }
    return n;
}

int
xqc_preload_select_gamora(xqc_player_ctx_t *player)
{
    if (!player || !player->request_queue.data) return -1;

    xqc_gamora_queue_clear(&player->request_queue);

    xqc_gamora_candidate_t cands[MAX_QUEUE_SIZE];
    int cand_cnt = xqc_gamora_collect_candidates(
        player, cands, (int)(sizeof(cands) / sizeof(cands[0])));
    if (cand_cnt <= 0) {
        return -1;
    }

    int rates_count = xqc_gamora_rates_count(player);
    if (rates_count <= 0) return -1;

    if (player->gamora_policy) {
        return xqc_gamora_run_native_policy(player, cands, cand_cnt);
    }

    char request_json[XQC_GAMORA_JSON_MAX];
    char response_json[512];
    const char *socket_path = player->config.gamora_socket_path;
    if (!socket_path || socket_path[0] == '\0') {
        socket_path = getenv(XQC_GAMORA_SOCKET_ENV);
    }
    if (!socket_path || socket_path[0] == '\0') {
        socket_path = XQC_GAMORA_DEFAULT_SOCKET;
    }

    int cand_idx = -1;
    int rep_idx = -1;
    xqc_gamora_action_log_t action_log;
    memset(&action_log, 0, sizeof(action_log));
    if (xqc_gamora_build_request_json(player, cands, cand_cnt,
                                      request_json,
                                      sizeof(request_json)) == 0
        && xqc_gamora_call_policy(socket_path, request_json,
                                  response_json,
                                  sizeof(response_json)) == 0
        && xqc_gamora_parse_action(response_json, cands, cand_cnt,
                                   rates_count, &cand_idx, &rep_idx,
                                   &action_log) == 0)
    {
        if (xqc_gamora_enqueue_action(player, &cands[cand_idx], rep_idx) == 0) {
            LOGI("Gamora",
                 "policy action: raw=%d/%d final=%d video=%d chunk=%d rep=%d "
                 "p=%.3f buf=%.3fs start=%.3fs adj=%d reason=%s",
                 action_log.raw_candidate, action_log.raw_rep,
                 cand_idx, cands[cand_idx].video_index,
                 cands[cand_idx].chunk_index, rep_idx,
                 cands[cand_idx].play_prob, cands[cand_idx].buffered_time,
                 cands[cand_idx].expected_start_s,
                 action_log.adjusted, action_log.reason);
            return 1;
        }
    }

    LOGW("Gamora", "policy unavailable or invalid; fallback to Dashlet+MPC");
    return xqc_gamora_fallback(player);
}
