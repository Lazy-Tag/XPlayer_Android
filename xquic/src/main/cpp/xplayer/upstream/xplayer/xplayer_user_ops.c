#include "xplayer_user_ops.h"

#include <math.h>

static uint64_t
xqc_user_ops_mix64(uint64_t value)
{
    value += UINT64_C(0x9e3779b97f4a7c15);
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

static uint64_t
xqc_user_ops_sample(uint64_t seed, size_t video_index, uint64_t stream)
{
    uint64_t key = seed;
    key ^= UINT64_C(0xd6e8feb86659fd93) * (uint64_t)(video_index + 1);
    key ^= UINT64_C(0xa0761d6478bd642f) * (stream + 1);
    return xqc_user_ops_mix64(key);
}

static double
xqc_user_ops_uniform01(uint64_t value)
{
    return (double)(value >> 11) / 9007199254740992.0;
}

void
xqc_user_ops_build_plan(xqc_user_op_plan_t *plans,
                        size_t plan_count,
                        uint64_t seed,
                        double event_probability,
                        double amount_s,
                        const double *switch_times_s)
{
    if (!plans) return;

    double probability = event_probability;
    if (!isfinite(probability) || probability < 0.0) probability = 0.0;
    if (probability > 1.0) probability = 1.0;

    double amount = amount_s;
    if (!isfinite(amount) || amount < 0.0) amount = 0.0;

    static const xqc_user_op_type_t first_video_ops[] = {
        XQC_USER_OP_PAUSE,
        XQC_USER_OP_SEEK_FORWARD,
        XQC_USER_OP_SPEED_UP,
    };
    static const xqc_user_op_type_t later_video_ops[] = {
        XQC_USER_OP_PAUSE,
        XQC_USER_OP_SWIPE_BACK,
        XQC_USER_OP_SEEK_FORWARD,
        XQC_USER_OP_SPEED_UP,
    };

    for (size_t i = 0; i < plan_count; ++i) {
        plans[i].type = XQC_USER_OP_NONE;
        plans[i].trigger_s = 0.0;
        plans[i].amount_s = amount;
        plans[i].executed = 0;

        double event_draw = xqc_user_ops_uniform01(
            xqc_user_ops_sample(seed, i, 0));
        if (event_draw >= probability) continue;

        const xqc_user_op_type_t *choices = later_video_ops;
        size_t choice_count = sizeof(later_video_ops)
                              / sizeof(later_video_ops[0]);
        if (i == 0) {
            choices = first_video_ops;
            choice_count = sizeof(first_video_ops) / sizeof(first_video_ops[0]);
        }

        uint64_t choice_draw = xqc_user_ops_sample(seed, i, 1);
        plans[i].type = choices[choice_draw % choice_count];

        double switch_s = switch_times_s ? switch_times_s[i] : 0.0;
        if (isfinite(switch_s) && switch_s > 0.0) {
            double trigger_draw = xqc_user_ops_uniform01(
                xqc_user_ops_sample(seed, i, 2));
            plans[i].trigger_s = trigger_draw * switch_s;
        }
    }
}

const char *
xqc_user_op_name(xqc_user_op_type_t type)
{
    switch (type) {
    case XQC_USER_OP_PAUSE:
        return "pause";
    case XQC_USER_OP_SWIPE_BACK:
        return "swipe-back";
    case XQC_USER_OP_SEEK_FORWARD:
        return "seek-forward";
    case XQC_USER_OP_SPEED_UP:
        return "speed-up";
    case XQC_USER_OP_NONE:
    default:
        return "none";
    }
}

uint64_t
xqc_user_ops_plan_signature(const xqc_user_op_plan_t *plans,
                            size_t plan_count)
{
    uint64_t hash = UINT64_C(1469598103934665603);
    if (!plans) return hash;

    for (size_t i = 0; i < plan_count; ++i) {
        double trigger_s = plans[i].trigger_s;
        if (!isfinite(trigger_s) || trigger_s < 0.0) trigger_s = 0.0;
        uint64_t trigger_us = (uint64_t)(trigger_s * 1e6 + 0.5);

        hash ^= (uint64_t)(uint32_t)plans[i].type;
        hash *= UINT64_C(1099511628211);
        hash ^= trigger_us;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}
