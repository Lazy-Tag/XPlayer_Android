#include "xqc_gamora_policy.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define XQC_GAMORA_MAGIC_SIZE 8u
#define XQC_GAMORA_FORMAT_VERSION 1u
#define XQC_GAMORA_ENDIAN_MARKER 0x01020304u
#define XQC_GAMORA_HEADER_SIZE 184u
#define XQC_GAMORA_HIDDEN 64u
#define XQC_GAMORA_INPUT_DIM \
    (XQC_GAMORA_POLICY_CANDIDATE_DIM + XQC_GAMORA_POLICY_GLOBAL_DIM)
#define XQC_GAMORA_TENSOR_COUNT 20u
#define XQC_GAMORA_FLOAT_COUNT 119617u

enum {
    XQC_GAMORA_CONV1_WEIGHT = 0,
    XQC_GAMORA_CONV1_BIAS,
    XQC_GAMORA_CONV2_WEIGHT,
    XQC_GAMORA_CONV2_BIAS,
    XQC_GAMORA_FC0_WEIGHT,
    XQC_GAMORA_FC0_BIAS,
    XQC_GAMORA_FC2_WEIGHT,
    XQC_GAMORA_FC2_BIAS,
    XQC_GAMORA_FC4_WEIGHT,
    XQC_GAMORA_FC4_BIAS,
    XQC_GAMORA_FC6_WEIGHT,
    XQC_GAMORA_FC6_BIAS,
    XQC_GAMORA_FC8_WEIGHT,
    XQC_GAMORA_FC8_BIAS,
    XQC_GAMORA_FC10_WEIGHT,
    XQC_GAMORA_FC10_BIAS,
    XQC_GAMORA_FC12_WEIGHT,
    XQC_GAMORA_FC12_BIAS,
    XQC_GAMORA_FC14_WEIGHT,
    XQC_GAMORA_FC14_BIAS,
};

static const uint32_t xqc_gamora_expected_counts[XQC_GAMORA_TENSOR_COUNT] = {
    192, 64, 12288, 64, 81920, 64,
    4096, 64, 4096, 64, 4096, 64,
    4096, 64, 4096, 64, 4096, 64, 64, 1,
};

struct xqc_gamora_policy_model_s {
    float *weights;
    const float *tensor[XQC_GAMORA_TENSOR_COUNT];
    float rates_kbps[XQC_GAMORA_POLICY_MAX_RATES];
    char checkpoint_sha256[65];
    char export_hint[32];
};

struct xqc_gamora_policy_executor_s {
    const xqc_gamora_policy_model_t *model;
    pthread_mutex_t lock;
    pthread_cond_t job_cond;
    pthread_t worker;
    int stopping;
    int job_pending;
    int job_running;
    int result_ready;
    uint64_t job_request_epoch;
    uint64_t job_request_sequence;
    xqc_gamora_policy_state_t job_state;
    xqc_gamora_policy_result_t result;
    xqc_gamora_policy_ready_pt ready_callback;
    void *ready_opaque;
};

static void
xqc_gamora_error(char *error, size_t capacity, const char *message)
{
    if (!error || capacity == 0) return;
    snprintf(error, capacity, "%s", message ? message : "unknown error");
}

static uint32_t
xqc_gamora_read_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0]
           | ((uint32_t)bytes[1] << 8)
           | ((uint32_t)bytes[2] << 16)
           | ((uint32_t)bytes[3] << 24);
}

static float
xqc_gamora_read_float(const uint8_t *bytes)
{
    uint32_t bits = xqc_gamora_read_u32(bytes);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static uint32_t
xqc_gamora_crc32(const uint8_t *bytes, size_t length)
{
    uint32_t crc = UINT32_C(0xffffffff);
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & mask);
        }
    }
    return ~crc;
}

static void
xqc_gamora_hex(const uint8_t *bytes, size_t length, char *output)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < length; ++i) {
        output[i * 2] = hex[bytes[i] >> 4];
        output[i * 2 + 1] = hex[bytes[i] & 0x0f];
    }
    output[length * 2] = '\0';
}

static int
xqc_gamora_read_file(const char *path, uint8_t **output, size_t *length,
                     char *error, size_t error_capacity)
{
    FILE *file = NULL;
    uint8_t *bytes = NULL;
    long file_length;
    int result = -1;

    if (!path || !path[0] || !output || !length) {
        xqc_gamora_error(error, error_capacity, "missing model path");
        return -1;
    }
    file = fopen(path, "rb");
    if (!file) {
        if (error && error_capacity > 0) {
            snprintf(error, error_capacity, "open failed: %s", strerror(errno));
        }
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0 || (file_length = ftell(file)) < 0
        || fseek(file, 0, SEEK_SET) != 0) {
        xqc_gamora_error(error, error_capacity, "unable to size model file");
        goto out;
    }
    if ((uint64_t)file_length != (uint64_t)XQC_GAMORA_HEADER_SIZE
                                + (uint64_t)XQC_GAMORA_FLOAT_COUNT * 4u) {
        xqc_gamora_error(error, error_capacity, "unexpected model file size");
        goto out;
    }
    bytes = (uint8_t *)malloc((size_t)file_length);
    if (!bytes) {
        xqc_gamora_error(error, error_capacity, "model allocation failed");
        goto out;
    }
    if (fread(bytes, 1, (size_t)file_length, file) != (size_t)file_length) {
        xqc_gamora_error(error, error_capacity, "short model read");
        goto out;
    }
    *output = bytes;
    *length = (size_t)file_length;
    bytes = NULL;
    result = 0;

out:
    free(bytes);
    fclose(file);
    return result;
}

xqc_gamora_policy_model_t *
xqc_gamora_policy_load(const char *path, char *error, size_t error_capacity)
{
    static const uint8_t magic[XQC_GAMORA_MAGIC_SIZE] = {
        'X', 'G', 'A', 'M', 'R', '0', '1', 0,
    };
    uint8_t *file = NULL;
    size_t file_length = 0;
    xqc_gamora_policy_model_t *model = NULL;

    if (xqc_gamora_read_file(path, &file, &file_length,
                             error, error_capacity) < 0) {
        return NULL;
    }
    if (memcmp(file, magic, sizeof(magic)) != 0
        || xqc_gamora_read_u32(file + 8) != XQC_GAMORA_FORMAT_VERSION
        || xqc_gamora_read_u32(file + 12) != XQC_GAMORA_HEADER_SIZE
        || xqc_gamora_read_u32(file + 16) != XQC_GAMORA_ENDIAN_MARKER
        || xqc_gamora_read_u32(file + 20) != XQC_GAMORA_POLICY_CANDIDATE_DIM
        || xqc_gamora_read_u32(file + 24) != XQC_GAMORA_POLICY_GLOBAL_DIM
        || xqc_gamora_read_u32(file + 28) != XQC_GAMORA_HIDDEN
        || xqc_gamora_read_u32(file + 32) != XQC_GAMORA_POLICY_MAX_RATES
        || xqc_gamora_read_u32(file + 36) != XQC_GAMORA_TENSOR_COUNT
        || xqc_gamora_read_u32(file + 40) != XQC_GAMORA_FLOAT_COUNT) {
        xqc_gamora_error(error, error_capacity, "unsupported model header");
        goto fail;
    }
    for (size_t i = 0; i < XQC_GAMORA_TENSOR_COUNT; ++i) {
        if (xqc_gamora_read_u32(file + 104 + i * 4)
            != xqc_gamora_expected_counts[i]) {
            xqc_gamora_error(error, error_capacity,
                             "actor tensor shape mismatch");
            goto fail;
        }
    }
    uint32_t expected_crc = xqc_gamora_read_u32(file + 44);
    uint32_t actual_crc = xqc_gamora_crc32(
        file + XQC_GAMORA_HEADER_SIZE,
        file_length - XQC_GAMORA_HEADER_SIZE);
    if (actual_crc != expected_crc) {
        xqc_gamora_error(error, error_capacity, "actor payload CRC mismatch");
        goto fail;
    }

    model = (xqc_gamora_policy_model_t *)calloc(1, sizeof(*model));
    if (!model) {
        xqc_gamora_error(error, error_capacity, "model allocation failed");
        goto fail;
    }
    model->weights = (float *)malloc(
        (size_t)XQC_GAMORA_FLOAT_COUNT * sizeof(*model->weights));
    if (!model->weights) {
        xqc_gamora_error(error, error_capacity, "weight allocation failed");
        goto fail;
    }
    for (size_t i = 0; i < XQC_GAMORA_FLOAT_COUNT; ++i) {
        float value = xqc_gamora_read_float(
            file + XQC_GAMORA_HEADER_SIZE + i * 4);
        if (!isfinite(value)) {
            xqc_gamora_error(error, error_capacity,
                             "actor payload contains non-finite weight");
            goto fail;
        }
        model->weights[i] = value;
    }
    size_t offset = 0;
    for (size_t i = 0; i < XQC_GAMORA_TENSOR_COUNT; ++i) {
        model->tensor[i] = model->weights + offset;
        offset += xqc_gamora_expected_counts[i];
    }
    for (size_t i = 0; i < XQC_GAMORA_POLICY_MAX_RATES; ++i) {
        float rate = xqc_gamora_read_float(file + 80 + i * 4);
        if (!isfinite(rate) || !(rate > 0.0f)) {
            xqc_gamora_error(error, error_capacity,
                             "invalid training representation ladder");
            goto fail;
        }
        model->rates_kbps[i] = rate;
    }
    xqc_gamora_hex(file + 48, 32, model->checkpoint_sha256);
    snprintf(model->export_hint, sizeof(model->export_hint),
             "crc32:%08x", actual_crc);
    free(file);
    if (error && error_capacity > 0) error[0] = '\0';
    return model;

fail:
    free(file);
    xqc_gamora_policy_destroy(model);
    return NULL;
}

void
xqc_gamora_policy_destroy(xqc_gamora_policy_model_t *model)
{
    if (!model) return;
    free(model->weights);
    memset(model, 0, sizeof(*model));
    free(model);
}

const char *
xqc_gamora_policy_checkpoint_sha256(const xqc_gamora_policy_model_t *model)
{
    return model ? model->checkpoint_sha256 : NULL;
}

const char *
xqc_gamora_policy_export_sha256_hint(const xqc_gamora_policy_model_t *model)
{
    return model ? model->export_hint : NULL;
}

int
xqc_gamora_policy_validate_rates(const xqc_gamora_policy_model_t *model,
                                 const double *rates_kbps, int rate_count,
                                 char *error, size_t error_capacity)
{
    if (!model || !rates_kbps
        || rate_count != XQC_GAMORA_POLICY_MAX_RATES) {
        xqc_gamora_error(error, error_capacity,
                         "Gamora requires the six-rate training ladder");
        return -1;
    }
    for (int i = 0; i < rate_count; ++i) {
        double runtime = rates_kbps[i];
        double trained = model->rates_kbps[i];
        if (!isfinite(runtime) || fabs(runtime - trained) > 0.5) {
            if (error && error_capacity > 0) {
                snprintf(error, error_capacity,
                         "rate[%d] mismatch: runtime=%.3f trained=%.3f",
                         i, runtime, trained);
            }
            return -1;
        }
    }
    if (error && error_capacity > 0) error[0] = '\0';
    return 0;
}

static float
xqc_gamora_relu(float value)
{
    return value > 0.0f ? value : 0.0f;
}

int
xqc_gamora_policy_score_pair(
    const xqc_gamora_policy_model_t *model,
    const float candidate_features[XQC_GAMORA_POLICY_CANDIDATE_DIM],
    const float global_features[XQC_GAMORA_POLICY_GLOBAL_DIM],
    float *score)
{
    float input[XQC_GAMORA_INPUT_DIM];
    float conv1[XQC_GAMORA_HIDDEN * XQC_GAMORA_INPUT_DIM];
    float conv2[XQC_GAMORA_HIDDEN * XQC_GAMORA_INPUT_DIM];
    float hidden_a[XQC_GAMORA_HIDDEN];
    float hidden_b[XQC_GAMORA_HIDDEN];

    if (!model || !candidate_features || !global_features || !score) return -1;
    memcpy(input, candidate_features,
           XQC_GAMORA_POLICY_CANDIDATE_DIM * sizeof(float));
    memcpy(input + XQC_GAMORA_POLICY_CANDIDATE_DIM, global_features,
           XQC_GAMORA_POLICY_GLOBAL_DIM * sizeof(float));
    for (size_t i = 0; i < XQC_GAMORA_INPUT_DIM; ++i) {
        if (!isfinite(input[i])) return -1;
    }

    const float *conv1_w = model->tensor[XQC_GAMORA_CONV1_WEIGHT];
    const float *conv1_b = model->tensor[XQC_GAMORA_CONV1_BIAS];
    for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
        for (size_t pos = 0; pos < XQC_GAMORA_INPUT_DIM; ++pos) {
            float sum = conv1_b[out];
            for (size_t kernel = 0; kernel < 3; ++kernel) {
                int input_pos = (int)pos + (int)kernel - 1;
                if (input_pos >= 0 && input_pos < XQC_GAMORA_INPUT_DIM) {
                    sum += conv1_w[out * 3 + kernel] * input[input_pos];
                }
            }
            conv1[out * XQC_GAMORA_INPUT_DIM + pos] = xqc_gamora_relu(sum);
        }
    }

    const float *conv2_w = model->tensor[XQC_GAMORA_CONV2_WEIGHT];
    const float *conv2_b = model->tensor[XQC_GAMORA_CONV2_BIAS];
    for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
        for (size_t pos = 0; pos < XQC_GAMORA_INPUT_DIM; ++pos) {
            float sum = conv2_b[out];
            for (size_t in = 0; in < XQC_GAMORA_HIDDEN; ++in) {
                for (size_t kernel = 0; kernel < 3; ++kernel) {
                    int input_pos = (int)pos + (int)kernel - 1;
                    if (input_pos >= 0 && input_pos < XQC_GAMORA_INPUT_DIM) {
                        size_t weight_index = (out * XQC_GAMORA_HIDDEN + in) * 3
                                              + kernel;
                        sum += conv2_w[weight_index]
                               * conv1[in * XQC_GAMORA_INPUT_DIM + input_pos];
                    }
                }
            }
            conv2[out * XQC_GAMORA_INPUT_DIM + pos] = xqc_gamora_relu(sum);
        }
    }

    const float *fc_w = model->tensor[XQC_GAMORA_FC0_WEIGHT];
    const float *fc_b = model->tensor[XQC_GAMORA_FC0_BIAS];
    for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
        float sum = fc_b[out];
        for (size_t in = 0;
             in < XQC_GAMORA_HIDDEN * XQC_GAMORA_INPUT_DIM; ++in) {
            sum += fc_w[out * XQC_GAMORA_HIDDEN * XQC_GAMORA_INPUT_DIM + in]
                   * conv2[in];
        }
        hidden_a[out] = xqc_gamora_relu(sum);
    }

    const int hidden_weight_indices[] = {
        XQC_GAMORA_FC2_WEIGHT, XQC_GAMORA_FC4_WEIGHT,
        XQC_GAMORA_FC6_WEIGHT, XQC_GAMORA_FC8_WEIGHT,
        XQC_GAMORA_FC10_WEIGHT, XQC_GAMORA_FC12_WEIGHT,
    };
    const int hidden_bias_indices[] = {
        XQC_GAMORA_FC2_BIAS, XQC_GAMORA_FC4_BIAS,
        XQC_GAMORA_FC6_BIAS, XQC_GAMORA_FC8_BIAS,
        XQC_GAMORA_FC10_BIAS, XQC_GAMORA_FC12_BIAS,
    };
    float *source = hidden_a;
    float *destination = hidden_b;
    for (size_t layer = 0;
         layer < sizeof(hidden_weight_indices) / sizeof(hidden_weight_indices[0]);
         ++layer) {
        fc_w = model->tensor[hidden_weight_indices[layer]];
        fc_b = model->tensor[hidden_bias_indices[layer]];
        for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
            float sum = fc_b[out];
            for (size_t in = 0; in < XQC_GAMORA_HIDDEN; ++in) {
                sum += fc_w[out * XQC_GAMORA_HIDDEN + in] * source[in];
            }
            destination[out] = xqc_gamora_relu(sum);
        }
        float *swap = source;
        source = destination;
        destination = swap;
    }

    float result = model->tensor[XQC_GAMORA_FC14_BIAS][0];
    fc_w = model->tensor[XQC_GAMORA_FC14_WEIGHT];
    for (size_t i = 0; i < XQC_GAMORA_HIDDEN; ++i) {
        result += fc_w[i] * source[i];
    }
    if (!isfinite(result)) return -1;
    *score = result;
    return 0;
}

static double
xqc_gamora_finite(double value, double fallback)
{
    return isfinite(value) ? value : fallback;
}

static double
xqc_gamora_clamp(double value, double minimum, double maximum)
{
    return fmax(minimum, fmin(maximum, value));
}

static int
xqc_gamora_clamp_int(int value, int minimum, int maximum)
{
    if (value < minimum) return minimum;
    if (value > maximum) return maximum;
    return value;
}

static void
xqc_gamora_features(const xqc_gamora_policy_state_t *state,
                    const xqc_gamora_policy_candidate_t *candidate,
                    int representation,
                    float output[XQC_GAMORA_POLICY_CANDIDATE_DIM])
{
    double duration = fmax(1e-6, xqc_gamora_finite(state->duration_s, 1.0));
    double bandwidth = fmax(
        0.01, xqc_gamora_finite(state->bandwidth_mbps, 0.01));
    double play_probability = xqc_gamora_clamp(
        xqc_gamora_finite(candidate->play_prob, 1.0), 0.0, 1.0);
    double buffer = fmax(
        0.0, xqc_gamora_finite(candidate->buffered_time_s, 0.0));
    double latency = fmax(0.0, xqc_gamora_finite(state->latency_s, 0.0));
    double packet_loss = xqc_gamora_clamp(
        xqc_gamora_finite(state->packet_loss, 0.0), 0.0, 1.0);
    int rep = xqc_gamora_clamp_int(representation, 0, state->rate_count - 1);
    double selected_rep = (double)rep / (double)(state->rate_count > 1
                                                  ? state->rate_count - 1 : 1);
    double chunk_mbit = fmax(
        0.0, xqc_gamora_finite(candidate->rep_chunk_mbits[rep], 0.0));
    if (!(chunk_mbit > 0.0)) {
        chunk_mbit = fmax(0.0, state->rates_kbps[rep]) * duration / 1000.0;
    }
    double download_time = chunk_mbit > 0.0 ? chunk_mbit / bandwidth : 0.0;
    const double values[XQC_GAMORA_POLICY_CANDIDATE_DIM] = {
        ((double)candidate->video_index - state->current_video_index) / 10.0,
        (double)candidate->chunk_index / 20.0,
        play_probability,
        buffer / duration / 10.0,
        (double)candidate->last_rep_index / 16.0,
        log(bandwidth),
        (double)state->queue_size / 10.0,
        fmin(latency, 5.0) / 5.0,
        packet_loss,
        (double)candidate->priority / 10.0,
        log1p(chunk_mbit),
        download_time / duration / 10.0,
        selected_rep,
    };
    for (size_t i = 0; i < XQC_GAMORA_POLICY_CANDIDATE_DIM; ++i) {
        output[i] = (float)values[i];
    }
}

static void
xqc_gamora_global_features(
    const xqc_gamora_policy_state_t *state,
    float output[XQC_GAMORA_POLICY_GLOBAL_DIM])
{
    double bandwidth = fmax(
        0.01, xqc_gamora_finite(state->bandwidth_mbps, 0.01));
    double duration = fmax(1e-6, xqc_gamora_finite(state->duration_s, 1.0));
    double latency = fmax(0.0, xqc_gamora_finite(state->latency_s, 0.0));
    double packet_loss = xqc_gamora_clamp(
        xqc_gamora_finite(state->packet_loss, 0.0), 0.0, 1.0);
    double total_buffer = fmax(
        0.0, xqc_gamora_finite(state->total_buffer_s, 0.0));
    double buffer_max = fmax(
        1e-6, xqc_gamora_finite(state->buffer_max_s, duration));
    const double values[XQC_GAMORA_POLICY_GLOBAL_DIM] = {
        log(bandwidth),
        duration / 10.0,
        (double)state->current_video_index / 100.0,
        (double)state->queue_size / 10.0,
        fmin(latency, 5.0) / 5.0,
        packet_loss,
        total_buffer / buffer_max,
    };
    for (size_t i = 0; i < XQC_GAMORA_POLICY_GLOBAL_DIM; ++i) {
        output[i] = (float)values[i];
    }
}

int
xqc_gamora_policy_encode_pair(
    const xqc_gamora_policy_state_t *state,
    int candidate_index,
    int representation_index,
    float candidate_features[XQC_GAMORA_POLICY_CANDIDATE_DIM],
    float global_features[XQC_GAMORA_POLICY_GLOBAL_DIM])
{
    if (!state || !candidate_features || !global_features
        || state->candidate_count <= 0
        || candidate_index < 0 || candidate_index >= state->candidate_count
        || state->rate_count <= 0
        || representation_index < 0
        || representation_index >= state->rate_count) {
        return -1;
    }
    xqc_gamora_features(state, &state->candidates[candidate_index],
                        representation_index, candidate_features);
    xqc_gamora_global_features(state, global_features);
    return 0;
}

static double
xqc_gamora_download_time(const xqc_gamora_policy_state_t *state,
                         const xqc_gamora_policy_candidate_t *candidate,
                         int representation)
{
    int rep = xqc_gamora_clamp_int(representation, 0, state->rate_count - 1);
    double duration = fmax(1e-6, xqc_gamora_finite(state->duration_s, 1.0));
    double bandwidth = fmax(
        0.01, xqc_gamora_finite(state->bandwidth_mbps, 0.01));
    double size = fmax(
        0.0, xqc_gamora_finite(candidate->rep_chunk_mbits[rep], 0.0));
    if (size > 0.0) return fmax(1e-6, size / bandwidth);
    return fmax(1e-6, state->rates_kbps[rep] * duration / 1000.0 / bandwidth);
}

static double
xqc_gamora_queue_budget(const xqc_gamora_policy_state_t *state, int priority)
{
    double duration = fmax(1e-6, xqc_gamora_finite(state->duration_s, 1.0));
    double buffer_max = xqc_gamora_finite(
        state->buffer_max_s, duration * state->candidate_count);
    if (!(buffer_max > 0.0)) buffer_max = duration * state->candidate_count;
    double total = 0.0;
    for (int i = 0; i < state->candidate_count; ++i) {
        int value = state->candidates[i].priority;
        if (value < 0) value = 0;
        total += 1.0 / (1.0 + (double)value);
    }
    if (!(total > 0.0)) return buffer_max;
    if (priority < 0) priority = 0;
    double budget = buffer_max / (1.0 + (double)priority) / total;
    return fmax(duration, budget);
}

static int
xqc_gamora_candidate_eligible(const xqc_gamora_policy_state_t *state,
                              int candidate_index, const char **reason)
{
    const xqc_gamora_policy_candidate_t *candidate =
        &state->candidates[candidate_index];
    double probability = xqc_gamora_clamp(
        xqc_gamora_finite(candidate->play_prob, 1.0), 0.0, 1.0);
    double minimum = xqc_gamora_clamp(
        xqc_gamora_finite(state->min_play_probability, 0.25), 0.0, 1.0);
    if (probability + 1e-12 < minimum) {
        if (reason) *reason = "low-prob";
        return 0;
    }
    double buffer = fmax(
        0.0, xqc_gamora_finite(candidate->buffered_time_s, 0.0));
    if (buffer >= xqc_gamora_queue_budget(state, candidate->priority) - 1e-12) {
        if (reason) *reason = "budget";
        return 0;
    }
    if (reason) *reason = "eligible";
    return 1;
}

static int
xqc_gamora_best_abm(const xqc_gamora_policy_state_t *state,
                    int representation)
{
    int best = -1;
    double best_score = -1e30;
    for (int i = 0; i < state->candidate_count; ++i) {
        const xqc_gamora_policy_candidate_t *candidate = &state->candidates[i];
        if (!xqc_gamora_candidate_eligible(state, i, NULL)) continue;
        double probability = xqc_gamora_clamp(
            xqc_gamora_finite(candidate->play_prob, 1.0), 0.0, 1.0);
        double buffer = fmax(
            0.0, xqc_gamora_finite(candidate->buffered_time_s, 0.0));
        double expected_start = fmax(
            0.0, xqc_gamora_finite(candidate->expected_start_s, 0.0));
        double slack = expected_start + buffer
                       - xqc_gamora_download_time(state, candidate,
                                                  representation);
        double urgency = 1.0 / (1.0 + fmax(0.0, slack));
        int priority = candidate->priority < 0 ? 0 : candidate->priority;
        double locality = 1.0 / (1.0 + (double)priority);
        double score = 4.0 * probability + 2.0 * urgency + locality
                       - 0.10 * priority;
        if (candidate->video_index == state->current_video_index) score += 0.50;
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    return best;
}

/*
 * Scores candidate-major, representation-minor pairs together.  Each tensor
 * uses [feature][pair] layout, so the innermost loop is independent pairs:
 * weights stay hot and Clang can vectorize without reassociating any
 * individual logit's reduction.  This is still the same naive Conv/Linear
 * computation as score_pair(), just batched for the Android owner loop.
 */
static int
xqc_gamora_policy_score_state(const xqc_gamora_policy_model_t *model,
                              const xqc_gamora_policy_state_t *state,
                              float *scores)
{
    int pair_count = state->candidate_count * state->rate_count;
    const size_t input_count = XQC_GAMORA_INPUT_DIM * (size_t)pair_count;
    const size_t conv_count = XQC_GAMORA_HIDDEN
                              * XQC_GAMORA_INPUT_DIM
                              * (size_t)pair_count;
    const size_t hidden_count = XQC_GAMORA_HIDDEN * (size_t)pair_count;
    const size_t workspace_count = input_count + conv_count * 2
                                   + hidden_count * 2;
    float *workspace = (float *)malloc(workspace_count * sizeof(float));
    if (!workspace) return -1;
    float *input = workspace;
    float *conv1 = input + input_count;
    float *conv2 = conv1 + conv_count;
    float *hidden_a = conv2 + conv_count;
    float *hidden_b = hidden_a + hidden_count;

    float global[XQC_GAMORA_POLICY_GLOBAL_DIM];
    xqc_gamora_global_features(state, global);
    int pair = 0;
    for (int candidate = 0; candidate < state->candidate_count; ++candidate) {
        for (int rep = 0; rep < state->rate_count; ++rep, ++pair) {
            float features[XQC_GAMORA_POLICY_CANDIDATE_DIM];
            xqc_gamora_features(state, &state->candidates[candidate],
                                rep, features);
            for (size_t feature = 0;
                 feature < XQC_GAMORA_POLICY_CANDIDATE_DIM; ++feature) {
                input[feature * (size_t)pair_count + (size_t)pair] =
                    features[feature];
            }
            for (size_t feature = 0;
                 feature < XQC_GAMORA_POLICY_GLOBAL_DIM; ++feature) {
                input[(XQC_GAMORA_POLICY_CANDIDATE_DIM + feature)
                      * (size_t)pair_count + (size_t)pair] = global[feature];
            }
        }
    }

    const float *conv1_w = model->tensor[XQC_GAMORA_CONV1_WEIGHT];
    const float *conv1_b = model->tensor[XQC_GAMORA_CONV1_BIAS];
    for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
        for (size_t pos = 0; pos < XQC_GAMORA_INPUT_DIM; ++pos) {
            float *destination = conv1
                + (out * XQC_GAMORA_INPUT_DIM + pos) * (size_t)pair_count;
            for (int p = 0; p < pair_count; ++p) destination[p] = conv1_b[out];
            for (size_t kernel = 0; kernel < 3; ++kernel) {
                int input_pos = (int)pos + (int)kernel - 1;
                if (input_pos < 0 || input_pos >= XQC_GAMORA_INPUT_DIM) continue;
                float weight = conv1_w[out * 3 + kernel];
                const float *source = input + (size_t)input_pos * pair_count;
                for (int p = 0; p < pair_count; ++p) {
                    destination[p] += weight * source[p];
                }
            }
            for (int p = 0; p < pair_count; ++p) {
                destination[p] = xqc_gamora_relu(destination[p]);
            }
        }
    }

    const float *conv2_w = model->tensor[XQC_GAMORA_CONV2_WEIGHT];
    const float *conv2_b = model->tensor[XQC_GAMORA_CONV2_BIAS];
    for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
        for (size_t pos = 0; pos < XQC_GAMORA_INPUT_DIM; ++pos) {
            float *destination = conv2
                + (out * XQC_GAMORA_INPUT_DIM + pos) * (size_t)pair_count;
            for (int p = 0; p < pair_count; ++p) destination[p] = conv2_b[out];
            for (size_t in = 0; in < XQC_GAMORA_HIDDEN; ++in) {
                for (size_t kernel = 0; kernel < 3; ++kernel) {
                    int input_pos = (int)pos + (int)kernel - 1;
                    if (input_pos < 0 || input_pos >= XQC_GAMORA_INPUT_DIM) {
                        continue;
                    }
                    float weight = conv2_w[
                        (out * XQC_GAMORA_HIDDEN + in) * 3 + kernel];
                    const float *source = conv1
                        + (in * XQC_GAMORA_INPUT_DIM + (size_t)input_pos)
                          * (size_t)pair_count;
                    for (int p = 0; p < pair_count; ++p) {
                        destination[p] += weight * source[p];
                    }
                }
            }
            for (int p = 0; p < pair_count; ++p) {
                destination[p] = xqc_gamora_relu(destination[p]);
            }
        }
    }

    const float *fc_w = model->tensor[XQC_GAMORA_FC0_WEIGHT];
    const float *fc_b = model->tensor[XQC_GAMORA_FC0_BIAS];
    for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
        float *destination = hidden_a + out * (size_t)pair_count;
        for (int p = 0; p < pair_count; ++p) destination[p] = fc_b[out];
        for (size_t in = 0;
             in < XQC_GAMORA_HIDDEN * XQC_GAMORA_INPUT_DIM; ++in) {
            float weight = fc_w[
                out * XQC_GAMORA_HIDDEN * XQC_GAMORA_INPUT_DIM + in];
            const float *source = conv2 + in * (size_t)pair_count;
            for (int p = 0; p < pair_count; ++p) {
                destination[p] += weight * source[p];
            }
        }
        for (int p = 0; p < pair_count; ++p) {
            destination[p] = xqc_gamora_relu(destination[p]);
        }
    }

    const int hidden_weight_indices[] = {
        XQC_GAMORA_FC2_WEIGHT, XQC_GAMORA_FC4_WEIGHT,
        XQC_GAMORA_FC6_WEIGHT, XQC_GAMORA_FC8_WEIGHT,
        XQC_GAMORA_FC10_WEIGHT, XQC_GAMORA_FC12_WEIGHT,
    };
    const int hidden_bias_indices[] = {
        XQC_GAMORA_FC2_BIAS, XQC_GAMORA_FC4_BIAS,
        XQC_GAMORA_FC6_BIAS, XQC_GAMORA_FC8_BIAS,
        XQC_GAMORA_FC10_BIAS, XQC_GAMORA_FC12_BIAS,
    };
    float *source_hidden = hidden_a;
    float *destination_hidden = hidden_b;
    for (size_t layer = 0;
         layer < sizeof(hidden_weight_indices) / sizeof(hidden_weight_indices[0]);
         ++layer) {
        fc_w = model->tensor[hidden_weight_indices[layer]];
        fc_b = model->tensor[hidden_bias_indices[layer]];
        for (size_t out = 0; out < XQC_GAMORA_HIDDEN; ++out) {
            float *destination = destination_hidden + out * (size_t)pair_count;
            for (int p = 0; p < pair_count; ++p) destination[p] = fc_b[out];
            for (size_t in = 0; in < XQC_GAMORA_HIDDEN; ++in) {
                float weight = fc_w[out * XQC_GAMORA_HIDDEN + in];
                const float *source = source_hidden + in * (size_t)pair_count;
                for (int p = 0; p < pair_count; ++p) {
                    destination[p] += weight * source[p];
                }
            }
            for (int p = 0; p < pair_count; ++p) {
                destination[p] = xqc_gamora_relu(destination[p]);
            }
        }
        float *swap = source_hidden;
        source_hidden = destination_hidden;
        destination_hidden = swap;
    }

    fc_w = model->tensor[XQC_GAMORA_FC14_WEIGHT];
    for (int p = 0; p < pair_count; ++p) {
        scores[p] = model->tensor[XQC_GAMORA_FC14_BIAS][0];
    }
    for (size_t in = 0; in < XQC_GAMORA_HIDDEN; ++in) {
        float weight = fc_w[in];
        const float *source = source_hidden + in * (size_t)pair_count;
        for (int p = 0; p < pair_count; ++p) scores[p] += weight * source[p];
    }
    for (int p = 0; p < pair_count; ++p) {
        if (!isfinite(scores[p])) {
            free(workspace);
            return -1;
        }
    }
    free(workspace);
    return 0;
}

int
xqc_gamora_policy_decide(const xqc_gamora_policy_model_t *model,
                         const xqc_gamora_policy_state_t *state,
                         xqc_gamora_policy_decision_t *decision,
                         char *error, size_t error_capacity)
{
    float scores[XQC_GAMORA_POLICY_MAX_CANDIDATES
                 * XQC_GAMORA_POLICY_MAX_RATES];
    float best_score = -INFINITY;
    int raw_candidate = -1;
    int raw_rep = -1;

    if (!model || !state || !decision || state->candidate_count <= 0
        || state->candidate_count > XQC_GAMORA_POLICY_MAX_CANDIDATES
        || state->rate_count <= 0
        || state->rate_count > XQC_GAMORA_POLICY_MAX_RATES) {
        xqc_gamora_error(error, error_capacity, "invalid policy state");
        return -1;
    }
    if (xqc_gamora_policy_validate_rates(model, state->rates_kbps,
                                         state->rate_count, error,
                                         error_capacity) < 0) {
        return -1;
    }
    if (xqc_gamora_policy_score_state(model, state, scores) < 0) {
        xqc_gamora_error(error, error_capacity,
                         "actor inference produced invalid output");
        return -1;
    }
    for (int candidate = 0; candidate < state->candidate_count; ++candidate) {
        for (int rep = 0; rep < state->rate_count; ++rep) {
            float score = scores[candidate * state->rate_count + rep];
            /* Strict comparison preserves torch.argmax's first-index tie rule. */
            if (raw_candidate < 0 || score > best_score) {
                best_score = score;
                raw_candidate = candidate;
                raw_rep = rep;
            }
        }
    }

    int candidate = raw_candidate;
    int representation = raw_rep;
    double bandwidth_limit = fmax(
        10.0, xqc_gamora_finite(state->bandwidth_mbps, 0.01) * 1000.0)
        * 0.90;
    int safe_rep = 0;
    for (int rep = 0; rep < state->rate_count; ++rep) {
        if (state->rates_kbps[rep] <= bandwidth_limit) safe_rep = rep;
    }
    if (representation > safe_rep) representation = safe_rep;
    const char *reason = "policy";

    int current_candidate = -1;
    for (int i = 0; i < state->candidate_count; ++i) {
        if (state->candidates[i].video_index == state->current_video_index
            && xqc_gamora_candidate_eligible(state, i, NULL)) {
            current_candidate = i;
            break;
        }
    }
    if (current_candidate >= 0
        && state->candidates[candidate].video_index
           != state->current_video_index
        && xqc_gamora_download_time(state, &state->candidates[candidate],
                                    representation)
           > fmax(0.0, xqc_gamora_finite(state->current_buffer_s, 0.0))
             + 1e-12) {
        candidate = current_candidate;
        reason = "current-buffer";
    }

    const char *filter_reason = NULL;
    if (!xqc_gamora_candidate_eligible(state, candidate, &filter_reason)) {
        int fallback = xqc_gamora_best_abm(state, representation);
        if (fallback >= 0) {
            candidate = fallback;
            reason = "abm-best";
        } else {
            candidate = raw_candidate;
            reason = filter_reason && strcmp(filter_reason, "budget") == 0
                ? "no-eligible-budget" : "no-eligible-low-prob";
        }
    }
    if (state->candidates[candidate].video_index == 0
        && state->candidates[candidate].chunk_index == 0
        && representation != 0) {
        representation = 0;
        reason = "initial-chunk";
    }

    memset(decision, 0, sizeof(*decision));
    decision->candidate_index = candidate;
    decision->representation_index = representation;
    decision->raw_candidate_index = raw_candidate;
    decision->raw_representation_index = raw_rep;
    decision->adjusted = candidate != raw_candidate || representation != raw_rep;
    decision->reason = decision->adjusted ? reason : "policy";
    decision->raw_score = best_score;
    if (error && error_capacity > 0) error[0] = '\0';
    return 0;
}

static uint64_t
xqc_gamora_monotonic_usec(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000)
           + (uint64_t)now.tv_nsec / UINT64_C(1000);
}

static void *
xqc_gamora_policy_executor_worker(void *opaque)
{
    xqc_gamora_policy_executor_t *executor =
        (xqc_gamora_policy_executor_t *)opaque;

    pthread_mutex_lock(&executor->lock);
    for (;;) {
        while (!executor->stopping && !executor->job_pending) {
            pthread_cond_wait(&executor->job_cond, &executor->lock);
        }
        if (executor->stopping) break;

        xqc_gamora_policy_state_t state = executor->job_state;
        uint64_t request_epoch = executor->job_request_epoch;
        uint64_t request_sequence = executor->job_request_sequence;
        executor->job_pending = 0;
        executor->job_running = 1;
        pthread_mutex_unlock(&executor->lock);

        xqc_gamora_policy_decision_t decision;
        char inference_error[192] = {0};
        uint64_t started_us = xqc_gamora_monotonic_usec();
        int status = xqc_gamora_policy_decide(
            executor->model, &state, &decision, inference_error,
            sizeof(inference_error));
        uint64_t finished_us = xqc_gamora_monotonic_usec();
        uint64_t inference_us = finished_us >= started_us
            ? finished_us - started_us : 0;

        pthread_mutex_lock(&executor->lock);
        executor->job_running = 0;
        xqc_gamora_policy_ready_pt ready_callback = NULL;
        void *ready_opaque = NULL;
        if (!executor->stopping) {
            memset(&executor->result, 0, sizeof(executor->result));
            executor->result.request_epoch = request_epoch;
            executor->result.request_sequence = request_sequence;
            executor->result.status = status;
            executor->result.state = state;
            executor->result.inference_us = inference_us;
            if (status == 0) {
                executor->result.decision = decision;
                snprintf(executor->result.reason,
                         sizeof(executor->result.reason), "%s",
                         decision.reason ? decision.reason : "policy");
                executor->result.decision.reason = executor->result.reason;
            } else {
                snprintf(executor->result.error,
                         sizeof(executor->result.error), "%s",
                         inference_error[0] ? inference_error
                                            : "native policy inference failed");
            }
            executor->result_ready = 1;
            ready_callback = executor->ready_callback;
            ready_opaque = executor->ready_opaque;
        }
        pthread_cond_broadcast(&executor->job_cond);
        pthread_mutex_unlock(&executor->lock);

        if (ready_callback) ready_callback(ready_opaque);
        pthread_mutex_lock(&executor->lock);
    }
    pthread_mutex_unlock(&executor->lock);
    return NULL;
}

xqc_gamora_policy_executor_t *
xqc_gamora_policy_executor_create(
    const xqc_gamora_policy_model_t *model,
    xqc_gamora_policy_ready_pt ready_callback,
    void *ready_opaque,
    char *error,
    size_t error_capacity)
{
    if (!model) {
        xqc_gamora_error(error, error_capacity,
                         "policy executor requires a model");
        return NULL;
    }

    xqc_gamora_policy_executor_t *executor =
        (xqc_gamora_policy_executor_t *)calloc(1, sizeof(*executor));
    if (!executor) {
        xqc_gamora_error(error, error_capacity,
                         "policy executor allocation failed");
        return NULL;
    }
    executor->model = model;
    executor->ready_callback = ready_callback;
    executor->ready_opaque = ready_opaque;

    int rc = pthread_mutex_init(&executor->lock, NULL);
    if (rc != 0) {
        if (error && error_capacity > 0) {
            snprintf(error, error_capacity,
                     "policy executor mutex init failed: %s", strerror(rc));
        }
        free(executor);
        return NULL;
    }
    rc = pthread_cond_init(&executor->job_cond, NULL);
    if (rc != 0) {
        if (error && error_capacity > 0) {
            snprintf(error, error_capacity,
                     "policy executor cond init failed: %s", strerror(rc));
        }
        pthread_mutex_destroy(&executor->lock);
        free(executor);
        return NULL;
    }
    rc = pthread_create(&executor->worker, NULL,
                        xqc_gamora_policy_executor_worker, executor);
    if (rc != 0) {
        if (error && error_capacity > 0) {
            snprintf(error, error_capacity,
                     "policy executor thread create failed: %s", strerror(rc));
        }
        pthread_cond_destroy(&executor->job_cond);
        pthread_mutex_destroy(&executor->lock);
        free(executor);
        return NULL;
    }
    if (error && error_capacity > 0) error[0] = '\0';
    return executor;
}

void
xqc_gamora_policy_executor_destroy(xqc_gamora_policy_executor_t *executor)
{
    if (!executor) return;

    pthread_mutex_lock(&executor->lock);
    executor->stopping = 1;
    executor->job_pending = 0;
    pthread_cond_broadcast(&executor->job_cond);
    pthread_mutex_unlock(&executor->lock);
    pthread_join(executor->worker, NULL);
    pthread_cond_destroy(&executor->job_cond);
    pthread_mutex_destroy(&executor->lock);
    free(executor);
}

int
xqc_gamora_policy_executor_submit(
    xqc_gamora_policy_executor_t *executor,
    uint64_t request_epoch,
    uint64_t request_sequence,
    const xqc_gamora_policy_state_t *state)
{
    if (!executor || !state || state->candidate_count <= 0
        || state->candidate_count > XQC_GAMORA_POLICY_MAX_CANDIDATES
        || state->rate_count <= 0
        || state->rate_count > XQC_GAMORA_POLICY_MAX_RATES) {
        return -1;
    }

    pthread_mutex_lock(&executor->lock);
    if (executor->stopping) {
        pthread_mutex_unlock(&executor->lock);
        return -1;
    }
    if (executor->job_pending || executor->job_running
        || executor->result_ready) {
        pthread_mutex_unlock(&executor->lock);
        return 0;
    }
    executor->job_request_epoch = request_epoch;
    executor->job_request_sequence = request_sequence;
    executor->job_state = *state;
    executor->job_pending = 1;
    pthread_cond_signal(&executor->job_cond);
    pthread_mutex_unlock(&executor->lock);
    return 1;
}

int
xqc_gamora_policy_executor_take(
    xqc_gamora_policy_executor_t *executor,
    xqc_gamora_policy_result_t *result)
{
    if (!executor || !result) return -1;

    pthread_mutex_lock(&executor->lock);
    if (!executor->result_ready) {
        pthread_mutex_unlock(&executor->lock);
        return 0;
    }
    *result = executor->result;
    snprintf(result->reason, sizeof(result->reason), "%s",
             executor->result.reason);
    result->decision.reason = result->reason;
    executor->result_ready = 0;
    memset(&executor->result, 0, sizeof(executor->result));
    pthread_mutex_unlock(&executor->lock);
    return 1;
}
