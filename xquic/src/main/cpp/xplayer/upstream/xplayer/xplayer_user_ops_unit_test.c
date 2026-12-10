#include "xplayer_user_ops.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define TEST_VIDEO_COUNT 10

static int failures = 0;

static void
test_check(int condition, const char *message)
{
    if (condition) return;
    fprintf(stderr, "[FAIL] %s\n", message);
    failures++;
}

static void
test_deterministic_plan(void)
{
    const double switch_times[TEST_VIDEO_COUNT] = {
        1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0,
    };
    xqc_user_op_plan_t first[TEST_VIDEO_COUNT];
    xqc_user_op_plan_t second[TEST_VIDEO_COUNT];

    xqc_user_ops_build_plan(first, TEST_VIDEO_COUNT, 52798, 0.1, 2.0,
                            switch_times);
    xqc_user_ops_build_plan(second, TEST_VIDEO_COUNT, 52798, 0.1, 2.0,
                            switch_times);

    for (int i = 0; i < TEST_VIDEO_COUNT; ++i) {
        test_check(first[i].type == second[i].type,
                   "same seed produces the same operation");
        test_check(fabs(first[i].trigger_s - second[i].trigger_s) < 1e-12,
                   "same seed produces the same trigger");
        test_check(first[i].trigger_s >= 0.0
                   && first[i].trigger_s <= switch_times[i],
                   "trigger is inside the video's natural viewing window");
        test_check(fabs(first[i].amount_s - 2.0) < 1e-12,
                   "all operations use the configured two-second amount");
    }
    test_check(first[0].type != XQC_USER_OP_SWIPE_BACK,
               "video zero never selects swipe-back");
    test_check(xqc_user_ops_plan_signature(first, TEST_VIDEO_COUNT)
               == xqc_user_ops_plan_signature(second, TEST_VIDEO_COUNT),
               "same plan has the same signature");
}

static void
test_probability_and_choices(void)
{
    double switch_times[TEST_VIDEO_COUNT];
    for (int i = 0; i < TEST_VIDEO_COUNT; ++i) switch_times[i] = 10.0;

    int scheduled = 0;
    int total = 0;
    int seen[5] = {0};
    for (uint64_t seed = 1; seed <= 2000; ++seed) {
        xqc_user_op_plan_t plans[TEST_VIDEO_COUNT];
        xqc_user_ops_build_plan(plans, TEST_VIDEO_COUNT, seed, 0.1, 2.0,
                                switch_times);
        for (int i = 0; i < TEST_VIDEO_COUNT; ++i) {
            total++;
            if (plans[i].type == XQC_USER_OP_NONE) continue;
            scheduled++;
            seen[plans[i].type] = 1;
            test_check(i > 0 || plans[i].type != XQC_USER_OP_SWIPE_BACK,
                       "swipe-back is only selected when a previous video exists");
        }
    }

    double frequency = (double)scheduled / (double)total;
    test_check(frequency > 0.085 && frequency < 0.115,
               "empirical scheduling frequency is close to 0.1");
    test_check(seen[XQC_USER_OP_PAUSE], "pause is selectable");
    test_check(seen[XQC_USER_OP_SWIPE_BACK], "swipe-back is selectable");
    test_check(seen[XQC_USER_OP_SEEK_FORWARD], "seek-forward is selectable");
    test_check(seen[XQC_USER_OP_SPEED_UP], "speed-up is selectable");
}

int
main(void)
{
    test_deterministic_plan();
    test_probability_and_choices();

    if (failures != 0) {
        fprintf(stderr, "[RESULT] FAIL user_ops_unit_test failures=%d\n",
                failures);
        return 1;
    }

    printf("[RESULT] PASS user_ops_unit_test\n");
    return 0;
}
