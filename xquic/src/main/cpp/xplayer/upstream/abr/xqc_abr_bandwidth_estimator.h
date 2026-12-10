#ifndef XQC_ABR_BANDWIDTH_ESTIMATOR_H
#define XQC_ABR_BANDWIDTH_ESTIMATOR_H

#include <stddef.h>
#include <xquic/xquic_typedef.h>

#define XQC_ABR_TP_WIN_LEN  5
#define XQC_ABR_ERR_WIN_LEN 5
#define XQC_ABR_MAX_RELATIVE_ERROR 10.0

typedef struct xqc_abr_bandwidth_estimator_s {
    double recent_tp[XQC_ABR_TP_WIN_LEN];
    double recent_tp_weight[XQC_ABR_TP_WIN_LEN];
    int    tp_len;

    double recent_err[XQC_ABR_ERR_WIN_LEN];
    int    err_len;

    double latest_estimate_mbps;
    double latest_raw_estimate_mbps;
    int    latest_estimate_valid;
    /* A discarded high-error sample grants the next update one bypass. */
    int    accept_next_high_error;

    size_t     sample_recv_size;
    xqc_usec_t sample_last_ts;
} xqc_abr_bandwidth_estimator_t;

typedef struct xqc_abr_bandwidth_update_s {
    double predicted_mbps;
    double measured_mbps;
    double relative_error;
    double uncapped_relative_error;
    double estimate_mbps;
    double raw_estimate_mbps;
    double robust_error;
    int    discarded;
} xqc_abr_bandwidth_update_t;

void xqc_abr_bw_estimator_init(xqc_abr_bandwidth_estimator_t *est);

void xqc_abr_bw_sample_add_bytes(xqc_abr_bandwidth_estimator_t *est,
                                 size_t bytes);

void xqc_abr_bw_sample_reset(xqc_abr_bandwidth_estimator_t *est,
                             xqc_usec_t now);

size_t xqc_abr_bw_sample_recv_size(const xqc_abr_bandwidth_estimator_t *est);

double xqc_abr_bw_sample_mbps(const xqc_abr_bandwidth_estimator_t *est,
                              xqc_usec_t now,
                              xqc_usec_t *elapsed_usec_out);

double xqc_abr_bw_estimate(const xqc_abr_bandwidth_estimator_t *est,
                           double min_bw_est_mbps,
                           int use_robust_mpc,
                           double *raw_bw_est_mbps_out,
                           double *robust_err_out);

double xqc_abr_bw_latest(const xqc_abr_bandwidth_estimator_t *est,
                         double min_bw_est_mbps);

double xqc_abr_bw_latest_raw_estimate(const xqc_abr_bandwidth_estimator_t *est,
                                      double min_bw_est_mbps);

double xqc_abr_bw_relative_error(const xqc_abr_bandwidth_estimator_t *est,
                                 double measured_tp_mbps,
                                 double min_bw_est_mbps,
                                 double *prev_est_mbps_out);

double xqc_abr_bw_update(xqc_abr_bandwidth_estimator_t *est,
                         double measured_tp_mbps,
                         double min_bw_est_mbps,
                         int use_robust_mpc,
                         xqc_abr_bandwidth_update_t *update_out);

double xqc_abr_bw_update_weighted(xqc_abr_bandwidth_estimator_t *est,
                                  double measured_tp_mbps,
                                  double sample_weight,
                                  double min_bw_est_mbps,
                                  int use_robust_mpc,
                                  xqc_abr_bandwidth_update_t *update_out);

#endif /* XQC_ABR_BANDWIDTH_ESTIMATOR_H */
