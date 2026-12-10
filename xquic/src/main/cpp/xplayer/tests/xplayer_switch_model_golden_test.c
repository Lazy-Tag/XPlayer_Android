#include "xqc_video_switch_model.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct xplayer_switch_golden_s {
    int model_id;
    double switch_time_s;
} xplayer_switch_golden_t;

static const xplayer_switch_golden_t k_seed_42_golden[] = {
    {75, 2.006},
    {3, 1.788},
    {3, 1.615},
    {3, 4.024},
    {3, 0.571},
    {3, 0.889},
    {33, 1.298},
    {37, 6.691},
    {44, 4.061},
    {59, 1.783},
};

static int
assert_same_sample(const char *directory, uint32_t left_seed,
                   uint32_t right_seed, const char *label)
{
    xqc_switch_model_t *left = xqc_switch_model_create(
        directory, left_seed, 0.0, NULL);
    xqc_switch_model_t *right = xqc_switch_model_create(
        directory, right_seed, 0.0, NULL);
    if (!left || !right) {
        fprintf(stderr, "%s: model creation failed\n", label);
        xqc_switch_model_destroy(left);
        xqc_switch_model_destroy(right);
        return 1;
    }

    int failed = xqc_switch_model_loaded_id(left)
                     != xqc_switch_model_loaded_id(right)
                 || fabs(left->t_switch - right->t_switch) > 0.0000005;
    if (failed) {
        fprintf(stderr,
                "%s: seed=%" PRIu32 " produced (video_%d, %.9f), "
                "seed=%" PRIu32 " produced (video_%d, %.9f)\n",
                label, left_seed, xqc_switch_model_loaded_id(left),
                left->t_switch, right_seed,
                xqc_switch_model_loaded_id(right), right->t_switch);
    }
    xqc_switch_model_destroy(left);
    xqc_switch_model_destroy(right);
    return failed;
}

int
main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s SWITCH_MODEL_DIRECTORY\n", argv[0]);
        return 2;
    }

    uint32_t seed = 42u;
    int failures = 0;
    for (size_t i = 0;
         i < sizeof(k_seed_42_golden) / sizeof(k_seed_42_golden[0]);
         ++i) {
        xqc_switch_model_t *model = xqc_switch_model_create(
            argv[1], seed, 0.0, NULL);
        if (!model) {
            fprintf(stderr, "model[%zu]: create failed (seed=%u)\n", i,
                    seed);
            return 1;
        }

        int model_id = xqc_switch_model_loaded_id(model);
        double switch_time_s = model->t_switch;
        if (model_id != k_seed_42_golden[i].model_id
            || !isfinite(switch_time_s)
            || fabs(switch_time_s - k_seed_42_golden[i].switch_time_s)
                   > 0.0000005) {
            fprintf(stderr,
                    "model[%zu]: got=(video_%d, %.9f) expected="
                    "(video_%d, %.9f) seed=%u\n",
                    i, model_id, switch_time_s,
                    k_seed_42_golden[i].model_id,
                    k_seed_42_golden[i].switch_time_s, seed);
            failures++;
        }
        xqc_switch_model_destroy(model);
        seed *= 2u;
    }

    /* The reference normalizes zero to one inside each model.  This also
     * fixes the sequence after seed doubling wraps modulo 2^32. */
    failures += assert_same_sample(argv[1], 0u, 1u,
                                   "zero seed normalization");
    uint32_t overflow_seed = UINT32_C(0x80000000);
    overflow_seed *= 2u;
    if (overflow_seed != 0u) {
        fputs("uint32 seed multiplication did not wrap as required\n",
              stderr);
        failures++;
    } else {
        failures += assert_same_sample(argv[1], overflow_seed, 1u,
                                       "overflow seed normalization");
    }

    if (failures != 0) {
        fprintf(stderr, "switch-model golden failures: %d\n", failures);
        return 1;
    }
    puts("switch-model seed=42 golden passed");
    return 0;
}
