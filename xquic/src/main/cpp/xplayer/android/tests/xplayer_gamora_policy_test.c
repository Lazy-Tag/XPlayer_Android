#include "cJSON.h"
#include "xqc_gamora_policy.h"

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static char *
read_text(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    assert(fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length > 0);
    assert(fseek(file, 0, SEEK_SET) == 0);
    char *text = (char *)malloc((size_t)length + 1);
    assert(text != NULL);
    assert(fread(text, 1, (size_t)length, file) == (size_t)length);
    text[length] = '\0';
    fclose(file);
    return text;
}

static double
number(const cJSON *object, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    assert(cJSON_IsNumber(item));
    assert(isfinite(item->valuedouble));
    return item->valuedouble;
}

static int
integer(const cJSON *object, const char *name)
{
    double value = number(object, name);
    assert(value >= (double)INT32_MIN && value <= (double)INT32_MAX);
    return (int)value;
}

static void
fill_state(const cJSON *json, xqc_gamora_policy_state_t *state)
{
    memset(state, 0, sizeof(*state));
    state->current_video_index = integer(json, "curr");
    state->duration_s = number(json, "duration");
    state->bandwidth_mbps = number(json, "bandwidth_mbps");
    state->latency_s = number(json, "latency_s");
    state->packet_loss = number(json, "packet_loss");
    state->current_buffer_s = number(json, "curr_buffer");
    state->total_buffer_s = number(json, "total_buffer");
    state->buffer_max_s = number(json, "buffer_max");
    state->min_play_probability = number(json, "min_play_prob");
    state->queue_size = integer(json, "queue_size");

    const cJSON *rates = cJSON_GetObjectItemCaseSensitive(json, "rates_kbps");
    assert(cJSON_IsArray(rates));
    state->rate_count = cJSON_GetArraySize(rates);
    assert(state->rate_count == XQC_GAMORA_POLICY_MAX_RATES);
    for (int rep = 0; rep < state->rate_count; ++rep) {
        const cJSON *rate = cJSON_GetArrayItem(rates, rep);
        assert(cJSON_IsNumber(rate));
        state->rates_kbps[rep] = rate->valuedouble;
    }

    const cJSON *candidates = cJSON_GetObjectItemCaseSensitive(
        json, "candidates");
    assert(cJSON_IsArray(candidates));
    state->candidate_count = cJSON_GetArraySize(candidates);
    assert(state->candidate_count > 0
           && state->candidate_count <= XQC_GAMORA_POLICY_MAX_CANDIDATES);
    for (int i = 0; i < state->candidate_count; ++i) {
        const cJSON *json_candidate = cJSON_GetArrayItem(candidates, i);
        xqc_gamora_policy_candidate_t *candidate = &state->candidates[i];
        assert(cJSON_IsObject(json_candidate));
        candidate->video_index = integer(json_candidate, "video");
        candidate->chunk_index = integer(json_candidate, "chunk");
        candidate->priority = integer(json_candidate, "priority");
        candidate->play_prob = number(json_candidate, "play_prob");
        candidate->buffered_time_s = number(json_candidate, "buffer");
        candidate->expected_start_s = number(json_candidate, "expected_start");
        candidate->last_rep_index = integer(json_candidate, "last_rep");
        const cJSON *sizes = cJSON_GetObjectItemCaseSensitive(
            json_candidate, "rep_chunk_mbits");
        assert(cJSON_IsArray(sizes));
        assert(cJSON_GetArraySize(sizes) == state->rate_count);
        for (int rep = 0; rep < state->rate_count; ++rep) {
            const cJSON *size = cJSON_GetArrayItem(sizes, rep);
            assert(cJSON_IsNumber(size));
            candidate->rep_chunk_mbits[rep] = size->valuedouble;
        }
    }
}

static void
assert_close(float actual, double expected, double absolute_tolerance)
{
    double error = fabs((double)actual - expected);
    if (error > absolute_tolerance) {
        fprintf(stderr, "actual=%.9g expected=%.17g error=%.9g tolerance=%.9g\n",
                actual, expected, error, absolute_tolerance);
        abort();
    }
}

static void
test_vectors(const xqc_gamora_policy_model_t *model, const cJSON *root)
{
    const cJSON *vectors = cJSON_GetObjectItemCaseSensitive(root, "vectors");
    assert(cJSON_IsArray(vectors));
    assert(cJSON_GetArraySize(vectors) >= 2);
    for (int vector_index = 0; vector_index < cJSON_GetArraySize(vectors);
         ++vector_index) {
        const cJSON *vector = cJSON_GetArrayItem(vectors, vector_index);
        const cJSON *json_state = cJSON_GetObjectItemCaseSensitive(vector, "state");
        const cJSON *expected_candidates = cJSON_GetObjectItemCaseSensitive(
            vector, "candidate_features");
        const cJSON *expected_global = cJSON_GetObjectItemCaseSensitive(
            vector, "global_features");
        const cJSON *expected_logits = cJSON_GetObjectItemCaseSensitive(
            vector, "logits");
        const cJSON *expected_adjusted = cJSON_GetObjectItemCaseSensitive(
            vector, "adjusted");
        assert(cJSON_IsObject(vector) && cJSON_IsObject(json_state));
        assert(cJSON_IsArray(expected_candidates));
        assert(cJSON_IsArray(expected_global));
        assert(cJSON_IsArray(expected_logits));
        assert(cJSON_IsObject(expected_adjusted));

        xqc_gamora_policy_state_t state;
        fill_state(json_state, &state);
        for (int candidate = 0; candidate < state.candidate_count; ++candidate) {
            const cJSON *candidate_rows = cJSON_GetArrayItem(
                expected_candidates, candidate);
            const cJSON *logit_row = cJSON_GetArrayItem(expected_logits, candidate);
            assert(cJSON_IsArray(candidate_rows));
            assert(cJSON_IsArray(logit_row));
            for (int rep = 0; rep < state.rate_count; ++rep) {
                float candidate_features[XQC_GAMORA_POLICY_CANDIDATE_DIM];
                float global_features[XQC_GAMORA_POLICY_GLOBAL_DIM];
                assert(xqc_gamora_policy_encode_pair(
                           &state, candidate, rep,
                           candidate_features, global_features) == 0);
                const cJSON *expected_feature_row = cJSON_GetArrayItem(
                    candidate_rows, rep);
                assert(cJSON_IsArray(expected_feature_row));
                assert(cJSON_GetArraySize(expected_feature_row)
                       == XQC_GAMORA_POLICY_CANDIDATE_DIM);
                for (int feature = 0;
                     feature < XQC_GAMORA_POLICY_CANDIDATE_DIM; ++feature) {
                    const cJSON *expected = cJSON_GetArrayItem(
                        expected_feature_row, feature);
                    assert(cJSON_IsNumber(expected));
                    assert_close(candidate_features[feature],
                                 expected->valuedouble, 2e-6);
                }
                for (int feature = 0;
                     feature < XQC_GAMORA_POLICY_GLOBAL_DIM; ++feature) {
                    const cJSON *expected = cJSON_GetArrayItem(
                        expected_global, feature);
                    assert(cJSON_IsNumber(expected));
                    assert_close(global_features[feature],
                                 expected->valuedouble, 2e-6);
                }
                float score;
                assert(xqc_gamora_policy_score_pair(
                           model, candidate_features, global_features,
                           &score) == 0);
                const cJSON *expected_score = cJSON_GetArrayItem(logit_row, rep);
                assert(cJSON_IsNumber(expected_score));
                assert_close(score, expected_score->valuedouble, 3e-4);
            }
        }

        xqc_gamora_policy_decision_t decision;
        char error[192];
        assert(xqc_gamora_policy_decide(model, &state, &decision,
                                        error, sizeof(error)) == 0);
        assert(decision.candidate_index
               == integer(expected_adjusted, "candidate"));
        assert(decision.representation_index
               == integer(expected_adjusted, "rep"));
        assert(decision.raw_candidate_index
               == integer(expected_adjusted, "raw_candidate"));
        assert(decision.raw_representation_index
               == integer(expected_adjusted, "raw_rep"));
        assert(decision.adjusted == integer(expected_adjusted, "adjusted"));
        const cJSON *raw = cJSON_GetObjectItemCaseSensitive(vector, "raw");
        int raw_candidate = integer(raw, "candidate");
        int raw_rep = integer(raw, "rep");
        const cJSON *raw_logit_row = cJSON_GetArrayItem(
            expected_logits, raw_candidate);
        const cJSON *raw_logit = cJSON_GetArrayItem(raw_logit_row, raw_rep);
        assert(cJSON_IsNumber(raw_logit));
        assert_close(decision.raw_score, raw_logit->valuedouble, 3e-4);
        const cJSON *reason = cJSON_GetObjectItemCaseSensitive(
            expected_adjusted, "reason");
        assert(cJSON_IsString(reason));
        assert(strcmp(decision.reason, reason->valuestring) == 0);
    }
}

static void
test_corruption_is_rejected(const char *model_path)
{
    FILE *source = fopen(model_path, "rb");
    assert(source != NULL);
    char path[] = "/tmp/xplayer-gamora-corrupt.XXXXXX";
    int descriptor = mkstemp(path);
    assert(descriptor >= 0);
    FILE *destination = fdopen(descriptor, "wb");
    assert(destination != NULL);
    int value;
    size_t offset = 0;
    while ((value = fgetc(source)) != EOF) {
        if (offset == 500) value ^= 0x80;
        assert(fputc(value, destination) != EOF);
        offset++;
    }
    assert(ferror(source) == 0);
    assert(fclose(source) == 0);
    assert(fclose(destination) == 0);
    char error[192];
    xqc_gamora_policy_model_t *corrupt = xqc_gamora_policy_load(
        path, error, sizeof(error));
    assert(corrupt == NULL);
    assert(strstr(error, "CRC") != NULL);
    assert(unlink(path) == 0);
}

typedef struct executor_probe_s {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    int callbacks;
    pthread_t callback_thread;
} executor_probe_t;

static void
executor_ready(void *opaque)
{
    executor_probe_t *probe = (executor_probe_t *)opaque;
    pthread_mutex_lock(&probe->lock);
    probe->callbacks++;
    probe->callback_thread = pthread_self();
    pthread_cond_broadcast(&probe->ready);
    pthread_mutex_unlock(&probe->lock);
}

static void
wait_for_callback(executor_probe_t *probe, int expected)
{
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 10;
    pthread_mutex_lock(&probe->lock);
    while (probe->callbacks < expected) {
        assert(pthread_cond_timedwait(&probe->ready, &probe->lock,
                                      &deadline) == 0);
    }
    pthread_mutex_unlock(&probe->lock);
}

static void
test_async_executor(const xqc_gamora_policy_model_t *model,
                    const cJSON *root)
{
    const cJSON *vectors = cJSON_GetObjectItemCaseSensitive(root, "vectors");
    assert(cJSON_IsArray(vectors) && cJSON_GetArraySize(vectors) > 0);
    const cJSON *vector = cJSON_GetArrayItem(vectors, 0);
    const cJSON *json_state = cJSON_GetObjectItemCaseSensitive(vector, "state");
    xqc_gamora_policy_state_t state;
    fill_state(json_state, &state);

    xqc_gamora_policy_decision_t expected;
    char error[192];
    assert(xqc_gamora_policy_decide(model, &state, &expected,
                                    error, sizeof(error)) == 0);

    executor_probe_t probe;
    memset(&probe, 0, sizeof(probe));
    assert(pthread_mutex_init(&probe.lock, NULL) == 0);
    assert(pthread_cond_init(&probe.ready, NULL) == 0);
    pthread_t submitting_thread = pthread_self();
    xqc_gamora_policy_executor_t *executor =
        xqc_gamora_policy_executor_create(
            model, executor_ready, &probe, error, sizeof(error));
    assert(executor != NULL);

    assert(xqc_gamora_policy_executor_submit(
               executor, UINT64_C(0xfedcba9876543210), UINT64_C(77),
               &state) == 1);
    /* A second owner-loop call never performs work or queues a duplicate. */
    assert(xqc_gamora_policy_executor_submit(
               executor, UINT64_C(1), UINT64_C(78), &state) == 0);
    wait_for_callback(&probe, 1);
    assert(!pthread_equal(submitting_thread, probe.callback_thread));

    xqc_gamora_policy_result_t result;
    assert(xqc_gamora_policy_executor_take(executor, &result) == 1);
    assert(result.request_epoch == UINT64_C(0xfedcba9876543210));
    assert(result.request_sequence == UINT64_C(77));
    assert(result.status == 0);
    assert(result.inference_us > 0);
    assert(memcmp(&result.state, &state, sizeof(state)) == 0);
    assert(result.decision.candidate_index == expected.candidate_index);
    assert(result.decision.representation_index
           == expected.representation_index);
    assert(result.decision.raw_candidate_index
           == expected.raw_candidate_index);
    assert(result.decision.raw_representation_index
           == expected.raw_representation_index);
    assert(result.decision.adjusted == expected.adjusted);
    assert(strcmp(result.decision.reason, expected.reason) == 0);
    assert(xqc_gamora_policy_executor_take(executor, &result) == 0);

    /* Destruction waits for an in-flight job and suppresses late ownership
     * transfer; model lifetime remains outside the executor. */
    assert(xqc_gamora_policy_executor_submit(
               executor, UINT64_C(9), UINT64_C(99), &state) == 1);
    xqc_gamora_policy_executor_destroy(executor);
    pthread_cond_destroy(&probe.ready);
    pthread_mutex_destroy(&probe.lock);

    assert(xqc_gamora_policy_executor_create(
               NULL, NULL, NULL, error, sizeof(error)) == NULL);
    assert(strstr(error, "requires a model") != NULL);
}

int
main(int argc, char **argv)
{
    assert(argc == 3);
    char error[192];
    xqc_gamora_policy_model_t *model = xqc_gamora_policy_load(
        argv[1], error, sizeof(error));
    if (!model) {
        fprintf(stderr, "model load failed: %s\n", error);
        return 1;
    }
    assert(strcmp(xqc_gamora_policy_checkpoint_sha256(model),
                  "37dd409a07be2b75421cfc47469e71253cd18399d6518bf1ad0896990ea0fc7f")
           == 0);
    assert(strcmp(xqc_gamora_policy_export_sha256_hint(model),
                  "crc32:6ee50b92") == 0);

    char *text = read_text(argv[2]);
    cJSON *root = cJSON_Parse(text);
    assert(root != NULL);
    test_vectors(model, root);
    test_async_executor(model, root);

    double wrong_rates[XQC_GAMORA_POLICY_MAX_RATES] = {
        300.0, 750.0, 1200.0, 1850.0, 2850.0, 4200.0,
    };
    assert(xqc_gamora_policy_validate_rates(
               model, wrong_rates, XQC_GAMORA_POLICY_MAX_RATES,
               error, sizeof(error)) < 0);
    assert(strstr(error, "rate[5] mismatch") != NULL);
    test_corruption_is_rejected(argv[1]);

    cJSON_Delete(root);
    free(text);
    xqc_gamora_policy_destroy(model);
    puts("Gamora native policy golden tests passed");
    return 0;
}
