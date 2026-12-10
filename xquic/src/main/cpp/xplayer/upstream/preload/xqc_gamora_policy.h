#ifndef XQC_GAMORA_POLICY_H
#define XQC_GAMORA_POLICY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XQC_GAMORA_POLICY_MAX_RATES 6
#define XQC_GAMORA_POLICY_MAX_CANDIDATES 10
#define XQC_GAMORA_POLICY_CANDIDATE_DIM 13
#define XQC_GAMORA_POLICY_GLOBAL_DIM 7

typedef struct xqc_gamora_policy_model_s xqc_gamora_policy_model_t;
typedef struct xqc_gamora_policy_executor_s xqc_gamora_policy_executor_t;

typedef struct xqc_gamora_policy_candidate_s {
    int video_index;
    int chunk_index;
    int priority;
    double play_prob;
    double buffered_time_s;
    double expected_start_s;
    int last_rep_index;
    double rep_chunk_mbits[XQC_GAMORA_POLICY_MAX_RATES];
} xqc_gamora_policy_candidate_t;

typedef struct xqc_gamora_policy_state_s {
    int current_video_index;
    double duration_s;
    double bandwidth_mbps;
    double latency_s;
    double packet_loss;
    double current_buffer_s;
    double total_buffer_s;
    double buffer_max_s;
    double min_play_probability;
    int queue_size;
    int rate_count;
    double rates_kbps[XQC_GAMORA_POLICY_MAX_RATES];
    int candidate_count;
    xqc_gamora_policy_candidate_t
        candidates[XQC_GAMORA_POLICY_MAX_CANDIDATES];
} xqc_gamora_policy_state_t;

typedef struct xqc_gamora_policy_decision_s {
    int candidate_index;
    int representation_index;
    int raw_candidate_index;
    int raw_representation_index;
    int adjusted;
    const char *reason;
    float raw_score;
} xqc_gamora_policy_decision_t;

typedef struct xqc_gamora_policy_result_s {
    uint64_t request_epoch;
    uint64_t request_sequence;
    int status;
    xqc_gamora_policy_state_t state;
    xqc_gamora_policy_decision_t decision;
    char reason[64];
    char error[192];
    uint64_t inference_us;
} xqc_gamora_policy_result_t;

typedef void (*xqc_gamora_policy_ready_pt)(void *opaque);

/* Loads fixed version-1 joint_cnn_fc_v3 actor weights. */
xqc_gamora_policy_model_t *
xqc_gamora_policy_load(const char *path, char *error, size_t error_capacity);

void xqc_gamora_policy_destroy(xqc_gamora_policy_model_t *model);

/* The returned strings are owned by model and remain valid until destroy. */
const char *
xqc_gamora_policy_checkpoint_sha256(const xqc_gamora_policy_model_t *model);

const char *
xqc_gamora_policy_export_sha256_hint(const xqc_gamora_policy_model_t *model);

int xqc_gamora_policy_validate_rates(
    const xqc_gamora_policy_model_t *model,
    const double *rates_kbps,
    int rate_count,
    char *error,
    size_t error_capacity);

/* Testable primitive: scores one 13-D candidate + 7-D global input. */
int xqc_gamora_policy_score_pair(
    const xqc_gamora_policy_model_t *model,
    const float candidate_features[XQC_GAMORA_POLICY_CANDIDATE_DIM],
    const float global_features[XQC_GAMORA_POLICY_GLOBAL_DIM],
    float *score);

/* Pure feature encoder used by the player and Python/C parity tests. */
int xqc_gamora_policy_encode_pair(
    const xqc_gamora_policy_state_t *state,
    int candidate_index,
    int representation_index,
    float candidate_features[XQC_GAMORA_POLICY_CANDIDATE_DIM],
    float global_features[XQC_GAMORA_POLICY_GLOBAL_DIM]);

/* Mirrors TorchPolicy.decide() followed by adjust_decision(). */
int xqc_gamora_policy_decide(
    const xqc_gamora_policy_model_t *model,
    const xqc_gamora_policy_state_t *state,
    xqc_gamora_policy_decision_t *decision,
    char *error,
    size_t error_capacity);

/*
 * Runs policy decisions on one persistent worker.  submit() and take() never
 * perform inference and are safe to call from the xquic owner loop.  Exactly
 * one job/result may be outstanding; callers validate request_epoch,
 * request_sequence, and the copied state before applying an action.
 */
xqc_gamora_policy_executor_t *
xqc_gamora_policy_executor_create(
    const xqc_gamora_policy_model_t *model,
    xqc_gamora_policy_ready_pt ready_callback,
    void *ready_opaque,
    char *error,
    size_t error_capacity);

void xqc_gamora_policy_executor_destroy(
    xqc_gamora_policy_executor_t *executor);

/* Returns 1 when accepted, 0 while another job/result is outstanding, -1 on
 * invalid input or after shutdown. */
int xqc_gamora_policy_executor_submit(
    xqc_gamora_policy_executor_t *executor,
    uint64_t request_epoch,
    uint64_t request_sequence,
    const xqc_gamora_policy_state_t *state);

/* Returns 1 with a result, 0 when no result is ready, or -1 on invalid input. */
int xqc_gamora_policy_executor_take(
    xqc_gamora_policy_executor_t *executor,
    xqc_gamora_policy_result_t *result);

#ifdef __cplusplus
}
#endif

#endif /* XQC_GAMORA_POLICY_H */
