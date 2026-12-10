#ifndef XQC_ABR_UTIL_H
#define XQC_ABR_UTIL_H

#include "xqc_request_queue.h"
#include "xplayer_types.h"

#include <stddef.h>

#define XQC_ABR_START_DIST_DT_S 0.1

typedef struct xqc_abr_start_dist_s {
    double dt_s;
    int    n;
    double mean_s;
    double *pmf;
    double *prefix_prob;
    double *prefix_time;
} xqc_abr_start_dist_t;

int xqc_abr_clamp_rep_index(int rep_index, int rates_count);

/* Gamora keeps a stable six-action decision space. Other ABRs can enumerate
 * the video's local ladder directly and only convert at the request boundary. */
int xqc_abr_video_rep_count(const xqc_player_ctx_t *player,
                            int video_index);
int xqc_abr_action_to_video_rep(const xqc_player_ctx_t *player,
                                int video_index,
                                int action_index);
int xqc_abr_video_rep_to_action(const xqc_player_ctx_t *player,
                                int video_index,
                                int rep_index);
double xqc_abr_video_rep_bitrate_kbps(const xqc_player_ctx_t *player,
                                      int video_index,
                                      int rep_index);
double xqc_abr_video_action_bitrate_kbps(const xqc_player_ctx_t *player,
                                         int video_index,
                                         int action_index);
size_t xqc_abr_video_rep_chunk_bytes(const xqc_player_ctx_t *player,
                                     int video_index,
                                     int chunk_index,
                                     int rep_index,
                                     double chunk_duration_s);
size_t xqc_abr_video_action_chunk_bytes(const xqc_player_ctx_t *player,
                                        int video_index,
                                        int chunk_index,
                                        int action_index,
                                        double chunk_duration_s);
double xqc_abr_player_max_media_bitrate_mbps(
    const xqc_player_ctx_t *player,
    double fallback_mbps);
double xqc_abr_player_min_media_bitrate_mbps(
    const xqc_player_ctx_t *player,
    double fallback_mbps);
double xqc_abr_video_max_bitrate_mbps(const xqc_player_ctx_t *player,
                                      int video_index,
                                      double fallback_mbps);

size_t xqc_abr_estimate_chunk_bytes(double br_kbps, double chunk_duration_s);
size_t xqc_abr_estimate_first_frame_bytes(double br_kbps,
                                          double chunk_duration_s);
double xqc_abr_first_frame_duration_s(double chunk_duration_s);
double xqc_abr_first_frame_bits(double total_bits, double chunk_duration_s);
double xqc_abr_first_frame_duration_with_fps_s(double chunk_duration_s,
                                               double frame_rate);
double xqc_abr_first_frame_bits_with_fps(double total_bits,
                                         double chunk_duration_s,
                                         double frame_rate);
double xqc_abr_frame_visible_duration_s(double done_bits,
                                        double total_bits,
                                        double chunk_duration_s,
                                        double frame_duration_s,
                                        double first_frame_bits,
                                        double first_frame_duration_s);
double xqc_abr_chunk_visible_duration_s(double done_bits,
                                        double total_bits,
                                        double chunk_duration_s);
/* MPC lookahead is bounded by a fixed number of pending chunks. */
int xqc_abr_mpc_horizon_for_duration(double chunk_duration_s,
                                     int max_horizon);
/* Pending MPC decisions score the complete chunk. */
double xqc_abr_mpc_qoe_media_duration_s(double evaluated_media_s,
                                        double chunk_duration_s);
/* Include any inflight prefix followed by max_horizon pending decisions. */
int xqc_abr_mpc_queue_sim_len(const xqc_request_queue_t *q,
                              double chunk_duration_s,
                              int max_horizon);
/* Return the next chunk-local interval checkpoint. */
double xqc_abr_mpc_next_buffer_checkpoint_s(
    double downloaded_media_s,
    double chunk_duration_s,
    double *commit_buffer_s);
double xqc_abr_bits_for_visible_duration_s(double visible_duration_s,
                                           double total_bits,
                                           double chunk_duration_s,
                                           double first_frame_bits,
                                           double first_frame_duration_s);
size_t xqc_abr_estimate_first_frame_bytes_with_fps(double br_kbps,
                                                   double chunk_duration_s,
                                                   double frame_rate);
double xqc_abr_frame_rate_for_rep(const xqc_player_ctx_t *player,
                                  int rep_index);
double xqc_abr_frame_rate_for_video_action(const xqc_player_ctx_t *player,
                                           int video_index,
                                           int action_index);
double xqc_abr_frame_rate_for_request(const xqc_player_ctx_t *player,
                                      const xqc_request_state_t *req);
void xqc_abr_prepare_request_first_frame(const xqc_player_ctx_t *player,
                                         xqc_request_state_t *req);
void xqc_abr_prepare_request_queue_first_frame(const xqc_player_ctx_t *player,
                                               xqc_request_queue_t *q);

double xqc_abr_max_bitrate_mbps(const double *bitrates_kbps,
                                int rates_count,
                                double fallback_mbps);
double xqc_abr_bitrate_reward_mbps(double bitrate_mbps,
                                   double media_duration_s);
double xqc_abr_switch_penalty_mbps(double bitrate_delta_mbps);
double xqc_abr_vmaf_for_bitrate_mbps(double bitrate_mbps);
double xqc_abr_quality_for_rep(const double *bitrates_kbps,
                               int rates_count,
                               int rep_index);

int xqc_abr_request_queue_head_rep_index(const xqc_request_queue_t *q);
int xqc_abr_request_queue_local_rep_counts(
    const xqc_player_ctx_t *player,
    const xqc_request_queue_t *q,
    int request_count,
    int *rep_counts,
    int rep_counts_capacity);

void xqc_abr_start_dist_free(xqc_abr_start_dist_t *dist);
int xqc_abr_start_dist_init_point(xqc_abr_start_dist_t *dist,
                                  double time_s,
                                  double dt_s);
int xqc_abr_start_dist_append_leave(xqc_abr_start_dist_t *dist,
                                    const xqc_switch_model_t *model,
                                    double start_ts,
                                    double video_duration_s);
int xqc_abr_start_dist_finalize(xqc_abr_start_dist_t *dist);
double xqc_abr_start_dist_expected_rebuf_s(
    const xqc_abr_start_dist_t *dist,
    double threshold_s,
    double fallback_start_s);

#endif /* XQC_ABR_UTIL_H */
