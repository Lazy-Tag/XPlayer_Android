#ifndef XQC_SMDP_MEMO_H
#define XQC_SMDP_MEMO_H

#include "xqc_smdp_state.h"

#include <math.h>

typedef struct xqc_value_s {
    double Q;
    double D;
    double W;
    double T;
    double U;
    double score;
    double objective;
} xqc_value_t;

static inline double
xqc_value_utility(double Q, double D, double W)
{
    double wr = (D > XQC_EPS) ? (W / (D + XQC_EPS)) : 0.0;
    if (wr < 0.0) wr = 0.0;
    if (wr > 1.0) wr = 1.0;

    return (Q >= 0.0) ? Q * (1.0 - wr) : Q * (1.0 + wr);
}

static inline xqc_value_t
xqc_value_make_full(double Q, double D, double W, double T,
                    double U, double lambda)
{
    xqc_value_t v;
    v.Q = Q; v.D = D; v.W = W; v.T = T; v.U = U;
    (void)lambda;
#if XQC_SMDP_ENABLE_TIME_NORMALIZED_SCORE
    if (T > XQC_EPS && isfinite(T)) {
        v.score = U / T;
    } else {
        v.score = U;
    }
    v.objective = v.score;
#else
    (void)T;
    v.score = U;
    v.objective = U;
#endif
    return v;
}

static inline xqc_value_t
xqc_value_make_with_lambda(double Q, double D, double W, double T,
                           double lambda)
{
    return xqc_value_make_full(Q, D, W, T, xqc_value_utility(Q, D, W),
                               lambda);
}

static inline xqc_value_t
xqc_value_make_with_time(double Q, double D, double W, double T)
{
    return xqc_value_make_with_lambda(Q, D, W, T, 0.0);
}

static inline xqc_value_t
xqc_value_make(double Q, double D, double W)
{
    return xqc_value_make_with_time(Q, D, W, 0.0);
}

static inline xqc_value_t
xqc_value_zero(double lambda)
{
    return xqc_value_make_with_lambda(0.0, 0.0, 0.0, 0.0, lambda);
}

static inline xqc_value_t
xqc_value_add_stats(const xqc_value_t *prefix,
                    double Q,
                    double D,
                    double W,
                    double T,
                    double lambda)
{
    xqc_value_t p = prefix ? *prefix : xqc_value_zero(lambda);
    return xqc_value_make_with_lambda(p.Q + Q, p.D + D, p.W + W,
                                      p.T + T, lambda);
}

#if XQC_SMDP_ENABLE_MEMO
int  xqc_memo_get(const xqc_smdp_state_t *s, int horizon, int depth, double B,
                  double lambda,
                  const double anchor_B[XQC_FIXED_K],
                  xqc_value_t *out_v, double out_bestB[XQC_FIXED_K]);

void xqc_memo_put(const xqc_smdp_state_t *s, int horizon, int depth, double B,
                  double lambda,
                  const double anchor_B[XQC_FIXED_K],
                  xqc_value_t v, const double bestB[XQC_FIXED_K]);
#endif

#endif /* XQC_SMDP_MEMO_H */
