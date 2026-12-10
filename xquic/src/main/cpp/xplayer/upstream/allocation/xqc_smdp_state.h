#ifndef XQC_SMDP_STATE_H
#define XQC_SMDP_STATE_H

#include "xqc_smdp_common.h"
#include "xplayer_types.h"

typedef struct xqc_inflight_s {
    int    valid;
    int    video_index;
    int    chunk_index;
    double duration_s;

    double total_bits;   /* FULL chunk size in bits */
    double remain_bits;  /* remaining to download in bits */
    double buffered_media_s;
    double frame_duration_s;
    double first_frame_bits;
    double first_frame_duration_s;
    /* Moment projection for chunk-0 startup state. */
    double first_frame_ready_prob;
    /* E[first-frame bits still needed | first frame is not ready]. */
    double first_frame_pending_bits;

    int    rep_index;
    double bitrate_mbps;
} xqc_inflight_t;

typedef struct xqc_smdp_state_s {
    int    k;
    int    curr_vidx;
    double wall_ts[VIDEO_SIZE];
    double played_ts[VIDEO_SIZE];
    double buffer_s[VIDEO_SIZE];
    int    last_rep_index[VIDEO_SIZE];
    int    layout_next_chunk[VIDEO_SIZE];

    xqc_inflight_t a[XQC_FIXED_K];
} xqc_smdp_state_t;

/* delta (apply + undo) */
typedef struct xqc_smdp_delta_s {
    int old_curr_vidx;

    int n_vid;
    int vid[VIDEO_SIZE];
    double old_wall[VIDEO_SIZE];
    double old_played[VIDEO_SIZE];
    double old_buf[VIDEO_SIZE];
    int    old_last_rep[VIDEO_SIZE];
    int    old_layout_next[VIDEO_SIZE];

    xqc_inflight_t old_a[XQC_FIXED_K];
} xqc_smdp_delta_t;

/* accessors (adapt to your project) */
int  xqc_get_curr_video_index(const xqc_player_ctx_t *player);
const xqc_switch_model_t* xqc_get_switch_model(const xqc_player_ctx_t *player, int vidx);

double xqc_get_buffer_remain_s_raw(const xqc_player_ctx_t *player, int vidx);
double xqc_get_buffer_remain_s(const xqc_player_ctx_t *player, int vidx);

double xqc_get_wall_ts_raw(const xqc_player_ctx_t *player, int vidx);
double xqc_get_played_ts_raw(const xqc_player_ctx_t *player, int vidx);

int    xqc_get_last_rep_index(const xqc_player_ctx_t *player, int vidx);

double xqc_get_inflight_remain_bits(const xqc_player_ctx_t *player, const xqc_video_ctx_t *vc);
double xqc_get_inflight_total_bits (const xqc_player_ctx_t *player, const xqc_video_ctx_t *vc);

double xqc_get_inflight_chunk_duration_s(const xqc_player_ctx_t *player, const xqc_video_ctx_t *vc);
double xqc_get_inflight_chunk_bitrate_mbps(const xqc_player_ctx_t *player, const xqc_video_ctx_t *vc);
int    xqc_smdp_clamp_k(int k);

double xqc_smdp_first_frame_ready_probability(const xqc_inflight_t *a);
void xqc_smdp_advance_first_frame(xqc_inflight_t *a,
                                  double progress_bits);

void xqc_delta_init(xqc_smdp_delta_t *d);
void xqc_delta_save_slots(xqc_smdp_delta_t *d, const xqc_smdp_state_t *s);
void xqc_delta_save_vid(xqc_smdp_delta_t *d, const xqc_smdp_state_t *s, int vid);

void xqc_smdp_undo_delta(xqc_smdp_state_t *s, xqc_smdp_delta_t *d);

/* Amphi direct request expansion: no request_queue is used inside SMDP. */
void xqc_smdp_fill_slot_for_video_delta(const xqc_player_ctx_t *player,
                                        xqc_smdp_state_t *s,
                                        int slot,
                                        int vid,
                                        const double B_slot_bps[XQC_FIXED_K],
                                        double B_total_bps,
                                        xqc_smdp_delta_t *d);

void xqc_smdp_fill_idle_slots_delta(const xqc_player_ctx_t *player,
                                    xqc_smdp_state_t *s,
                                    const double B_slot_bps[XQC_FIXED_K],
                                    double B_total_bps,
                                    xqc_smdp_delta_t *d);

/* init state */
void xqc_smdp_state_init_from_player(xqc_smdp_state_t *s,
                                     const xqc_player_ctx_t *player,
                                     double B_total_bps);

#endif /* XQC_SMDP_STATE_H */
