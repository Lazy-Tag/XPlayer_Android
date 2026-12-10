#include "xqc_abr_bandwidth_estimator.h"

#include "xplayer_config.h"
#include "xplayer_util.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define XQC_ABR_BW_EPS 1e-9

static void
xqc_abr_bw_ring_push(double *arr, int cap, int *len, double val)
{
    if (!arr || cap <= 0 || !len) return;

    if (*len < cap) {
        arr[*len] = val;
        (*len)++;
        return;
    }

    memmove(arr, arr + 1, sizeof(double) * (size_t)(cap - 1));
    arr[cap - 1] = val;
}

static void
xqc_abr_bw_tp_ring_push(xqc_abr_bandwidth_estimator_t *est,
                        double tp_mbps,
                        double weight)
{
    if (!est) return;
    if (!isfinite(weight) || weight <= XQC_ABR_BW_EPS) {
        weight = 1.0;
    }

    if (est->tp_len < XQC_ABR_TP_WIN_LEN) {
        est->recent_tp[est->tp_len] = tp_mbps;
        est->recent_tp_weight[est->tp_len] = weight;
        est->tp_len++;
        return;
    }

    memmove(est->recent_tp, est->recent_tp + 1,
            sizeof(double) * (size_t)(XQC_ABR_TP_WIN_LEN - 1));
    memmove(est->recent_tp_weight, est->recent_tp_weight + 1,
            sizeof(double) * (size_t)(XQC_ABR_TP_WIN_LEN - 1));
    est->recent_tp[XQC_ABR_TP_WIN_LEN - 1] = tp_mbps;
    est->recent_tp_weight[XQC_ABR_TP_WIN_LEN - 1] = weight;
}

static double
xqc_abr_bw_weighted_harmonic_mean(const double *x, const double *w, int n)
{
    if (!x || n <= 0) return 0.0;

    double sum_w = 0.0;
    double denom = 0.0;
    for (int i = 0; i < n; ++i) {
        if (x[i] > 0.0) {
            double wi = w ? w[i] : 1.0;
            if (!isfinite(wi) || wi <= XQC_ABR_BW_EPS) wi = 1.0;
            sum_w += wi;
            denom += wi / x[i];
        }
    }
    if (sum_w <= 0.0 || denom <= 0.0) return 0.0;
    return sum_w / denom;
}

static double
xqc_abr_bw_max_recent_error(const xqc_abr_bandwidth_estimator_t *est)
{
    if (!est || est->err_len <= 0) return 0.0;

    double max_err = 0.0;
    for (int i = 0; i < est->err_len; ++i) {
        double err = est->recent_err[i];
        if (!isfinite(err) || err < 0.0) continue;
        if (err > max_err) max_err = err;
    }
    return max_err;
}

static double
xqc_abr_bw_uncapped_relative_error_value(double prev_est_mbps,
                                         double measured_mbps)
{
    if (!(measured_mbps > XQC_ABR_BW_EPS)) return 0.0;

    double e = fabs(prev_est_mbps - measured_mbps) / measured_mbps;
    if (!isfinite(e) || e < 0.0) e = 0.0;
    return e;
}

static double
xqc_abr_bw_relative_error_value(double prev_est_mbps, double measured_mbps)
{
    double e = xqc_abr_bw_uncapped_relative_error_value(
        prev_est_mbps, measured_mbps);
    if (e > XQC_ABR_MAX_RELATIVE_ERROR) {
        e = XQC_ABR_MAX_RELATIVE_ERROR;
    }
    return e;
}

void
xqc_abr_bw_estimator_init(xqc_abr_bandwidth_estimator_t *est)
{
    if (!est) return;
    memset(est, 0, sizeof(*est));
}

void
xqc_abr_bw_sample_add_bytes(xqc_abr_bandwidth_estimator_t *est,
                            size_t bytes)
{
    if (!est) return;
    est->sample_recv_size += bytes;
}

void
xqc_abr_bw_sample_reset(xqc_abr_bandwidth_estimator_t *est,
                        xqc_usec_t now)
{
    if (!est) return;
    est->sample_recv_size = 0;
    est->sample_last_ts = now;
}

size_t
xqc_abr_bw_sample_recv_size(const xqc_abr_bandwidth_estimator_t *est)
{
    return est ? est->sample_recv_size : 0;
}

double
xqc_abr_bw_sample_mbps(const xqc_abr_bandwidth_estimator_t *est,
                       xqc_usec_t now,
                       xqc_usec_t *elapsed_usec_out)
{
    if (!est) {
        if (elapsed_usec_out) *elapsed_usec_out = 0;
        return 0.0;
    }

    xqc_usec_t last_ts = est->sample_last_ts;
    size_t recv_size = est->sample_recv_size;
    xqc_usec_t elapsed_usec = now >= last_ts ? now - last_ts : 0;
    if (elapsed_usec_out) *elapsed_usec_out = elapsed_usec;
    if (recv_size == 0 || elapsed_usec == 0) return 0.0;

    double duration = (double)elapsed_usec / 1e6;
    if (!(duration > XQC_ABR_BW_EPS)) return 0.0;

    double tp_mbps = (double)recv_size * 8.0 / duration / 1e6;
    return tp_mbps > 0.0 ? tp_mbps : 0.0;
}

double
xqc_abr_bw_estimate(const xqc_abr_bandwidth_estimator_t *est,
                    double min_bw_est_mbps,
                    int use_robust_mpc,
                    double *raw_bw_est_mbps_out,
                    double *robust_err_out)
{
    if (!(min_bw_est_mbps > XQC_ABR_BW_EPS)) {
        min_bw_est_mbps = MIN_BW_Mbps;
    }

    double raw_bw = est
                  ? xqc_abr_bw_weighted_harmonic_mean(est->recent_tp,
                                                      est->recent_tp_weight,
                                                      est->tp_len)
                  : 0.0;
    if (!(raw_bw > XQC_ABR_BW_EPS)) raw_bw = min_bw_est_mbps;
    if (raw_bw < min_bw_est_mbps) raw_bw = min_bw_est_mbps;

    double robust_err = 0.0;
    double bw = raw_bw;
    if (use_robust_mpc) {
        robust_err = xqc_abr_bw_max_recent_error(est);
        if (robust_err > 0.0) {
            bw = raw_bw / (1.0 + robust_err);
            if (bw < min_bw_est_mbps) bw = min_bw_est_mbps;
        }
    }

    if (raw_bw_est_mbps_out) *raw_bw_est_mbps_out = raw_bw;
    if (robust_err_out) *robust_err_out = robust_err;
    return bw;
}

double
xqc_abr_bw_latest(const xqc_abr_bandwidth_estimator_t *est,
                  double min_bw_est_mbps)
{
    if (!(min_bw_est_mbps > XQC_ABR_BW_EPS)) {
        min_bw_est_mbps = MIN_BW_Mbps;
    }
    if (!est || est->tp_len <= 0) return min_bw_est_mbps;

    double bw = est->recent_tp[est->tp_len - 1];
    if (!isfinite(bw) || bw < min_bw_est_mbps) bw = min_bw_est_mbps;
    return bw;
}

double
xqc_abr_bw_latest_raw_estimate(const xqc_abr_bandwidth_estimator_t *est,
                               double min_bw_est_mbps)
{
    if (!(min_bw_est_mbps > XQC_ABR_BW_EPS)) {
        min_bw_est_mbps = MIN_BW_Mbps;
    }
    if (!est || !est->latest_estimate_valid) return min_bw_est_mbps;

    double bw = est->latest_raw_estimate_mbps;
    if (!isfinite(bw) || bw < min_bw_est_mbps) bw = min_bw_est_mbps;
    return bw;
}

double
xqc_abr_bw_relative_error(const xqc_abr_bandwidth_estimator_t *est,
                          double measured_tp_mbps,
                          double min_bw_est_mbps,
                          double *prev_est_mbps_out)
{
    double prev_est =
        xqc_abr_bw_latest_raw_estimate(est, min_bw_est_mbps);

    if (prev_est_mbps_out) *prev_est_mbps_out = prev_est;
    if (!(prev_est > min_bw_est_mbps)) return 0.0;
    return xqc_abr_bw_relative_error_value(prev_est, measured_tp_mbps);
}

double
xqc_abr_bw_update(xqc_abr_bandwidth_estimator_t *est,
                  double measured_tp_mbps,
                  double min_bw_est_mbps,
                  int use_robust_mpc,
                  xqc_abr_bandwidth_update_t *update_out)
{
    return xqc_abr_bw_update_weighted(est, measured_tp_mbps, 1.0,
                                      min_bw_est_mbps, use_robust_mpc,
                                      update_out);
}

double
xqc_abr_bw_update_weighted(xqc_abr_bandwidth_estimator_t *est,
                           double measured_tp_mbps,
                           double sample_weight,
                           double min_bw_est_mbps,
                           int use_robust_mpc,
                           xqc_abr_bandwidth_update_t *update_out)
{
    xqc_abr_bandwidth_update_t update;
    memset(&update, 0, sizeof(update));
    update.measured_mbps = measured_tp_mbps;

    if (!est) {
        if (update_out) *update_out = update;
        return 0.0;
    }

    update.predicted_mbps = xqc_abr_bw_latest_raw_estimate(
        est, min_bw_est_mbps);
    if (update.predicted_mbps > min_bw_est_mbps) {
        update.uncapped_relative_error =
            xqc_abr_bw_uncapped_relative_error_value(
                update.predicted_mbps, measured_tp_mbps);
    }
    update.relative_error = update.uncapped_relative_error;
    if (update.relative_error > XQC_ABR_MAX_RELATIVE_ERROR) {
        update.relative_error = XQC_ABR_MAX_RELATIVE_ERROR;
    }

#if XQC_ABR_SKIP_MAX_ERROR_SAMPLE
    int accept_high_error = est->accept_next_high_error;
    est->accept_next_high_error = 0;
    if (update.uncapped_relative_error >= XQC_ABR_MAX_RELATIVE_ERROR
        && !accept_high_error)
    {
        update.discarded = 1;
        est->accept_next_high_error = 1;
        if (update_out) *update_out = update;
        return 0.0;
    }
#else
    est->accept_next_high_error = 0;
#endif

    xqc_abr_bw_tp_ring_push(est, measured_tp_mbps, sample_weight);
    xqc_abr_bw_ring_push(est->recent_err, XQC_ABR_ERR_WIN_LEN,
                         &est->err_len, update.relative_error);

    update.estimate_mbps = xqc_abr_bw_estimate(
        est, min_bw_est_mbps, use_robust_mpc,
        &update.raw_estimate_mbps, &update.robust_error);
    est->latest_estimate_mbps = update.estimate_mbps;
    est->latest_raw_estimate_mbps = update.raw_estimate_mbps;
    est->latest_estimate_valid = 1;

    if (update_out) *update_out = update;
    return update.estimate_mbps;
}
