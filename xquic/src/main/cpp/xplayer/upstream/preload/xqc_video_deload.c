#include "xqc_video_deload.h"

#include "xplayer_config.h"
#include "xplayer_ctx.h"
#include "xplayer_init.h"
#include "xplayer_log.h"
#include "xplayer_util.h"
#include "xqc_abr_common.h"
#include "xqc_abr_util.h"
#include "xqc_mpd.h"
#include "xqc_request_queue.h"
#include "xqc_video_ctx.h"
#include "xqc_video_switch_model.h"

#include <math.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define XQC_DELOAD_EPS 1e-9
#define XQC_DELOAD_BMAX_S 10.0
#define XQC_DELOAD_MAX_TRAJECTORY_CANDIDATES \
    (XQC_DELOAD_TRAJECTORY_COUNT * XQC_DELOAD_TRAJECTORY_TASKS)

#if XQC_DELOAD_TRAJECTORY_COUNT < 1
#error "XQC_DELOAD_TRAJECTORY_COUNT must be positive"
#endif

#if XQC_DELOAD_TRAJECTORY_TASKS < 1
#error "XQC_DELOAD_TRAJECTORY_TASKS must be positive"
#endif

typedef struct xqc_deload_video_s {
    int video_index;
    int next_chunk;
    double cached_end_s;
    double play_pos_s;
    double demand;
    int active;
} xqc_deload_video_t;

typedef struct xqc_deload_trajectory_input_s {
    int curr_video;
    int video_limit;

    double wall_ts[VIDEO_SIZE];
    double played_ts[VIDEO_SIZE];
    double cached_end_s[VIDEO_SIZE];
    int next_chunk[VIDEO_SIZE];
} xqc_deload_trajectory_input_t;

typedef struct xqc_deload_trajectory_state_s {
    int curr_video;
    int video_limit;

    double wall_ts[VIDEO_SIZE];
    double played_ts[VIDEO_SIZE];
    double cached_end_s[VIDEO_SIZE];
    double leave_time_s[VIDEO_SIZE];
    int next_chunk[VIDEO_SIZE];
} xqc_deload_trajectory_state_t;

typedef struct xqc_deload_trajectory_task_s {
    int video_index;
    int chunk_index;
} xqc_deload_trajectory_task_t;

typedef struct xqc_deload_trajectory_path_s {
    xqc_deload_trajectory_task_t tasks[XQC_DELOAD_TRAJECTORY_TASKS];
    int task_count;
    int cancelled_tasks;
} xqc_deload_trajectory_path_t;

typedef struct xqc_deload_ranked_task_s {
    int video_index;
    int chunk_index;
    int appearances;
    int rank_score;
    int rank_sum;
    int selected;
} xqc_deload_ranked_task_t;

typedef enum xqc_deload_trajectory_advance_e {
    XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID = -1,
    XQC_DELOAD_TRAJECTORY_ADVANCE_COMPLETE = 0,
    XQC_DELOAD_TRAJECTORY_ADVANCE_CANCELLED,
} xqc_deload_trajectory_advance_t;

static void
deload_queue_clear(xqc_request_queue_t *q)
{
    if (!q) return;
    q->head = 0;
    q->tail = 0;
    q->size = 0;
}

static int
deload_queue_push(xqc_request_queue_t *q, const xqc_request_state_t *req)
{
    return xqc_request_queue_enqueue(q, req);
}

static double
deload_chunk_duration_s(const xqc_player_ctx_t *player)
{
    double dur = player ? player->duration : 0.0;
    if (!(dur > XQC_DELOAD_EPS)) dur = XPLAYER_DURATION;
    if (!(dur > XQC_DELOAD_EPS)) dur = 1.0;
    return dur;
}

static double
deload_video_duration_s(const xqc_video_ctx_t *video, double chunk_dur)
{
    if (!video || video->chunk_count <= 0) return 0.0;
    return (double)video->chunk_count * chunk_dur;
}

static double
deload_survival(const xqc_video_ctx_t *video, double t, double video_duration_s)
{
    if (t <= 0.0) return 1.0;
    if (video_duration_s > XQC_DELOAD_EPS && t >= video_duration_s) {
        return 0.0;
    }
    if (!video || !video->switch_model) {
        return video_duration_s <= XQC_DELOAD_EPS || t < video_duration_s
                   ? 1.0 : 0.0;
    }

    return clamp01(1.0 - xqc_switch_model_cdf(video->switch_model, t));
}

static double
deload_cond_survival(const xqc_video_ctx_t *video,
                     double tau,
                     double t0,
                     double video_duration_s)
{
    if (tau <= t0 + XQC_DELOAD_EPS) return 1.0;

    double s0 = deload_survival(video, t0, video_duration_s);
    if (s0 <= XQC_DELOAD_EPS) return 0.0;

    return clamp01(deload_survival(video, tau, video_duration_s) / s0);
}

static int
deload_first_not_downloaded_chunk(const xqc_video_ctx_t *video)
{
    if (!video) return 0;

    int r = xqc_video_next_pending_chunk_index(video);
    if (r < 0) r = 0;

    int first = video->consumed_index + 1;
    if (first < 0) first = 0;
    for (int c = first; c < r; ++c) {
        if (!xqc_chunk_state_is_downloaded(
                xqc_video_get_chunk_state(video, c)))
        {
            return c;
        }
    }

    return r;
}

static void
deload_fill_inflight_state(const xqc_player_ctx_t *player,
                           const xqc_video_ctx_t *video,
                           int video_index,
                           int chunk_index,
                           xqc_request_state_t *req)
{
    if (!video || !req) return;

    req->is_inflight = 0;
    req->request_size = 0;

    if (!xqc_chunk_state_is_inflight(
            xqc_video_get_chunk_state(video, chunk_index)))
    {
        return;
    }

    req->is_inflight = 1;
    if (video->chunks && video->chunks[chunk_index]) {
        xqc_chunk_t *chunk = video->chunks[chunk_index];
        req->rep_index = chunk->abr_rep_index;
        if (req->rep_index < 0 && video->bitrates) {
            req->rep_index = xqc_abr_video_rep_to_action(
                player, video_index, video->bitrates[chunk_index]);
        }
        if (chunk->request_size > chunk->recv_size) {
            req->request_size = chunk->request_size - chunk->recv_size;
        }
    }
}

static double
deload_trajectory_u(int scenario_index,
                    int video_index,
                    const xqc_request_state_t *root_request)
{
    double strata =
        ((double)scenario_index + 0.5)
        / (double)XQC_DELOAD_TRAJECTORY_COUNT;
    uint32_t key = (uint32_t)(video_index + 1) * 2654435761u;
    if (root_request) {
        key ^= (uint32_t)(root_request->video_index + 17) * 2246822519u;
        key ^= (uint32_t)(root_request->chunk_index + 31) * 3266489917u;
    }
    key ^= key >> 16;
    key *= 2246822519u;
    key ^= key >> 13;

    double u = strata + (double)key / 4294967296.0;
    u -= floor(u);
    if (u <= 1e-6) u = 1e-6;
    if (u >= 1.0 - 1e-6) u = 1.0 - 1e-6;
    return u;
}

static double
deload_trajectory_cond_quantile(const xqc_switch_model_t *model,
                                double start_s,
                                double cap_s,
                                double u)
{
    if (!(cap_s > 0.0) || !isfinite(cap_s)) return fmax(start_s, 0.0);
    if (!isfinite(start_s) || start_s < 0.0) start_s = 0.0;
    if (start_s >= cap_s - XQC_DELOAD_EPS) return cap_s;
    if (!model) return cap_s;

    double f0 = xqc_switch_model_cdf(model, start_s);
    if (f0 >= 1.0 - XQC_DELOAD_EPS) return start_s;
    double target = f0 + clamp01(u) * (1.0 - f0);

    double lo = start_s;
    double hi = cap_s;
    for (int i = 0; i < 24; ++i) {
        double mid = 0.5 * (lo + hi);
        if (xqc_switch_model_cdf(model, mid) < target) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5 * (lo + hi);
}

static size_t
deload_trajectory_chunk_bytes(const xqc_player_ctx_t *player,
                              int video_index,
                              int rep_index,
                              int chunk_index,
                              double chunk_dur)
{
    if (!player || !player->abr || player->abr->bitrate_nums <= 0) return 0;

    return xqc_abr_video_action_chunk_bytes(
        player, video_index, chunk_index, rep_index, chunk_dur);
}

static int
deload_trajectory_reference_rep(const xqc_player_ctx_t *player,
                                int video_index,
                                int chunk_index,
                                double bandwidth_mbps,
                                double chunk_dur)
{
    if (!player || !player->abr || player->abr->bitrate_nums <= 0) return 0;
    if (!(bandwidth_mbps > XQC_DELOAD_EPS)) bandwidth_mbps = MIN_BW_Mbps;

    for (int rep = player->abr->bitrate_nums - 1; rep >= 0; --rep) {
        size_t bytes = deload_trajectory_chunk_bytes(
            player, video_index, rep, chunk_index, chunk_dur);
        double transfer_s =
            8.0 * (double)bytes / (bandwidth_mbps * 1000000.0);
        if (transfer_s <= chunk_dur + XQC_DELOAD_EPS) return rep;
    }
    return 0;
}

static void
deload_trajectory_capture_input(
    const xqc_player_ctx_t *player,
    const xqc_request_state_t *root_request,
    xqc_deload_trajectory_input_t *input)
{
    memset(input, 0, sizeof(*input));
    input->curr_video =
        atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (input->curr_video < 0) input->curr_video = 0;

    input->video_limit = xqc_player_download_video_count(player);
    if (input->video_limit > VIDEO_SIZE) input->video_limit = VIDEO_SIZE;

    for (int v = 0; v < input->video_limit; ++v) {
        const xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        input->wall_ts[v] =
            isfinite(video->wall_ts) && video->wall_ts > 0.0
            ? video->wall_ts : 0.0;
        input->played_ts[v] =
            isfinite(video->played_ts) && video->played_ts > 0.0
            ? video->played_ts : 0.0;
        input->cached_end_s[v] =
            isfinite(video->video_ts) && video->video_ts > 0.0
            ? video->video_ts : 0.0;
        if (input->cached_end_s[v] < input->played_ts[v]) {
            input->cached_end_s[v] = input->played_ts[v];
        }

        int next_chunk = deload_first_not_downloaded_chunk(video);
        if (root_request && root_request->video_index == v) {
            next_chunk = root_request->chunk_index;
        }
        if (next_chunk < 0) next_chunk = 0;
        if (next_chunk > video->chunk_count) next_chunk = video->chunk_count;
        input->next_chunk[v] = next_chunk;
    }
}

static void
deload_trajectory_init(const xqc_player_ctx_t *player,
                       const xqc_deload_trajectory_input_t *input,
                       const xqc_request_state_t *root_request,
                       int scenario_index,
                       xqc_deload_trajectory_state_t *state)
{
    memset(state, 0, sizeof(*state));
    state->curr_video = input->curr_video;
    state->video_limit = input->video_limit;

    double chunk_dur = deload_chunk_duration_s(player);
    for (int v = 0; v < state->video_limit; ++v) {
        const xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        state->wall_ts[v] = input->wall_ts[v];
        state->played_ts[v] = input->played_ts[v];
        state->cached_end_s[v] = input->cached_end_s[v];
        state->next_chunk[v] = input->next_chunk[v];

        double video_dur = deload_video_duration_s(video, chunk_dur);
        double start_s =
            v == state->curr_video ? state->wall_ts[v] : 0.0;
        double u = deload_trajectory_u(
            scenario_index, v, root_request);
        state->leave_time_s[v] = deload_trajectory_cond_quantile(
            video->switch_model, start_s, video_dur, u);
    }
}

static xqc_deload_trajectory_advance_t
deload_trajectory_advance_playback(xqc_deload_trajectory_state_t *state,
                                   double dt_s,
                                   int task_video)
{
    if (!state) return XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID;

    if (!(dt_s > XQC_DELOAD_EPS)) {
        return XQC_DELOAD_TRAJECTORY_ADVANCE_COMPLETE;
    }
    double remaining = dt_s;
    int guard = 0;
    while (remaining > XQC_DELOAD_EPS && guard++ < VIDEO_SIZE * 3) {
        int video_index = state->curr_video;
        if (video_index < 0 || video_index >= state->video_limit) {
            remaining = 0.0;
            break;
        }

        double until_switch =
            state->leave_time_s[video_index] - state->wall_ts[video_index];
        if (!(until_switch > XQC_DELOAD_EPS)) {
            state->curr_video++;
            if (task_video >= 0 && state->curr_video > task_video) {
                return XQC_DELOAD_TRAJECTORY_ADVANCE_CANCELLED;
            }
            continue;
        }

        double step = remaining < until_switch ? remaining : until_switch;
        double buffer =
            state->cached_end_s[video_index] - state->played_ts[video_index];
        if (!isfinite(buffer) || buffer < 0.0) buffer = 0.0;
        double played = step < buffer ? step : buffer;

        state->played_ts[video_index] += played;
        state->wall_ts[video_index] += step;
        remaining -= step;

        if (step >= until_switch - XQC_DELOAD_EPS) {
            state->curr_video++;
            if (task_video >= 0 && state->curr_video > task_video) {
                return XQC_DELOAD_TRAJECTORY_ADVANCE_CANCELLED;
            }
        }
    }

    return XQC_DELOAD_TRAJECTORY_ADVANCE_COMPLETE;
}

static int
deload_trajectory_pick_task(const xqc_player_ctx_t *player,
                            const xqc_deload_trajectory_state_t *state,
                            int *video_index,
                            int *chunk_index)
{
    if (video_index) *video_index = -1;
    if (chunk_index) *chunk_index = -1;
    if (!player || !state) return 0;

    int curr = state->curr_video;
    if (curr < 0 || curr >= state->video_limit) return 0;
    int end = curr + HORIZON;
    if (end > state->video_limit) end = state->video_limit;

    double prefix_satisfied = 1.0;
    double best_demand = 0.0;
    int best_video = -1;
    int best_chunk = -1;

    for (int v = curr; v < end; ++v) {
        const xqc_video_ctx_t *video = player->videos[v];
        int chunk = state->next_chunk[v];
        if (!video || chunk < 0 || chunk >= video->chunk_count) continue;

        double cached = state->cached_end_s[v];
        double play_pos = v == curr ? state->wall_ts[v] : 0.0;
        double video_dur = deload_video_duration_s(
            video, deload_chunk_duration_s(player));
        double p_uncovered = v == curr
            ? deload_cond_survival(video, cached, play_pos, video_dur)
            : deload_survival(video, cached, video_dur);
        double demand = prefix_satisfied * p_uncovered;
        prefix_satisfied *= clamp01(1.0 - p_uncovered);

        double buffer_s = cached - play_pos;
        if (!isfinite(buffer_s) || buffer_s < 0.0) buffer_s = 0.0;
        if (buffer_s >= XQC_DELOAD_BMAX_S) continue;

        if (demand > best_demand + XQC_DELOAD_EPS
            || (best_video >= 0
                && fabs(demand - best_demand) <= XQC_DELOAD_EPS
                && (v < best_video
                    || (v == best_video && chunk < best_chunk))))
        {
            best_demand = demand;
            best_video = v;
            best_chunk = chunk;
        }
    }

    if (best_video < 0) return 0;
    if (video_index) *video_index = best_video;
    if (chunk_index) *chunk_index = best_chunk;
    return 1;
}

static xqc_deload_trajectory_advance_t
deload_trajectory_apply_task(const xqc_player_ctx_t *player,
                             xqc_deload_trajectory_state_t *state,
                             int video_index,
                             int chunk_index,
                             int rep_index,
                             double bandwidth_mbps,
                             const xqc_request_state_t *request)
{
    if (!player || !state || !player->abr) {
        return XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID;
    }
    if (video_index < state->curr_video
        || video_index < 0 || video_index >= state->video_limit)
    {
        return XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID;
    }

    const xqc_video_ctx_t *video = player->videos[video_index];
    if (!video || chunk_index < 0 || chunk_index >= video->chunk_count) {
        return XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID;
    }
    if (!(bandwidth_mbps > XQC_DELOAD_EPS)) bandwidth_mbps = MIN_BW_Mbps;

    double chunk_dur = deload_chunk_duration_s(player);
    size_t bytes = 0;
    if (request && request->is_inflight
        && request->video_index == video_index
        && request->chunk_index == chunk_index
        && request->request_size > 0)
    {
        bytes = request->request_size;
    } else {
        bytes = deload_trajectory_chunk_bytes(
            player, video_index, rep_index, chunk_index, chunk_dur);
    }
    if (bytes == 0) return XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID;

    double transfer_s =
        8.0 * (double)bytes / (bandwidth_mbps * 1000000.0);
    xqc_deload_trajectory_advance_t result =
        deload_trajectory_advance_playback(
            state, transfer_s, video_index);
    if (result != XQC_DELOAD_TRAJECTORY_ADVANCE_COMPLETE) return result;

    double chunk_end = (double)(chunk_index + 1) * chunk_dur;
    if (chunk_end > state->cached_end_s[video_index]) {
        state->cached_end_s[video_index] = chunk_end;
    }
    state->next_chunk[video_index] = chunk_index + 1;
    return XQC_DELOAD_TRAJECTORY_ADVANCE_COMPLETE;
}

static int
deload_init_states(xqc_player_ctx_t *player,
                   xqc_deload_video_t *states,
                   int state_cap)
{
    if (!player || !states || state_cap <= 0) return 0;

    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);
    if (curr < 0) curr = 0;
    int limit = xqc_player_download_video_count(player);
    if (curr >= limit) return 0;

    int end = curr + HORIZON;
    if (end > limit) end = limit;

    int n = 0;

    for (int v = curr; v < end && n < state_cap; ++v) {
        xqc_video_ctx_t *video = player->videos[v];
        if (!video) continue;

        xqc_video_state_t state =
            atomic_load_explicit(&video->state, memory_order_acquire);
        if (state == XQC_VIDEO_FINISH) continue;

        int next = deload_first_not_downloaded_chunk(video);
        if (next < 0) next = 0;
        if (next >= video->chunk_count) continue;

        xqc_deload_video_t *dv = &states[n++];
        memset(dv, 0, sizeof(*dv));

        dv->video_index = v;
        dv->next_chunk = next;
        dv->cached_end_s = video->video_ts;
        dv->play_pos_s = v == curr ? fmax(video->wall_ts, 0.0) : 0.0;
        dv->active = 1;
    }

    return n;
}

static void
deload_update_demands(xqc_player_ctx_t *player,
                      xqc_deload_video_t *states,
                      int n)
{
    if (!player || !states || n <= 0) return;

    double chunk_dur = deload_chunk_duration_s(player);
    double prefix_satisfied = 1.0;
    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);

    for (int i = 0; i < n; ++i) {
        xqc_deload_video_t *dv = &states[i];
        dv->demand = 0.0;
        if (!dv->active) continue;

        xqc_video_ctx_t *video = player->videos[dv->video_index];
        if (!video || dv->next_chunk >= video->chunk_count) {
            dv->active = 0;
            continue;
        }

        double video_dur = deload_video_duration_s(video, chunk_dur);
        double p_uncovered = 0.0;
        if (dv->video_index == curr) {
            p_uncovered = deload_cond_survival(
                video, dv->cached_end_s, dv->play_pos_s, video_dur);
        } else {
            p_uncovered = deload_survival(video, dv->cached_end_s, video_dur);
        }

        dv->demand = prefix_satisfied * p_uncovered;
        prefix_satisfied *= clamp01(1.0 - p_uncovered);
    }
}

static double
deload_sum_demands(const xqc_deload_video_t *states, int n)
{
    if (!states || n <= 0) return 0.0;

    double sum = 0.0;
    for (int i = 0; i < n; ++i) {
        if (!states[i].active) continue;
        double d = states[i].demand;
        if (isfinite(d) && d > 0.0) {
            sum += d;
        }
    }
    return sum;
}

static void
deload_log_demands(const xqc_deload_video_t *states,
                   int n,
                   int selected,
                   double total_demand)
{
    if (!states || n <= 0) return;

    LOGI("DeLoad", "demand candidates n=%d selected_slot=%d sum=%.6f",
         n, selected, total_demand);
    for (int i = 0; i < n; ++i) {
        const xqc_deload_video_t *dv = &states[i];
        double buffer_s = dv->cached_end_s - dv->play_pos_s;
        if (!isfinite(buffer_s) || buffer_s < 0.0) buffer_s = 0.0;
        int eligible = dv->active && buffer_s < XQC_DELOAD_BMAX_S;

        LOGD("DeLoad",
             "demand video=%d chunk=%d demand=%.6f cached=%.3fs play=%.3fs buffer=%.3fs active=%d eligible=%d selected=%d",
             dv->video_index, dv->next_chunk, dv->demand,
             dv->cached_end_s, dv->play_pos_s, buffer_s,
             dv->active, eligible, i == selected);
    }
}

static int
deload_select_state(const xqc_deload_video_t *states, int n)
{
    int best = -1;
    double best_demand = 0.0;

    for (int i = 0; i < n; ++i) {
        const xqc_deload_video_t *dv = &states[i];
        if (!dv->active) continue;
        if (dv->cached_end_s - dv->play_pos_s >= XQC_DELOAD_BMAX_S) continue;

        if (dv->demand > best_demand + XQC_DELOAD_EPS) {
            best = i;
            best_demand = dv->demand;
            continue;
        }

        if (best >= 0 && fabs(dv->demand - best_demand) <= XQC_DELOAD_EPS) {
            const xqc_deload_video_t *bv = &states[best];
            if (dv->video_index < bv->video_index
                || (dv->video_index == bv->video_index
                    && dv->next_chunk < bv->next_chunk))
            {
                best = i;
            }
        }
    }

    return best;
}

static double
deload_chunk_play_prob(const xqc_player_ctx_t *player,
                       int video_index,
                       int chunk_index,
                       double chunk_dur)
{
    if (!player || video_index < 0 || video_index >= VIDEO_SIZE) return 1.0;
    if (chunk_index < 0) return 1.0;
    if (!(chunk_dur > XQC_DELOAD_EPS)) chunk_dur = 1.0;

    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video) return 1.0;

    double chunk_start_s = (double)chunk_index * chunk_dur;
    double video_dur = deload_video_duration_s(video, chunk_dur);
    int curr = atomic_load_explicit(&player->curr_index, memory_order_acquire);

    if (video_index == curr) {
        double ts = video->wall_ts;
        if (!isfinite(ts) || ts < 0.0) ts = 0.0;
        return deload_cond_survival(video, chunk_start_s, ts, video_dur);
    }

    return deload_cond_survival(video, chunk_start_s, 0.0, video_dur);
}

int
xqc_deload_pick_video(xqc_player_ctx_t *player,
                      int *video_index,
                      int *chunk_index,
                      double *video_demand,
                      double *sum_demand)
{
    if (video_index) *video_index = -1;
    if (chunk_index) *chunk_index = -1;
    if (video_demand) *video_demand = 0.0;
    if (sum_demand) *sum_demand = 0.0;
    if (!player) return -1;

    xqc_deload_video_t states[HORIZON];
    int n = deload_init_states(player, states, HORIZON);
    if (n <= 0) return 0;

    deload_update_demands(player, states, n);
    double total_demand = deload_sum_demands(states, n);
    int selected = deload_select_state(states, n);
    deload_log_demands(states, n, selected, total_demand);
    if (selected < 0) {
        if (sum_demand) *sum_demand = total_demand;
        return 0;
    }

    xqc_deload_video_t *dv = &states[selected];
    if (video_index) *video_index = dv->video_index;
    if (chunk_index) *chunk_index = dv->next_chunk;
    if (video_demand) *video_demand = dv->demand;
    if (sum_demand) *sum_demand = total_demand;
    return 1;
}

static int
deload_trajectory_task_equal(const xqc_deload_trajectory_task_t *lhs,
                             int video_index,
                             int chunk_index)
{
    return lhs
           && lhs->video_index == video_index
           && lhs->chunk_index == chunk_index;
}

static int
deload_build_trajectory_paths(
    const xqc_player_ctx_t *player,
    const xqc_deload_trajectory_input_t *input,
    const xqc_request_state_t *root_request,
    double bandwidth_mbps,
    xqc_deload_trajectory_path_t paths[XQC_DELOAD_TRAJECTORY_COUNT])
{
    if (!player || !input || !root_request || !paths || !player->abr) return 0;

    double chunk_dur = deload_chunk_duration_s(player);
    int valid_paths = 0;
    for (int s = 0; s < XQC_DELOAD_TRAJECTORY_COUNT; ++s) {
        xqc_deload_trajectory_path_t *path = &paths[s];
        memset(path, 0, sizeof(*path));

        xqc_deload_trajectory_state_t state;
        deload_trajectory_init(player, input, root_request, s, &state);
        valid_paths++;

        for (int depth = 0; depth < XQC_DELOAD_TRAJECTORY_TASKS; ++depth)
        {
            int video_index = -1;
            int chunk_index = -1;
            const xqc_request_state_t *request = NULL;
            if (depth == 0) {
                video_index = root_request->video_index;
                chunk_index = root_request->chunk_index;
                request = root_request;
            } else if (!deload_trajectory_pick_task(
                           player, &state, &video_index, &chunk_index))
            {
                break;
            }

            xqc_deload_trajectory_task_t *task =
                &path->tasks[path->task_count++];
            task->video_index = video_index;
            task->chunk_index = chunk_index;

            /* Bitrate is only a transfer-time reference here. The shared MPC
             * chooses the actual representations after the queue is built. */
            int rep_index =
                request && request->is_inflight && request->rep_index >= 0
                ? request->rep_index
                : deload_trajectory_reference_rep(
                      player, video_index, chunk_index, bandwidth_mbps,
                      chunk_dur);
            xqc_deload_trajectory_advance_t result =
                deload_trajectory_apply_task(
                    player, &state, video_index, chunk_index, rep_index,
                    bandwidth_mbps, request);
            if (result == XQC_DELOAD_TRAJECTORY_ADVANCE_INVALID) {
                path->task_count--;
                break;
            }
            if (result == XQC_DELOAD_TRAJECTORY_ADVANCE_CANCELLED) {
                path->cancelled_tasks++;
                continue;
            }
        }
    }
    return valid_paths;
}

static int
deload_rank_trajectory_tasks(
    const xqc_deload_trajectory_path_t paths[XQC_DELOAD_TRAJECTORY_COUNT],
    int path_count,
    xqc_deload_ranked_task_t
        ranked[XQC_DELOAD_MAX_TRAJECTORY_CANDIDATES])
{
    if (!paths || !ranked || path_count <= 0) return 0;

    int ranked_count = 0;
    for (int s = 0; s < path_count; ++s) {
        const xqc_deload_trajectory_path_t *path = &paths[s];
        for (int pos = 0; pos < path->task_count; ++pos) {
            const xqc_deload_trajectory_task_t *task = &path->tasks[pos];

            int duplicate_in_path = 0;
            for (int prev = 0; prev < pos; ++prev) {
                if (deload_trajectory_task_equal(
                        &path->tasks[prev],
                        task->video_index, task->chunk_index))
                {
                    duplicate_in_path = 1;
                    break;
                }
            }
            if (duplicate_in_path) continue;

            int index = -1;
            for (int i = 0; i < ranked_count; ++i) {
                if (ranked[i].video_index == task->video_index
                    && ranked[i].chunk_index == task->chunk_index)
                {
                    index = i;
                    break;
                }
            }
            if (index < 0) {
                if (ranked_count >= XQC_DELOAD_MAX_TRAJECTORY_CANDIDATES) {
                    continue;
                }
                index = ranked_count++;
                memset(&ranked[index], 0, sizeof(ranked[index]));
                ranked[index].video_index = task->video_index;
                ranked[index].chunk_index = task->chunk_index;
            }

            ranked[index].appearances++;
            ranked[index].rank_sum += pos;
            /* Equal-probability trajectories vote more strongly for tasks
             * that occur earlier in their request order. */
            ranked[index].rank_score +=
                XQC_DELOAD_TRAJECTORY_TASKS - pos;
        }
    }
    return ranked_count;
}

static int
deload_ranked_task_better(const xqc_deload_ranked_task_t *lhs,
                          const xqc_deload_ranked_task_t *rhs)
{
    if (!lhs) return 0;
    if (!rhs) return 1;
    if (lhs->rank_score != rhs->rank_score) {
        return lhs->rank_score > rhs->rank_score;
    }
    if (lhs->appearances != rhs->appearances) {
        return lhs->appearances > rhs->appearances;
    }

    long long lhs_rank =
        (long long)lhs->rank_sum * (long long)rhs->appearances;
    long long rhs_rank =
        (long long)rhs->rank_sum * (long long)lhs->appearances;
    if (lhs_rank != rhs_rank) return lhs_rank < rhs_rank;
    if (lhs->video_index != rhs->video_index) {
        return lhs->video_index < rhs->video_index;
    }
    return lhs->chunk_index < rhs->chunk_index;
}

static void
deload_log_trajectory_queue(
    const xqc_request_queue_t *queue,
    double bandwidth_mbps,
    int path_count,
    int multi_video_paths,
    int cancelled_tasks)
{
    char requests[512];
    size_t off = 0;
    requests[0] = '\0';
    if (queue && queue->data && queue->capacity > 0) {
        for (size_t i = 0; i < queue->size && off < sizeof(requests); ++i) {
            size_t index = (queue->head + i) % queue->capacity;
            const xqc_request_state_t *request = &queue->data[index];
            int n = snprintf(
                requests + off, sizeof(requests) - off,
                "%sV[%d]C[%d]",
                i == 0 ? "" : " | ",
                request->video_index, request->chunk_index);
            if (n < 0) break;
            if ((size_t)n >= sizeof(requests) - off) {
                off = sizeof(requests) - 1;
                requests[off] = '\0';
                break;
            }
            off += (size_t)n;
        }
    }

    LOGI("DeLoad",
         "trajectory_queue scenarios=%d multi_video=%d cancelled=%d "
         "bw=%.3fMbps requests=%zu | %s",
         path_count, multi_video_paths, cancelled_tasks,
         bandwidth_mbps, queue ? queue->size : 0, requests);
}

static int
deload_build_trajectory_request_queue(
    xqc_player_ctx_t *player,
    const xqc_request_state_t *root_request)
{
    if (!player || !root_request) return -1;
    xqc_request_queue_t *queue = &player->request_queue;
    if (!queue->data || queue->capacity == 0) return -1;

    deload_queue_clear(queue);
    xqc_request_state_t root = *root_request;
    if (deload_queue_push(queue, &root) < 0) return -1;

    if (!player->abr || player->abr->bitrate_nums <= 0
        || XQC_DELOAD_TRAJECTORY_TASKS <= 1)
    {
        return 1;
    }

    double bandwidth_mbps = xqc_abr_bw_estimate(
        &player->abr->bw_estimator, MIN_BW_Mbps, 0, NULL, NULL);
    if (!(bandwidth_mbps > MIN_BW_Mbps)) bandwidth_mbps = MIN_BW_Mbps;

    xqc_deload_trajectory_input_t input;
    deload_trajectory_capture_input(player, &root, &input);

    xqc_deload_trajectory_path_t
        paths[XQC_DELOAD_TRAJECTORY_COUNT];
    int path_count = deload_build_trajectory_paths(
        player, &input, &root, bandwidth_mbps, paths);
    if (path_count <= 0) return 1;

    xqc_deload_ranked_task_t
        ranked[XQC_DELOAD_MAX_TRAJECTORY_CANDIDATES];
    memset(ranked, 0, sizeof(ranked));
    int ranked_count = deload_rank_trajectory_tasks(
        paths, path_count, ranked);

    int expected_next[VIDEO_SIZE];
    for (int v = 0; v < VIDEO_SIZE; ++v) {
        expected_next[v] = input.next_chunk[v];
    }
    if (root.video_index >= 0 && root.video_index < VIDEO_SIZE) {
        expected_next[root.video_index] = root.chunk_index + 1;
    }

    /* Aggregate the trajectory votes while preserving each video's chunk
     * prefix, which is required by the real request sender. */
    while (queue->size < queue->capacity
           && queue->size < (size_t)XQC_DELOAD_TRAJECTORY_TASKS)
    {
        int best = -1;
        for (int i = 0; i < ranked_count; ++i) {
            xqc_deload_ranked_task_t *task = &ranked[i];
            if (task->selected
                || (task->video_index == root.video_index
                    && task->chunk_index == root.chunk_index))
            {
                continue;
            }
            if (task->video_index < 0 || task->video_index >= VIDEO_SIZE) {
                continue;
            }
            xqc_video_ctx_t *video = player->videos[task->video_index];
            if (!video || task->chunk_index < 0
                || task->chunk_index >= video->chunk_count)
            {
                continue;
            }
            if (task->chunk_index != expected_next[task->video_index]) {
                continue;
            }
            if (best < 0
                || deload_ranked_task_better(task, &ranked[best]))
            {
                best = i;
            }
        }
        if (best < 0) break;

        xqc_deload_ranked_task_t *task = &ranked[best];
        task->selected = 1;

        xqc_request_state_t request;
        memset(&request, 0, sizeof(request));
        request.video_index = task->video_index;
        request.chunk_index = task->chunk_index;
        request.rep_index = -1;
        request.duration = deload_chunk_duration_s(player);
        request.play_prob = deload_chunk_play_prob(
            player, task->video_index, task->chunk_index,
            request.duration);
        deload_fill_inflight_state(
            player, player->videos[task->video_index], task->video_index,
            task->chunk_index, &request);
        if (deload_queue_push(queue, &request) < 0) break;
        LOGD("DeLoad",
             "trajectory_rank slot=%zu video=%d chunk=%d freq=%d/%d "
             "score=%d avg_rank=%.2f",
             queue->size - 1, task->video_index, task->chunk_index,
             task->appearances, path_count, task->rank_score,
             task->appearances > 0
                 ? (double)task->rank_sum / (double)task->appearances
                 : 0.0);
        expected_next[task->video_index] = task->chunk_index + 1;
    }

    int multi_video_paths = 0;
    int cancelled_tasks = 0;
    for (int s = 0; s < path_count; ++s) {
        int first_video = -1;
        int multiple = 0;
        for (int i = 0; i < paths[s].task_count; ++i) {
            int video_index = paths[s].tasks[i].video_index;
            if (first_video < 0) {
                first_video = video_index;
            } else if (video_index != first_video) {
                multiple = 1;
            }
        }
        if (multiple) multi_video_paths++;
        cancelled_tasks += paths[s].cancelled_tasks;
    }
    deload_log_trajectory_queue(
        queue, bandwidth_mbps, path_count,
        multi_video_paths, cancelled_tasks);
    return (int)queue->size;
}

int
xqc_deload_rebuild_request_queue(xqc_player_ctx_t *player)
{
    if (!player) return -1;

    xqc_request_queue_t *q = &player->request_queue;
    if (!q->data || q->capacity == 0) return -1;
    deload_queue_clear(q);

    int video_index = -1;
    int chunk_index = -1;
    double demand = 0.0;
    double sum = 0.0;
    int picked = xqc_deload_pick_video(
        player, &video_index, &chunk_index, &demand, &sum);
    if (picked <= 0) return picked;

    if (video_index < 0 || video_index >= VIDEO_SIZE) return 0;
    xqc_video_ctx_t *video = player->videos[video_index];
    if (!video || chunk_index < 0 || chunk_index >= video->chunk_count) {
        return 0;
    }

    double chunk_dur = deload_chunk_duration_s(player);
    xqc_request_state_t root;
    memset(&root, 0, sizeof(root));
    root.video_index = video_index;
    root.chunk_index = chunk_index;
    root.rep_index = -1;
    root.duration = chunk_dur;
    root.play_prob = deload_chunk_play_prob(
        player, video_index, chunk_index, chunk_dur);
    deload_fill_inflight_state(
        player, video, video_index, chunk_index, &root);

    int queued = deload_build_trajectory_request_queue(player, &root);
    if (queued < 0) return queued;

    LOGD("DeLoad",
         "selected video=%d chunk=%d demand=%.6f sum=%.6f queued=%d",
         video_index, chunk_index, demand, sum, queued);
    return queued;
}

int
xqc_preload_select_deload(xqc_player_ctx_t *player)
{
    if (!player) return -1;

    int n = xqc_deload_rebuild_request_queue(player);
    if (n < 0) return n;

    LOGD("DeLoad", "selected request size=%zu", player->request_queue.size);
    return n;
}
