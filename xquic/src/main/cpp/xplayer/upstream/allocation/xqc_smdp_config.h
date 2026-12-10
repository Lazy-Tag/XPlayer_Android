#ifndef XQC_SMDP_CONFIG_H
#define XQC_SMDP_CONFIG_H

#include "xplayer_config.h"

/* ========================= Local helpers ========================= */
#define XQC_EPS 1e-9
#define XQC_EPS_DEN 1e-12

/* ========================= Tunables ========================= */
#define XQC_FIXED_K                   5
#define XQC_SMDP_DEFAULT_K            2
#define XQC_SMDP_MIN_K                1
#define XQC_SMDP_MAX_K                XQC_FIXED_K
#define XQC_SMDP_ROOT_MAX_CANDIDATES  150
#define XQC_SMDP_TOPK_CANDIDATES      4
#define XQC_SMDP_TOPK_MIN_ACTION_DISTANCE 0.05
#define XQC_SMDP_LOG_ROOT_TOPK        0
#define XQC_SMDP_BRANCH_PROB_EPS      1e-2
#define XQC_SMDP_ABR_HORIZON          3
#define XQC_SMDP_ABR_START_DIST_DT_S  0.2
#define XQC_SMDP_ENABLE_TERMINAL_CONTINUATION 0

/* Allow an inactive video to remain idle when its next request is not useful. */
#define XQC_SMDP_ENABLE_IDLE_PERIOD    1

/* If enabled, each SMDP node's step value is weighted by exp(-depth). */
#define XQC_SMDP_ENABLE_LAYER_DISCOUNT   0

#define XQC_SMDP_ENABLE_TIME_NORMALIZED_SCORE 0

/*
 * Keep the SMDP as two branches, but use a moment-matched switch child state:
 * Proj(E[s_sw(U) | U < t_finish]) instead of f_sw(E[U | U < t_finish]).
 * Thresholded first-frame state is represented by its ready probability and
 * expected pending bits conditional on not being ready.
 */
#define XQC_SMDP_ENABLE_SWITCH_STATE_PROJECTION 1

/* When enabled, every SMDP decision state is pre-advanced by the estimated
 * time before a freshly computed allocation reaches the server. */
#define XQC_SMDP_ENABLE_ROOT_DELAY_PREPROCESS 0

/* penalties */
#define XQC_QOE_SWITCH_PEN       SMOOTH_PEN

/* units */
#define XQC_Mbps_TO_BPS          1000000.0
#define XQC_BPS_TO_Mbps          (1.0 / 1000000.0)

/* Cache quantized subtree values. The key includes lambda and all videos in
 * the current window, including inactive videos, to avoid stale reuse. */
#define XQC_SMDP_ENABLE_MEMO 0
#define XQC_SMDP_MEMO_CAP 2048
#define XQC_SMDP_ABR_CACHE_CAP 8192

#define XQC_Q_WALL_S        0.05
#define XQC_Q_BUFFER_S      0.05
#define XQC_Q_DUR_S         0.05
#define XQC_Q_BITS          (65536.0)
#define XQC_Q_BPS           (100000.0)
#define XQC_Q_LAMBDA        0.001
#define XQC_Q_PROB          0.01

/* admission prob cache */
#define XQC_PROB_CACHE_CAP 4096

#endif /* XQC_SMDP_CONFIG_H */
